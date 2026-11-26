#include "startup/runtime.h"

#include "stopwatcher.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <thread>

namespace startup {
    namespace {
        std::atomic<bool> stopFlag { false };
        HANDLE wakeEvent = nullptr;
        bool installed = false;
        /// Set by the Windows service backend before the SCM dispatcher starts.
        std::atomic<bool> supervised { false };

        /// @brief Console control handler: signal only, never do real work here.
        ///
        /// Windows runs this on a separate thread and gives the process ~5 s for
        /// CTRL_CLOSE/LOGOFF/SHUTDOWN, so the handler must return immediately: it sets
        /// the flag and the event, and the watcher thread calls application code.
        BOOL WINAPI onConsoleControl(DWORD type)
        {
            if(type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT && type != CTRL_CLOSE_EVENT
                && type != CTRL_LOGOFF_EVENT && type != CTRL_SHUTDOWN_EVENT) {
                return FALSE;
            }
            stopFlag.store(true, std::memory_order_relaxed);
            if(wakeEvent) {
                ::SetEvent(wakeEvent);
            }
            return TRUE;
        }
    }

    struct StopChannel::Impl {
        bool active = false;
    };

    StopChannel::StopChannel()
        : impl_(std::make_unique<Impl>())
    {
    }

    StopChannel::~StopChannel()
    {
        restore();
    }

    StopChannel::StopChannel(StopChannel&&) noexcept = default;
    StopChannel& StopChannel::operator=(StopChannel&&) noexcept = default;

    std::expected<void, Error> StopChannel::install()
    {
        if(impl_->active) {
            return {};
        }
        if(!wakeEvent) {
            wakeEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if(!wakeEvent) {
                const auto code = static_cast<long>(::GetLastError());
                return std::unexpected { Error::make(ErrorCode::Internal,
                    "Cannot create the stop event", code) };
            }
        }
        if(!installed) {
            if(!::SetConsoleCtrlHandler(onConsoleControl, TRUE)) {
                const auto code = static_cast<long>(::GetLastError());
                return std::unexpected { Error::make(ErrorCode::Internal,
                    "Cannot install the console control handler", code) };
            }
            installed = true;
        }
        impl_->active = true;
        return {};
    }

    void StopChannel::restore()
    {
        // The process-wide handler and event stay alive: the SCM path and a console
        // path can both be active, and removing the handler during shutdown would turn
        // the next CTRL_CLOSE into an immediate kill.
        impl_->active = false;
    }

    bool StopChannel::requested() const noexcept
    {
        return stopFlag.load(std::memory_order_relaxed);
    }

    std::intptr_t StopChannel::wakeHandle() const noexcept
    {
        return reinterpret_cast<std::intptr_t>(wakeEvent);
    }

    void StopChannel::reset() noexcept
    {
        stopFlag.store(false, std::memory_order_relaxed);
        if(wakeEvent) {
            ::ResetEvent(wakeEvent);
        }
    }

    void StopChannel::request() noexcept
    {
        stopFlag.store(true, std::memory_order_relaxed);
        if(wakeEvent) {
            ::SetEvent(wakeEvent);
        }
    }

    bool isSupervised()
    {
        return supervised.load(std::memory_order_relaxed);
    }
}

namespace startup::detail {
    std::intptr_t stopWakeHandle()
    {
        return reinterpret_cast<std::intptr_t>(wakeEvent);
    }

    bool stopRequested()
    {
        return stopFlag.load(std::memory_order_relaxed);
    }

    /// @brief Called by the service backend once StartServiceCtrlDispatcher accepts.
    void markSupervised(bool value)
    {
        supervised.store(value, std::memory_order_relaxed);
    }

    struct StopWatcher::Impl {
        std::thread thread;
        std::atomic<bool> done { false };
        std::atomic<bool> fired { false };
    };

    StopWatcher::StopWatcher()
        : impl_(std::make_unique<Impl>())
    {
    }

    StopWatcher::~StopWatcher()
    {
        stop();
    }

    void StopWatcher::start(const std::function<void()>& onStop)
    {
        if(impl_->thread.joinable() || !onStop) {
            return;
        }
        impl_->done.store(false);
        impl_->fired.store(false);
        auto* self = impl_.get();
        impl_->thread = std::thread([self, onStop] {
            while(!self->done.load()) {
                // The event is manual-reset and stays signalled after a stop; waiting
                // on it again would spin. Only wait while no stop is pending.
                if(!stopRequested() && wakeEvent) {
                    static_cast<void>(::WaitForSingleObject(wakeEvent, 100));
                }
                else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if(!self->fired.load() && stopRequested()) {
                    self->fired.store(true);
                    onStop();
                }
            }
        });
    }

    void StopWatcher::stop()
    {
        if(!impl_->thread.joinable()) {
            return;
        }
        impl_->done.store(true);
        if(wakeEvent) {
            ::SetEvent(wakeEvent);
        }
        impl_->thread.join();
    }
}

namespace startup {
    std::expected<void, Error> installConsoleStop(const std::function<void()>& onStop)
    {
        // Process-wide by design: POSIX signal handlers have no user data, and the SCM
        // path is per-process too. Leaked intentionally so shutdown never destroys the
        // objects a late signal could still reach.
        static const auto channel = std::make_unique<StopChannel>();
        static const auto watcher = std::make_unique<detail::StopWatcher>();
        if(auto installed = channel->install(); !installed) {
            return installed;
        }
        watcher->stop();
        if(onStop) {
            watcher->start(onStop);
        }
        return {};
    }
}

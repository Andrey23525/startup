#include "startup/runtime.h"

#include "stopwatcher.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include <poll.h>

namespace startup {
    namespace {
        // Signal handlers get no user data and may only touch async-signal-safe state, so
        // the wake pipe and the flag are process-wide. Every StopChannel instance shares
        // them; that matches the process-wide nature of POSIX signals.
        std::atomic<bool> stopFlag { false };
        int wakeReadFd = -1;
        int wakeWriteFd = -1;
        bool handlersInstalled = false;

        void closePipe()
        {
            if(wakeReadFd >= 0) {
                ::close(wakeReadFd);
            }
            if(wakeWriteFd >= 0) {
                ::close(wakeWriteFd);
            }
            wakeReadFd = -1;
            wakeWriteFd = -1;
        }

        /// @brief async-signal-safe: sets a flag and writes one byte to the self-pipe.
        void onSignal(int)
        {
            const auto saved = errno;
            stopFlag.store(true, std::memory_order_relaxed);
            if(wakeWriteFd >= 0) {
                const char byte = 1;
                // EAGAIN only means the pipe is already full, i.e. already signalled.
                const auto written = ::write(wakeWriteFd, &byte, 1);
                static_cast<void>(written);
            }
            errno = saved;
        }

        std::expected<void, Error> installHandlers()
        {
            if(handlersInstalled) {
                return {};
            }
            auto fds = std::array<int, 2> { -1, -1 };
            if(::pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) != 0) {
                return std::unexpected { Error::make(ErrorCode::IoError,
                    "Cannot create a self-pipe: " + std::string { std::strerror(errno) }, errno) };
            }
            wakeReadFd = fds[0];
            wakeWriteFd = fds[1];

            struct sigaction action {};
            action.sa_handler = onSignal;
            sigemptyset(&action.sa_mask);
            // No SA_RESTART: a blocking read should return EINTR so the loop can observe
            // the stop request instead of sleeping through it.
            action.sa_flags = 0;
            // SIGINT/SIGTERM: operator requests. SIGHUP is deliberately NOT treated as
            // stop; daemons conventionally use it for reload, and killing on reload is
            // how accidentally-terminating services happen.
            for(const auto signal : { SIGINT, SIGTERM }) {
                if(::sigaction(signal, &action, nullptr) != 0) {
                    const auto code = errno;
                    closePipe();
                    return std::unexpected { Error::make(ErrorCode::Internal,
                        "Cannot install the stop handler: " + std::string { std::strerror(code) }, code) };
                }
            }
            // A service stop request must not kill a process that writes to a closed pipe.
            std::signal(SIGPIPE, SIG_IGN);
            handlersInstalled = true;
            return {};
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
        if(auto done = installHandlers(); !done) {
            return done;
        }
        impl_->active = true;
        return {};
    }

    void StopChannel::restore()
    {
        // Process-wide handlers stay installed: another StopChannel may still rely on
        // them, and restoring SIG_DFL mid-shutdown would make the next SIGTERM fatal.
        impl_->active = false;
    }

    bool StopChannel::requested() const noexcept
    {
        return stopFlag.load(std::memory_order_relaxed);
    }

    std::intptr_t StopChannel::wakeHandle() const noexcept
    {
        return wakeReadFd;
    }

    void StopChannel::reset() noexcept
    {
        stopFlag.store(false, std::memory_order_relaxed);
        if(wakeReadFd < 0) {
            return;
        }
        char buffer[64];
        while(::read(wakeReadFd, buffer, sizeof buffer) > 0) {
        }
    }

    void StopChannel::request() noexcept
    {
        onSignal(0);
    }

    // Internal accessors shared with the StopWatcher thread (same translation unit).
    static std::intptr_t wakeReadFdForDetail() { return wakeReadFd; }
    static bool requestedForDetail() { return stopFlag.load(std::memory_order_relaxed); }

    bool isSupervised()
    {
        // systemd sets INVOCATION_ID for every unit; JOURNAL_STREAM when the journal is
        // connected. Both are cheap and do not require cgroup introspection.
        return std::getenv("INVOCATION_ID") != nullptr || std::getenv("JOURNAL_STREAM") != nullptr;
    }
}

namespace startup::detail {
    /// @brief Read end of the process-wide self-pipe; -1 before install().
    std::intptr_t stopWakeHandle()
    {
        return wakeReadFdForDetail();
    }

    bool stopRequested()
    {
        return requestedForDetail();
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
                // Wait without consuming the self-pipe: the public wakeHandle() is
                // also polled by the application's event loop, and whoever reads the
                // byte first would starve the other consumer.
                auto descriptor = pollfd { static_cast<int>(stopWakeHandle()), POLLIN, 0 };
                if(!stopRequested() && descriptor.fd >= 0) {
                    static_cast<void>(::poll(&descriptor, 1, 100));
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

#pragma once

#include <atomic>
#include <expected>
#include <cstdint>
#include <functional>
#include <memory>

#include "startup/error.h"
#include "startup/export.h"

namespace startup {
    /// @brief Cooperative stop signal wired to whatever the platform offers.
    ///
    /// The callback runs in a signal handler (POSIX) or a console-control handler
    /// (Windows), so it may only set a flag and wake the event loop. Blocking,
    /// allocating, logging or joining a thread from it is undefined behaviour on
    /// POSIX and a deadlock on Windows when the console is closing. `StopChannel`
    /// enforces that shape: handlers do nothing but `requested.store(true)` and a
    /// non-blocking write to a self-pipe / event.
    ///
    /// The application polls `requested()` (or waits on `wakeHandle` from its event
    /// loop) and shuts down. This is the same contract systemd expects from
    /// `SIGTERM` and the SCM expects from SERVICE_CONTROL_STOP.
    class STARTUP_API StopChannel {
    public:
        StopChannel();
        ~StopChannel();
        StopChannel(const StopChannel&) = delete;
        StopChannel& operator=(const StopChannel&) = delete;
        StopChannel(StopChannel&&) noexcept;
        StopChannel& operator=(StopChannel&&) noexcept;

        /// @brief Installs the platform handler. Idempotent per process.
        ///
        /// POSIX: SIGINT and SIGTERM (SIGHUP is left alone: daemons use it for reload).
        /// Windows: CTRL_C, CTRL_BREAK, CTRL_CLOSE, CTRL_LOGOFF and CTRL_SHUTDOWN.
        [[nodiscard]] std::expected<void, Error> install();

        /// @brief Removes the platform handler; safe to call twice.
        void restore();

        [[nodiscard]] bool requested() const noexcept;

        /// @brief Platform handle that becomes readable when a stop is requested.
        ///
        /// POSIX: read end of a self-pipe (`poll`/`QSocketNotifier`). Windows: manual
        /// reset event (`WaitForSingleObject`/`MsgWaitForMultipleObjects`).
        [[nodiscard]] std::intptr_t wakeHandle() const noexcept;

        /// @brief Returns the handle to its non-signalled state (after handling a stop).
        void reset() noexcept;

        /// @brief Programmatic stop request (e.g. from an admin RPC or a UI button).
        void request() noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    /// @brief Installs a process-wide stop handler that calls `onStop` on a thread.
    ///
    /// For applications that own their main loop and do not use `runMain`. The channel
    /// and watcher live for the rest of the process (POSIX signals are process-wide);
    /// calling twice replaces the callback. `onStop` must be quick and must not join
    /// the watcher thread.
    [[nodiscard]] STARTUP_API std::expected<void, Error> installConsoleStop(const std::function<void()>& onStop);

    /// @brief True when the process is currently supervised by the SCM.
    ///
    /// Useful to decide whether stdout may be written (a Windows service has no console)
    /// and whether `Run` should behave as a daemon or as a foreground process.
    [[nodiscard]] STARTUP_API bool isSupervised();
}

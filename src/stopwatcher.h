#pragma once

// Internal: turns the asynchronous platform stop notification (signal / console control
// event) into a callback on a normal thread. The callback is application code, so it
// must not run inside a signal handler.

#include <cstdint>
#include <functional>
#include <memory>

namespace startup::detail {
    /// @brief Platform wake primitive shared by StopChannel and the watcher thread.
    [[nodiscard]] std::intptr_t stopWakeHandle();
    [[nodiscard]] bool stopRequested();

    class StopWatcher {
    public:
        StopWatcher();
        ~StopWatcher();
        StopWatcher(const StopWatcher&) = delete;
        StopWatcher& operator=(const StopWatcher&) = delete;

        /// @brief Waits for a stop request and calls `onStop` once.
        ///
        /// The callback runs on the watcher thread, never on a signal handler or an
        /// SCM thread. It must be quick and must not join the watcher thread.
        void start(const std::function<void()>& onStop);

        /// @brief Stops waiting and joins. Does not fire a pending callback.
        void stop();

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
}

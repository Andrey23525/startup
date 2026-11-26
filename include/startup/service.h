#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "startup/error.h"
#include "startup/export.h"

namespace startup {
    /// @brief Who owns the service: the machine (root/SYSTEM) or the logged-in account.
    ///
    /// This is a first-class choice, not a platform detail. On Linux it selects a system
    /// unit (`/etc/systemd/system`) or a user unit (`~/.config/systemd/user`); on Windows
    /// it selects the LocalSystem account or the current interactive account. A machine
    /// account starts without anybody logging in, which is what "start at boot" means.
    enum class Account {
        System,        ///< Boots unattended. Needs elevation to install.
        CurrentUser,   ///< Starts with the user session (or at boot with lingering enabled).
    };

    /// @brief What the supervisor does when the process exits unexpectedly.
    enum class RestartPolicy {
        Never,
        OnFailure,  ///< Restart only on non-zero exit / signal death.
        /// Restart even on exit code 0. systemd: `Restart=always`. Windows: the SCM only
        /// recovers from unclean termination, so this renders the same failure actions as
        /// OnFailure; a wrapper process is needed for true restarts after a clean exit.
        Always,
    };

    /// @brief Declarative description of the service to install and run.
    ///
    /// Everything is optional except `name`; empty fields fall back to the running
    /// executable, a sane account, and the backend defaults. A spec is pure data: it
    /// can be built before any platform call, and it is the only thing that needs to
    /// be identical between `install` and `run`.
    struct ServiceSpec {
        /// Identifier used by the supervisor: `[A-Za-z0-9][A-Za-z0-9_.-]{0,63}`.
        std::string name;

        /// Human name shown by the OS (Windows service list, systemd description).
        /// Falls back to `name`.
        std::string displayName;

        /// Longer description stored in the Windows service database / systemd unit.
        std::string description;

        /// Executable to launch. Empty means "the running image" (`GetModuleFileNameW`,
        /// `/proc/self/exe`). Set it explicitly for sidecar launchers.
        std::filesystem::path executable;

        /// Arguments of the supervised process: typically `--service run`.
        /// Empty means the backend's default run invocation (`--service run`).
        std::vector<std::string> arguments;

        /// Working directory. Empty means the executable's directory (Windows needs an
        /// explicit one; systemd would otherwise use `/` and surprise relative paths).
        std::filesystem::path workingDirectory;

        /// Extra environment for the supervised process. Empty means "inherit".
        std::vector<std::pair<std::string, std::string>> environment;

        Account account = Account::System;
        bool autoStart = true;
        /// Windows: SERVICE_DELAYED_AUTO_START. Linux: ignored, ordering is expressed by
        /// `after`. Delayed start is the production default for boot-time services: it
        /// keeps the boot path fast and avoids competing with critical system units.
        bool delayedAutoStart = true;

        RestartPolicy restart = RestartPolicy::OnFailure;
        /// Delay before the supervisor retries; also the Windows failure-action delay.
        std::chrono::seconds restartDelay { 5 };

        /// systemd: extra units this service must start after (`After=`). Ignored on
        /// Windows. Defaults add `network.target`; use `network-online.target` when the
        /// service cannot survive a missing network at startup.
        std::vector<std::string> after { "network.target" };

        /// systemd: run as this user instead of root (system scope only). Ignored on
        /// Windows, where the account is fixed by the service account field.
        std::string runAsUser;

        /// Linux only: machine scope target the unit is wanted by.
        std::string wantedBy = "multi-user.target";

        /// Bypass the "service is already managed by another tool" safety check.
        bool force = false;
    };

    /// @brief State as the supervisor sees it, not as this process remembers it.
    enum class State {
        Unknown,
        NotInstalled,
        Stopped,
        Starting,
        Running,
        Stopping,
        Failed,
    };

    /// @brief Point-in-time snapshot of a service.
    struct Status {
        State state = State::Unknown;
        /// Entry-point pid when running, 0 otherwise. Advisory: it may exit at once.
        std::uint64_t pid = 0;
        /// systemd: `unitFileState` (enabled/disabled/...). Windows: empty.
        std::string registration;
        /// Supervisor text worth showing to a human (systemctl's ActiveState, Win32 state).
        std::string detail;
    };

    /// @brief Conversions for logs and CLI output.
    [[nodiscard]] STARTUP_API const char* toString(State state);
    [[nodiscard]] STARTUP_API const char* toString(Account account);
    [[nodiscard]] STARTUP_API const char* toString(RestartPolicy policy);

    /// @brief Validates the spec before anything touches the system.
    ///
    /// Called by every controller method, so a bad spec never leaves a half-written
    /// unit file or registry key behind.
    [[nodiscard]] STARTUP_API std::optional<Error> validate(const ServiceSpec& spec);

    /// @brief Installs, inspects and controls one service.
    ///
    /// A `Service` is a thin, stateless value: construct it, call a method, discard it.
    /// All state lives in the platform supervisor, so two processes always agree.
    /// No method throws; failures come back as `std::unexpected`.
    class STARTUP_API Service {
    public:
        explicit Service(ServiceSpec spec);

        [[nodiscard]] const ServiceSpec& spec() const noexcept { return spec_; }

        /// @brief Installs or updates the registration (idempotent, safe to re-run).
        ///
        /// Windows: creates the service, or rewrites its image path, description,
        /// failure actions and start type when it already exists, which is what makes
        /// upgrades work. Linux: writes the unit atomically, reloads, enables.
        /// Never starts the service: `install` and `start` are separate, because an
        /// installer that also starts hides start-up failures in install logs.
        [[nodiscard]] std::expected<void, Error> install();

        /// @brief Stops the service if running, removes the registration.
        ///
        /// Idempotent: uninstalling something that is not installed succeeds.
        [[nodiscard]] std::expected<void, Error> uninstall();

        [[nodiscard]] std::expected<void, Error> start();
        [[nodiscard]] std::expected<void, Error> stop(
            std::chrono::milliseconds timeout = std::chrono::seconds(30));
        [[nodiscard]] std::expected<void, Error> restart(
            std::chrono::milliseconds timeout = std::chrono::seconds(30));

        /// @brief Reads the live state from the supervisor.
        [[nodiscard]] std::expected<Status, Error> query() const;

        /// @brief Convenience: install, then start; rolls back on start failure.
        [[nodiscard]] std::expected<void, Error> installAndStart();

    private:
        ServiceSpec spec_;
    };

    /// @brief Runs `body` as the supervised process and returns its exit code.
    ///
    /// Linux: runs in the foreground; systemd owns the process tree, so this must not
    /// fork or detach. Windows: starts the SCM dispatcher and runs `body` on the service
    /// thread. A Windows process that was not started by the SCM gets
    /// `ErrorCode::Unsupported` — the caller can then decide to continue as a console
    /// application instead of exiting with error 1063.
    ///
    /// This is the entry point for applications that keep their own CLI (`runMain` is
    /// the batteries-included alternative). The callback is invoked on a dedicated
    /// watcher thread, never inside a signal handler or an SCM control handler.
    ///
    /// `onStop` must be supplied for a supervised process: it is the only way a stop
    /// request reaches the engine. Without it, POSIX leaves the default signal
    /// disposition (the process dies on SIGTERM, which the supervisor sees as a signal)
    /// and Windows can only report STOP_PENDING and wait for the SCM timeout. The
    /// callback may run before `body` finished initialising, so set up the stop flag
    /// first and treat a request as latched.
    [[nodiscard]] STARTUP_API std::expected<int, Error> runSupervised(const ServiceSpec& spec,
        const std::function<int()>& body, const std::function<void()>& onStop = {});
}

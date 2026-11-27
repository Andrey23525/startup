#include "backend.h"

// Linux backend: systemd owns the process tree; this file owns the unit file and the
// systemctl conversations. The design follows systemd's own rules: no self-daemonizing,
// one foreground process, state reported by the supervisor, never by a pid file.

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "process_posix.h"
#include "startup/runtime.h"
#include "stopwatcher.h"
#include "systemd_unit.h"

namespace startup::detail {
    namespace {
        namespace fs = std::filesystem;

        constexpr auto queryTimeout = std::chrono::seconds(15);
        constexpr auto mutateTimeout = std::chrono::seconds(60);

        /// @brief Root used by tests and package builds; empty means the real root.
        ///
        /// Production code must not set STARTUP_ROOT. It exists so an integration test
        /// can install units into a temporary directory without touching the host.
        fs::path testRoot()
        {
            // DESTDIR-style prefix for integration tests. Compiled in only for test
            // builds, so a production binary cannot be redirected by an environment
            // variable (a setuid-ish service installer must not honour one).
#if defined(STARTUP_TESTING)
            const auto* value = std::getenv("STARTUP_ROOT");
            if(value && *value != '\0') {
                return fs::path { value };
            }
#endif
            return {};
        }

        fs::path systemConfigHome()
        {
            if(const auto* value = std::getenv("XDG_CONFIG_HOME"); value && *value != '\0') {
                return testRoot() / fs::path { value }.relative_path();
            }
            if(const auto* home = std::getenv("HOME"); home && *home != '\0') {
                return testRoot() / fs::path { home }.relative_path() / ".config";
            }
            return testRoot() / ".config";
        }

        bool isRoot()
        {
            return ::geteuid() == 0;
        }

        bool hasSystemd()
        {
            // /run/systemd/system exists only while a systemd instance is the manager;
            // on containers and WSL it is absent even when the binary is installed.
            // A test root relaxes the check so the unit writer can be exercised with a
            // stub systemctl on PATH.
            if(!testRoot().empty()) {
                return commandExists("systemctl");
            }
            return fs::exists("/run/systemd/system") && commandExists("systemctl");
        }

        bool isFlatpak()
        {
            return fs::exists("/.flatpak-info");
        }

        fs::path unitPath(const ServiceSpec& spec)
        {
            if(spec.account == Account::CurrentUser) {
                return systemConfigHome() / "systemd/user" / unitName(spec);
            }
            return testRoot() / "etc/systemd/system" / unitName(spec);
        }

        /// @brief systemctl argv for the spec's scope.
        std::vector<std::string> systemctl(const ServiceSpec& spec, std::vector<std::string> arguments)
        {
            auto command = std::vector<std::string> { "systemctl" };
            if(spec.account == Account::CurrentUser) {
                command.emplace_back("--user");
            }
            command.emplace_back("--no-pager");
            command.emplace_back("--no-ask-password");
            command.emplace_back("--quiet");
            for(auto& argument : arguments) {
                command.push_back(std::move(argument));
            }
            return command;
        }

        std::string trim(std::string text)
        {
            const auto begin = text.find_first_not_of(" \t\r\n");
            if(begin == std::string::npos) {
                return {};
            }
            const auto end = text.find_last_not_of(" \t\r\n");
            return text.substr(begin, end - begin + 1);
        }

        Error systemctlFailure(const ServiceSpec& spec, const std::string& verb, const ProcessResult& result,
            const std::string& hint = {})
        {
            const auto detail = firstLine(result.err.empty() ? result.out : result.err);
            auto message = "systemctl " + verb + " failed for " + unitName(spec) + " (exit " + std::to_string(result.exitCode)
                + ")";
            if(!detail.empty()) {
                message += ": " + detail;
            }
            auto fallbackHint = std::string {};
            if(result.exitCode == 5 || detail.find("not found") != std::string::npos
                || detail.find("not loaded") != std::string::npos) {
                fallbackHint = spec.account == Account::CurrentUser
                    ? "the user unit is not installed; run '" + unitName(spec) + " install' in the same user session"
                    : "the unit is not installed; run 'install' first";
            }
            else if(detail.find("permission") != std::string::npos
                || (result.exitCode == 1 && !isRoot() && spec.account == Account::System)) {
                fallbackHint = "system units need root";
            }
            return Error::make(ErrorCode::SupervisorError, std::move(message), result.exitCode,
                hint.empty() ? fallbackHint : hint);
        }

        /// @brief A read-only systemctl call; failures become diagnostics, not aborts.
        std::expected<ProcessResult, Error> call(const ServiceSpec& spec, std::vector<std::string> arguments,
            std::chrono::milliseconds timeout)
        {
            return runCommand(systemctl(spec, std::move(arguments)), timeout);
        }

        /// @brief systemd version, or 0 when it cannot be determined.
        std::uint32_t systemdVersion()
        {
            static const auto version = [] {
                const auto result = runCommand({ "systemctl", "--version" }, std::chrono::seconds(5));
                if(!result) {
                    return std::uint32_t { 0 };
                }
                const auto line = firstLine(result->out);
                const auto space = line.find(' ');
                if(space == std::string::npos) {
                    return std::uint32_t { 0 };
                }
                return static_cast<std::uint32_t>(std::strtoul(line.c_str() + space + 1, nullptr, 10));
            }();
            return version;
        }

        /// @brief Writes the unit through a temp file + rename so systemd never sees half a file.
        std::expected<void, Error> writeUnit(const fs::path& path, const std::string& text)
        {
            std::error_code code;
            fs::create_directories(path.parent_path(), code);
            if(code) {
                return std::unexpected { Error::make(ErrorCode::IoError,
                    "Cannot create " + path.parent_path().string() + ": " + code.message(), code.value()) };
            }
            auto random = std::random_device {};
            const auto temporary = path.string() + ".tmp." + std::to_string(random());
            {
                auto stream = std::ofstream { temporary, std::ios::binary | std::ios::trunc };
                if(!stream) {
                    return std::unexpected { Error::make(ErrorCode::IoError,
                        "Cannot write " + temporary + ": " + std::strerror(errno), errno) };
                }
                stream << text;
                stream.flush();
                if(!stream) {
                    std::error_code ignored;
                    fs::remove(temporary, ignored);
                    return std::unexpected { Error::make(ErrorCode::IoError,
                        "Cannot write " + temporary + ": " + std::strerror(errno), errno) };
                }
            }
            ::chmod(temporary.c_str(), 0644);
            fs::rename(temporary, path, code);
            if(code) {
                std::error_code ignored;
                fs::remove(temporary, ignored);
                return std::unexpected { Error::make(ErrorCode::IoError,
                    "Cannot replace " + path.string() + ": " + code.message(), code.value()) };
            }
            return {};
        }

        std::expected<ProcessResult, Error> runSystemctl(const ServiceSpec& spec, std::vector<std::string> arguments,
            std::chrono::milliseconds timeout, const std::string& verb)
        {
            auto result = call(spec, arguments, timeout);
            if(!result) {
                return std::unexpected { result.error() };
            }
            if(result->exitCode != 0) {
                return std::unexpected { systemctlFailure(spec, verb, *result) };
            }
            return result;
        }

        Error unsupported(const std::string& message, const std::string& hint)
        {
            return Error::make(ErrorCode::Unsupported, message, 0, hint);
        }
    }

    std::filesystem::path executablePath(const ServiceSpec& spec)
    {
        if(!spec.executable.empty()) {
            // The throwing overload would violate the "no method throws" contract of
            // the public API; a relative path that cannot be resolved stays relative.
            auto error = std::error_code {};
            const auto absolute = std::filesystem::absolute(spec.executable, error);
            return error ? spec.executable : absolute;
        }
        auto buffer = std::array<char, 4096> {};
        const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if(length <= 0) {
            return {};
        }
        buffer[static_cast<std::size_t>(length)] = '\0';
        return std::filesystem::path { buffer.data() };
    }

    std::vector<std::string> supervisedArguments(const ServiceSpec& spec)
    {
        if(!spec.arguments.empty()) {
            return spec.arguments;
        }
        return { "--service", "run" };
    }

    ServiceSpec normalize(ServiceSpec spec)
    {
        if(spec.executable.empty()) {
            spec.executable = executablePath(spec);
        }
        if(spec.name.empty() && !spec.executable.empty()) {
            spec.name = spec.executable.stem().string();
        }
        if(spec.displayName.empty()) {
            spec.displayName = spec.name;
        }
        if(spec.workingDirectory.empty() && !spec.executable.empty()) {
            // systemd would use "/" otherwise; relative paths in the application config
            // would then resolve somewhere nobody expects.
            spec.workingDirectory = spec.executable.parent_path();
        }
        return spec;
    }

    std::expected<void, Error> install(const ServiceSpec& spec)
    {
        if(isFlatpak()) {
            return std::unexpected { unsupported("Cannot install a systemd unit from inside a Flatpak sandbox",
                "use the xdg-desktop-portal Background interface or the app's login autostart") };
        }
        if(!hasSystemd()) {
            return std::unexpected { unsupported("systemd is not the service manager on this host",
                "this library supports systemd only; write a sysv/OpenRC unit or run the process under your own supervisor") };
        }
        if(spec.account == Account::System && !isRoot() && testRoot().empty()) {
            return std::unexpected { Error::make(ErrorCode::AccessDenied,
                "Installing a system unit requires root: " + unitPath(spec).string(), EACCES,
                "rerun with sudo, or install a per-user unit with Account::CurrentUser") };
        }
        if(spec.account == Account::CurrentUser && testRoot().empty()
            && (std::getenv("XDG_RUNTIME_DIR") == nullptr || std::getenv("DBUS_SESSION_BUS_ADDRESS") == nullptr)) {
            return std::unexpected { Error::make(ErrorCode::Unsupported,
                "No user D-Bus session: systemctl --user cannot reach a user manager", 0,
                "install the service from the user's graphical session") };
        }
        const auto executable = executablePath(spec);
        std::error_code executableError;
        if(executable.empty() || !std::filesystem::exists(executable, executableError)) {
            return std::unexpected { Error::make(ErrorCode::InvalidSpec,
                "Service executable does not exist: " + executable.string(), 0,
                "build and install the executable before registering the service") };
        }
        const auto path = unitPath(spec);
        const auto existedBefore = std::filesystem::exists(path);
        const auto text = unitText(spec, systemdVersion());
        // Rewriting an identical unit on every install churns the mtime, forces a
        // daemon-reload and races the package manager; compare first, write only on a
        // real change. Administrator edits are still replaced: install() is the
        // authoritative render, drop-ins under <unit>.d/ are the supported override.
        auto existing = std::ifstream { path };
        auto currentText = std::string { std::istreambuf_iterator<char> { existing }, std::istreambuf_iterator<char> {} };
        if(!existing || currentText != text) {
            if(auto written = writeUnit(path, text); !written) {
                return written;
            }
        }
        // daemon-reload before enable: enable may need the unit's [Install] section.
        // Install is all-or-nothing: a unit written by this call is removed again if
        // reload/enable fails, otherwise a later `start` would run a service the
        // installer reported as failed. An existing installation is never rolled back:
        // that would destroy a working configuration because of this attempt.
        const auto rollback = [&] {
            if(existedBefore) {
                return;
            }
            std::error_code removeError;
            std::filesystem::remove(path, removeError);
        };
        if(auto reloaded = runSystemctl(spec, { "daemon-reload" }, mutateTimeout, "daemon-reload"); !reloaded) {
            rollback();
            return std::unexpected { reloaded.error() };
        }
        const auto enable = spec.autoStart ? std::string { "enable" } : std::string { "disable" };
        if(auto enabled = runSystemctl(spec, { enable, unitName(spec) }, mutateTimeout, enable); !enabled) {
            rollback();
            static_cast<void>(runSystemctl(spec, { "daemon-reload" }, mutateTimeout, "daemon-reload"));
            return std::unexpected { enabled.error() };
        }
        return {};
    }

    std::expected<void, Error> uninstall(const ServiceSpec& spec)
    {
        if(isFlatpak()) {
            return std::unexpected { unsupported("Cannot remove a systemd unit from inside a Flatpak sandbox", {}) };
        }
        const auto path = unitPath(spec);
        if(!std::filesystem::exists(path)) {
            // Idempotent by contract: nothing installed is a successful uninstall.
            return {};
        }
        if(spec.account == Account::System && !isRoot() && testRoot().empty()) {
            return std::unexpected { Error::make(ErrorCode::AccessDenied,
                "Removing a system unit requires root: " + path.string(), EACCES) };
        }
        // A service that refuses to stop must not block removal forever; report the
        // stop failure but still remove the unit so the operator is not stuck.
        static_cast<void>(runSystemctl(spec, { "disable", "--now", unitName(spec) }, mutateTimeout, "disable"));
        std::error_code code;
        // Drop-ins are part of the installation: leaving them behind resurrects stale
        // overrides when the service is reinstalled.
        std::filesystem::remove_all(path.string() + ".d", code);
        code.clear();
        std::filesystem::remove(path, code);
        if(code) {
            return std::unexpected { Error::make(ErrorCode::IoError,
                "Cannot remove " + path.string() + ": " + code.message(), code.value()) };
        }
        if(auto reloaded = runSystemctl(spec, { "daemon-reload" }, mutateTimeout, "daemon-reload"); !reloaded) {
            return std::unexpected { reloaded.error() };
        }
        static_cast<void>(runSystemctl(spec, { "reset-failed", unitName(spec) }, queryTimeout, "reset-failed"));
        return {};
    }

    std::expected<void, Error> start(const ServiceSpec& spec)
    {
        if(!std::filesystem::exists(unitPath(spec))) {
            return std::unexpected { Error::make(ErrorCode::NotFound,
                "Service is not installed: " + unitName(spec), ENOENT, "run install first") };
        }
        if(auto started = runSystemctl(spec, { "start", unitName(spec) }, mutateTimeout, "start"); !started) {
            // Enrich the error with the journal line an operator would search for.
            const auto logs = call(spec, { "status", "--lines=5", "--no-pager", unitName(spec) }, queryTimeout);
            auto error = started.error();
            if(logs && !logs->out.empty()) {
                error.hint += (error.hint.empty() ? "" : "; ") + std::string { "see: journalctl -u " } + unitName(spec)
                    + " -n 50";
            }
            return std::unexpected { error };
        }
        return {};
    }

    std::expected<void, Error> stop(const ServiceSpec& spec, std::chrono::milliseconds timeout)
    {
        if(!std::filesystem::exists(unitPath(spec))) {
            return std::unexpected { Error::make(ErrorCode::NotFound,
                "Service is not installed: " + unitName(spec), ENOENT) };
        }
        // `systemctl stop` is synchronous: it returns once the unit is inactive/failed.
        // The timeout therefore guards against a wedged manager, not against the unit.
        if(auto stopped = runSystemctl(spec, { "stop", unitName(spec) }, timeout, "stop"); !stopped) {
            return std::unexpected { stopped.error() };
        }
        return {};
    }

    std::expected<Status, Error> query(const ServiceSpec& spec)
    {
        if(!hasSystemd()) {
            return std::unexpected { unsupported("systemd is not the service manager on this host", {}) };
        }
        auto result = call(spec,
            { "show", "--property=LoadState,ActiveState,UnitFileState,MainPID", unitName(spec) }, queryTimeout);
        if(!result) {
            return std::unexpected { result.error() };
        }
        if(result->exitCode != 0) {
            const auto detail = firstLine(result->err.empty() ? result->out : result->err);
            if(detail.find("could not be found") != std::string::npos
                || detail.find("not found") != std::string::npos) {
                return Status { State::NotInstalled, 0, {}, detail };
            }
            return std::unexpected { systemctlFailure(spec, "show", *result) };
        }
        auto properties = std::map<std::string, std::string> {};
        auto stream = std::istringstream { result->out };
        for(auto line = std::string {}; std::getline(stream, line);) {
            const auto equals = line.find('=');
            if(equals == std::string::npos) {
                continue;
            }
            properties[line.substr(0, equals)] = trim(line.substr(equals + 1));
        }
        const auto load = properties["LoadState"];
        if(load == "not-found") {
            return Status { State::NotInstalled, 0, {}, load };
        }
        const auto active = properties["ActiveState"];
        auto state = State::Unknown;
        if(active == "active") {
            state = State::Running;
        }
        else if(active == "activating") {
            state = State::Starting;
        }
        else if(active == "deactivating") {
            state = State::Stopping;
        }
        else if(active == "failed") {
            state = State::Failed;
        }
        else if(active == "inactive") {
            state = State::Stopped;
        }
        auto pid = std::uint64_t { 0 };
        const auto pidText = properties["MainPID"];
        if(!pidText.empty()) {
            pid = std::strtoull(pidText.c_str(), nullptr, 10);
        }
        return Status { state, pid, properties["UnitFileState"], active };
    }

    std::expected<int, Error> run(const ServiceSpec& spec, const std::function<int()>& body,
        const std::function<void()>& onStop)
    {
        static_cast<void>(spec);
        // systemd supervises a foreground process. Forking, setsid, closing stdio or
        // writing a pid file here would break Restart=, journal capture and `systemctl
        // stop`; systemd's own manual says a Type=simple/exec service must stay in the
        // foreground. The only job left is turning SIGTERM into a cooperative stop.
        auto channel = StopChannel {};
        if(auto installed = channel.install(); !installed) {
            return std::unexpected { installed.error() };
        }
        auto watcher = StopWatcher {};
        if(onStop) {
            watcher.start(onStop);
        }
        const auto code = body ? body() : 0;
        watcher.stop();
        return code;
    }
}

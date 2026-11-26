#include "backend.h"

// Windows backend: the SCM owns the service database and the process lifetime. This
// file is the only place that talks to it. Rules implemented here come from the SCM
// contract itself: pending states must carry a wait hint and an advancing checkpoint,
// the control handler must return in milliseconds, and SERVICE_STOPPED is reported
// exactly once, last.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "startup/runtime.h"
#include "stopwatcher.h"
#include "win_quote.h"

namespace startup::detail {
    void markSupervised(bool value);
}

namespace startup::detail {
    namespace {
        constexpr auto pendingHint = 30000u;   // ms reported to the SCM while pending
        constexpr auto stopTimeout = std::chrono::seconds(30);

        /// @brief UTF-8 -> UTF-16; the public API is UTF-8 on every platform.
        std::wstring widen(std::string_view text)
        {
            if(text.empty()) {
                return {};
            }
            const auto size = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                static_cast<int>(text.size()), nullptr, 0);
            if(size <= 0) {
                return {};
            }
            auto buffer = std::wstring(static_cast<std::size_t>(size), L'\0');
            ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                buffer.data(), size);
            return buffer;
        }

        /// @brief UTF-16 -> UTF-8 for messages.
        std::string narrow(std::wstring_view text)
        {
            if(text.empty()) {
                return {};
            }
            const auto size = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                nullptr, nullptr);
            if(size <= 0) {
                return {};
            }
            auto buffer = std::string(static_cast<std::size_t>(size), '\0');
            ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), buffer.data(), size, nullptr,
                nullptr);
            return buffer;
        }

        /// @brief Win32 code -> text; no exceptions, no FormatMessage heap surprises.
        std::string systemMessage(DWORD code)
        {
            auto* raw = static_cast<wchar_t*>(nullptr);
            const auto length = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
                    | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, code, 0, reinterpret_cast<LPWSTR>(&raw), 0, nullptr);
            auto text = "Win32 error " + std::to_string(code);
            if(length != 0 && raw) {
                auto detail = narrow(std::wstring_view { raw, length });
                while(!detail.empty() && (detail.back() == '\r' || detail.back() == '\n' || detail.back() == ' ')) {
                    detail.pop_back();
                }
                if(!detail.empty()) {
                    text += ": " + detail;
                }
            }
            if(raw) {
                ::LocalFree(raw);
            }
            return text;
        }

        Error winError(const std::string& action, DWORD code)
        {
            auto error = Error::make(ErrorCode::SupervisorError, action + ": " + systemMessage(code),
                static_cast<long>(code));
            switch(code) {
            case ERROR_ACCESS_DENIED:
                error.code = ErrorCode::AccessDenied;
                error.hint = "run elevated: service management requires administrator rights";
                break;
            case ERROR_SERVICE_DOES_NOT_EXIST:
                error.code = ErrorCode::NotFound;
                error.hint = "the service is not installed; run install first";
                break;
            case ERROR_SERVICE_EXISTS:
                error.code = ErrorCode::AlreadyExists;
                break;
            case ERROR_SERVICE_MARKED_FOR_DELETE:
                error.hint = "the service is still being deleted; wait for the SCM to finish and retry";
                break;
            case ERROR_SERVICE_NOT_ACTIVE:
                error.code = ErrorCode::NotRunning;
                break;
            case ERROR_SERVICE_ALREADY_RUNNING:
                error.code = ErrorCode::AlreadyRunning;
                break;
            default:
                break;
            }
            return error;
        }

        /// @brief RAII for SCM handles: DeleteService does not take effect until closed.
        struct ScHandle {
            SC_HANDLE handle = nullptr;
            ScHandle() = default;
            explicit ScHandle(SC_HANDLE value)
                : handle(value)
            {
            }
            ScHandle(const ScHandle&) = delete;
            ScHandle& operator=(const ScHandle&) = delete;
            ScHandle(ScHandle&& other) noexcept
                : handle(other.handle)
            {
                other.handle = nullptr;
            }
            ScHandle& operator=(ScHandle&& other) noexcept
            {
                if(this != &other) {
                    close();
                    handle = other.handle;
                    other.handle = nullptr;
                }
                return *this;
            }
            ~ScHandle() { close(); }
            void close()
            {
                if(handle) {
                    ::CloseServiceHandle(handle);
                    handle = nullptr;
                }
            }
            explicit operator bool() const noexcept { return handle != nullptr; }
        };

        std::wstring serviceNameW(const ServiceSpec& spec)
        {
            return widen(spec.name);
        }

        /// @brief Full command line stored as ImagePath; first token is always quoted.
        std::wstring commandLine(const ServiceSpec& spec)
        {
            auto command = quoteWindowsArgument(executablePath(spec).wstring(), true);
            for(const auto& argument : supervisedArguments(spec)) {
                command += L' ';
                command += quoteWindowsArgument(widen(argument));
            }
            return command;
        }

        DWORD startType(const ServiceSpec& spec)
        {
            return spec.autoStart ? SERVICE_AUTO_START : SERVICE_DEMAND_START;
        }

        /// @brief Reports state to the SCM; the pending checkpoint always advances.
        ///
        /// A constant checkpoint with a wait hint that expires is the documented way to
        /// make the SCM declare an error; an advancing counter shows real progress.
        /// SERVICE_STOPPED is reported once and then no further status is sent, because
        /// the first STOPPED call closes the SCM's context handle.
        struct ServiceContext {
            std::function<int()> body;
            std::function<void()> stopCallback;
            std::unique_ptr<StopChannel> channel;
            StopWatcher* watcher = nullptr;
            std::wstring name;
            SERVICE_STATUS_HANDLE statusHandle = nullptr;
            SERVICE_STATUS status {};
            DWORD checkpoint = 0;
            bool finished = false;
            int exitCode = 1;
            std::mutex guard;

            void report(DWORD state, DWORD exitCodeValue = NO_ERROR, DWORD waitHint = 0)
            {
                // The SCM calls the control handler on its own thread while the service
                // thread reports state; without this, statusHandle/status/checkpoint race.
                const auto lock = std::lock_guard<std::mutex> { guard };
                if(!statusHandle || finished) {
                    return;
                }
                const auto pending = state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING;
                status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
                status.dwCurrentState = state;
                status.dwWin32ExitCode = NO_ERROR;
                status.dwServiceSpecificExitCode = 0;
                status.dwWaitHint = pending ? waitHint : 0;
                status.dwControlsAccepted = state == SERVICE_RUNNING
                    ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_PRESHUTDOWN
                    : 0;
                status.dwCheckPoint = pending ? ++checkpoint : 0;
                if(state == SERVICE_STOPPED) {
                    if(exitCodeValue != NO_ERROR) {
                        status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
                        status.dwServiceSpecificExitCode = exitCodeValue;
                    }
                    // Event 7023 is written from these two fields, so a crash and a
                    // clean exit are distinguishable in the Event Viewer.
                    finished = true;
                }
                static_cast<void>(::SetServiceStatus(statusHandle, &status));
                if(state == SERVICE_STOPPED) {
                    statusHandle = nullptr;
                }
            }

            /// @brief Answers SERVICE_CONTROL_INTERROGATE with the last reported status.
            void interrogate()
            {
                const auto lock = std::lock_guard<std::mutex> { guard };
                if(statusHandle) {
                    static_cast<void>(::SetServiceStatus(statusHandle, &status));
                }
            }
        };

        ServiceContext* context = nullptr;

        /// @brief SCM callback: signal, report pending, return. Never run app code here.
        DWORD WINAPI controlHandler(DWORD control, DWORD, void*, void*)
        {
            if(!context) {
                return ERROR_CALL_NOT_IMPLEMENTED;
            }
            switch(control) {
            case SERVICE_CONTROL_STOP:
            case SERVICE_CONTROL_SHUTDOWN:
            case SERVICE_CONTROL_PRESHUTDOWN:
                context->report(SERVICE_STOP_PENDING, NO_ERROR, pendingHint);
                if(context->channel) {
                    context->channel->request();
                }
                return NO_ERROR;
            case SERVICE_CONTROL_INTERROGATE:
                context->interrogate();
                return NO_ERROR;
            default:
                return ERROR_CALL_NOT_IMPLEMENTED;
            }
        }

        /// @brief Service entry point: the engine runs on this thread.
        void WINAPI serviceMain(DWORD, LPWSTR* arguments)
        {
            if(!context) {
                return;
            }
            const auto* name = arguments && arguments[0] ? arguments[0] : context->name.c_str();
            context->statusHandle = ::RegisterServiceCtrlHandlerExW(name, controlHandler, nullptr);
            if(!context->statusHandle) {
                // Without a status handle nothing can be reported; return an SCM code
                // instead of pretending the service started.
                context->exitCode = static_cast<int>(::GetLastError());
                return;
            }
            context->report(SERVICE_START_PENDING, NO_ERROR, pendingHint);
            markSupervised(true);
            // No readiness protocol is negotiated (no SERVICE_STATUS_PENDING loop), so
            // RUNNING is reported before the body runs. Readiness belongs to the app:
            // it can report progress itself, but the SCM only needs to know the process
            // is alive and accepting controls.
            context->report(SERVICE_RUNNING);
            // The SCM handler only sets the event; application code runs here, on a
            // normal thread, so it may allocate, lock and join.
            auto code = 1;
            try {
                if(context->watcher && context->stopCallback) {
                    context->watcher->start(context->stopCallback);
                }
                code = context->body ? context->body() : 1;
            }
            catch(...) {
                // An exception escaping this thread would std::terminate on the
                // dispatcher and leave the SCM waiting for a status that never comes.
                code = 1;
            }
            if(context->watcher) {
                context->watcher->stop();
            }
            context->exitCode = code;
            context->report(SERVICE_STOPPED, code == 0 ? NO_ERROR : static_cast<DWORD>(code));
        }

        /// @brief Waits until the SCM reports one of `wanted`, or the timeout expires.
        std::expected<DWORD, Error> waitForState(SC_HANDLE service, DWORD wanted,
            std::chrono::milliseconds timeout, const char* action)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            auto status = SERVICE_STATUS_PROCESS {};
            for(;;) {
                auto needed = DWORD {};
                if(!::QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&status),
                       sizeof status, &needed)) {
                    return std::unexpected { winError(action, ::GetLastError()) };
                }
                if(status.dwCurrentState == wanted) {
                    return status.dwCurrentState;
                }
                if(status.dwCurrentState == SERVICE_STOPPED && wanted != SERVICE_STOPPED) {
                    return std::unexpected { Error::make(ErrorCode::Failed,
                        std::string { action } + ": the service stopped during the operation") };
                }
                if(std::chrono::steady_clock::now() >= deadline) {
                    return std::unexpected { Error::make(ErrorCode::Timeout,
                        std::string { action } + ": the service did not reach the expected state in time", 0,
                        "check the Windows Event Log for service errors") };
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }

        /// @brief Opens the service manager with the narrowest rights the call needs.
        ScHandle openManager(DWORD access)
        {
            return ScHandle { ::OpenSCManagerW(nullptr, nullptr, access) };
        }

        /// @brief Opens the service, remembering that "absent" is not an error here.
        ScHandle openService(SC_HANDLE manager, const std::wstring& name, DWORD access, DWORD& error)
        {
            auto service = ScHandle { ::OpenServiceW(manager, name.c_str(), access) };
            error = service ? ERROR_SUCCESS : ::GetLastError();
            return service;
        }

        std::expected<void, Error> configure(SC_HANDLE service, const ServiceSpec& spec)
        {
            const auto command = commandLine(spec);
            if(!::ChangeServiceConfigW(service, SERVICE_NO_CHANGE, startType(spec), SERVICE_NO_CHANGE,
                   command.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, widen(spec.displayName).c_str())) {
                return std::unexpected { winError("Cannot update the service configuration", ::GetLastError()) };
            }
            auto description = SERVICE_DESCRIPTIONW {};
            auto descriptionText = widen(spec.description);
            description.lpDescription = descriptionText.empty() ? nullptr : descriptionText.data();
            if(!::ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description)) {
                return std::unexpected { winError("Cannot set the service description", ::GetLastError()) };
            }
            if(spec.autoStart) {
                // The flag is only defined for auto-start services; setting it on a
                // demand-start service is rejected by some SCM versions.
                auto delayed = SERVICE_DELAYED_AUTO_START_INFO { spec.delayedAutoStart ? TRUE : FALSE };
                if(!::ChangeServiceConfig2W(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &delayed)) {
                    return std::unexpected { winError("Cannot set the delayed auto-start flag", ::GetLastError()) };
                }
            }
            if(spec.restart != RestartPolicy::Never) {
                // Restart on every failure, with a long reset period: a crash-looping
                // service must be visible as "keeps restarting", not silently retried
                // every 10 seconds forever.
                auto actions = std::array<SC_ACTION, 3> {
                    SC_ACTION { SC_ACTION_RESTART, static_cast<DWORD>(spec.restartDelay.count() * 1000) },
                    SC_ACTION { SC_ACTION_RESTART, static_cast<DWORD>(spec.restartDelay.count() * 2000) },
                    SC_ACTION { SC_ACTION_RESTART, static_cast<DWORD>(spec.restartDelay.count() * 4000) },
                };
                auto failure = SERVICE_FAILURE_ACTIONSW {};
                failure.dwResetPeriod = 24 * 60 * 60;
                failure.cActions = static_cast<DWORD>(actions.size());
                failure.lpsaActions = actions.data();
                if(!::ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure)) {
                    return std::unexpected { winError("Cannot set the service failure actions", ::GetLastError()) };
                }
            }
            else {
                // RestartPolicy::Never must clear actions left by a previous install,
                // otherwise the SCM keeps restarting a service the caller asked to stop.
                auto actions = std::array<SC_ACTION, 1> { SC_ACTION { SC_ACTION_NONE, 0 } };
                auto failure = SERVICE_FAILURE_ACTIONSW {};
                failure.dwResetPeriod = 0;
                failure.cActions = static_cast<DWORD>(actions.size());
                failure.lpsaActions = actions.data();
                if(!::ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure)) {
                    return std::unexpected { winError("Cannot clear the service failure actions", ::GetLastError()) };
                }
            }
            return {};
        }

        /// @brief Requests a stop and waits for STOPPED within `timeout`.
        ///
        /// `ControlService` returns ERROR_SERVICE_CANNOT_ACCEPT_CTRL (1052) while the
        /// service is still START_PENDING, so the request is retried; treating 1052 as
        /// fatal is why "stop during start" is a classic wrapper bug.
        std::expected<void, Error> stopService(SC_HANDLE service, std::chrono::milliseconds timeout)
        {
            auto status = SERVICE_STATUS {};
            auto probe = SERVICE_STATUS_PROCESS {};
            auto needed = DWORD {};
            if(::QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&probe), sizeof probe,
                   &needed)) {
                if(probe.dwCurrentState == SERVICE_STOPPED) {
                    return {};
                }
                if(probe.dwCurrentState == SERVICE_STOP_PENDING) {
                    if(auto stopped = waitForState(service, SERVICE_STOPPED, timeout, "Stopping the service");
                        !stopped) {
                        return std::unexpected { stopped.error() };
                    }
                    return {};
                }
            }
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            for(;;) {
                if(::ControlService(service, SERVICE_CONTROL_STOP, &status)) {
                    break;
                }
                const auto code = ::GetLastError();
                if(code == ERROR_SERVICE_NOT_ACTIVE) {
                    return {}; // Already stopped: the goal state.
                }
                if(code == ERROR_SERVICE_CANNOT_ACCEPT_CTRL && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }
                return std::unexpected { winError("Cannot stop the service", code) };
            }
            if(auto stopped = waitForState(service, SERVICE_STOPPED, timeout, "Stopping the service"); !stopped) {
                return std::unexpected { stopped.error() };
            }
            return {};
        }

        Error unsupported(const std::string& message, const std::string& hint = {})
        {
            return Error::make(ErrorCode::Unsupported, message, 0, hint);
        }
    }

    std::filesystem::path executablePath(const ServiceSpec& spec)
    {
        if(!spec.executable.empty()) {
            auto error = std::error_code {};
            const auto absolute = std::filesystem::absolute(spec.executable, error);
            return error ? spec.executable : absolute;
        }
        auto buffer = std::wstring(32768, L'\0');
        const auto length = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if(length == 0) {
            return {};
        }
        buffer.resize(length);
        return std::filesystem::path { buffer };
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
            spec.name = narrow(spec.executable.stem().wstring());
        }
        if(spec.displayName.empty()) {
            spec.displayName = spec.name;
        }
        if(spec.workingDirectory.empty() && !spec.executable.empty()) {
            spec.workingDirectory = spec.executable.parent_path();
        }
        return spec;
    }

    std::expected<void, Error> install(const ServiceSpec& spec)
    {
        const auto executable = executablePath(spec);
        std::error_code existsCode;
        if(executable.empty() || !std::filesystem::exists(executable, existsCode)) {
            return std::unexpected { Error::make(ErrorCode::InvalidSpec,
                "Service executable does not exist: " + executable.string(), 0,
                "build and install the executable before registering the service") };
        }
        auto manager = openManager(SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
        if(!manager) {
            return std::unexpected { winError("Cannot open the service control manager", ::GetLastError()) };
        }
        const auto name = serviceNameW(spec);
        const auto command = commandLine(spec);

        // Upsert: CreateService is create-only, so an existing record is reconfigured.
        // Without this an upgrade leaves a stale ImagePath and the service starts the
        // previous executable, or fails with 1053.
        for(auto attempt = 0; attempt < 2; ++attempt) {
            auto error = DWORD {};
            auto existing = openService(manager.handle, name,
                SERVICE_CHANGE_CONFIG | SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS, error);
            if(existing) {
                if(auto configured = configure(existing.handle, spec); !configured) {
                    return configured;
                }
                return {};
            }
            if(error == ERROR_SERVICE_MARKED_FOR_DELETE) {
                // DeleteService only marks the record; it disappears when the last handle
                // closes. Rushing here is what produces "service already exists" loops.
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            if(error != ERROR_SERVICE_DOES_NOT_EXIST) {
                return std::unexpected { winError("Cannot open the service", error) };
            }
            auto service = ScHandle { ::CreateServiceW(manager.handle, name.c_str(), widen(spec.displayName).c_str(),
                SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, startType(spec), SERVICE_ERROR_NORMAL, command.c_str(),
                nullptr, nullptr, nullptr, nullptr, nullptr) };
            if(!service) {
                const auto code = ::GetLastError();
                if(code == ERROR_SERVICE_EXISTS || code == ERROR_DUPLICATE_SERVICE_NAME) {
                    // Lost a race with another installer: fall through to the upsert path.
                    continue;
                }
                return std::unexpected { winError("Cannot create the service", code) };
            }
            if(auto configured = configure(service.handle, spec); !configured) {
                // Do not leave a half-configured service behind.
                static_cast<void>(::DeleteService(service.handle));
                return configured;
            }
            return {};
        }
        return std::unexpected { Error::make(ErrorCode::SupervisorError,
            "The service is marked for deletion and did not disappear", ERROR_SERVICE_MARKED_FOR_DELETE,
            "reboot or wait for the SCM to finish deleting it") };
    }

    std::expected<void, Error> uninstall(const ServiceSpec& spec)
    {
        auto manager = openManager(SC_MANAGER_CONNECT);
        if(!manager) {
            return std::unexpected { winError("Cannot open the service control manager", ::GetLastError()) };
        }
        const auto name = serviceNameW(spec);
        auto error = DWORD {};
        auto service = openService(manager.handle, name, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE, error);
        if(!service) {
            if(error == ERROR_SERVICE_DOES_NOT_EXIST) {
                return {}; // Idempotent by contract.
            }
            return std::unexpected { winError("Cannot open the service", error) };
        }
        // Wait for a real STOPPED before deleting. DeleteService only marks the record;
        // while the process still runs, the caller would get "success" for an uninstall
        // that did not actually stop anything.
        if(auto stopped = stopService(service.handle, stopTimeout); !stopped) {
            return std::unexpected { stopped.error() };
        }
        if(!::DeleteService(service.handle)) {
            const auto code = ::GetLastError();
            if(code == ERROR_SERVICE_MARKED_FOR_DELETE || code == ERROR_SERVICE_DOES_NOT_EXIST) {
                return {}; // Already being removed / removed: idempotent success.
            }
            return std::unexpected { winError("Cannot delete the service", code) };
        }
        // The handle must be closed for the deletion to complete; ScHandle does that.
        return {};
    }

    std::expected<void, Error> start(const ServiceSpec& spec)
    {
        auto manager = openManager(SC_MANAGER_CONNECT);
        if(!manager) {
            return std::unexpected { winError("Cannot open the service control manager", ::GetLastError()) };
        }
        auto error = DWORD {};
        auto service = openService(manager.handle, serviceNameW(spec), SERVICE_START | SERVICE_QUERY_STATUS, error);
        if(!service) {
            return std::unexpected { winError("Cannot open the service", error) };
        }
        if(!::StartServiceW(service.handle, 0, nullptr)) {
            const auto code = ::GetLastError();
            // Already running is the goal state, not a failure.
            if(code != ERROR_SERVICE_ALREADY_RUNNING) {
                auto failure = winError("Cannot start the service", code);
                if(code == ERROR_SERVICE_DISABLED) {
                    failure.hint = "the service is disabled; enable it or reinstall with autoStart";
                }
                return std::unexpected { failure };
            }
        }
        // StartServiceW returns before the process reaches RUNNING; a start that fails
        // immediately must be reported as a start failure, not as success.
        if(auto running = waitForState(service.handle, SERVICE_RUNNING, std::chrono::seconds(30), "Starting the service");
            !running) {
            return std::unexpected { running.error() };
        }
        return {};
    }

    std::expected<void, Error> stop(const ServiceSpec& spec, std::chrono::milliseconds timeout)
    {
        auto manager = openManager(SC_MANAGER_CONNECT);
        if(!manager) {
            return std::unexpected { winError("Cannot open the service control manager", ::GetLastError()) };
        }
        auto error = DWORD {};
        auto service = openService(manager.handle, serviceNameW(spec), SERVICE_STOP | SERVICE_QUERY_STATUS, error);
        if(!service) {
            return std::unexpected { winError("Cannot open the service", error) };
        }
        return stopService(service.handle, timeout);
    }

    std::expected<Status, Error> query(const ServiceSpec& spec)
    {
        auto manager = openManager(SC_MANAGER_CONNECT);
        if(!manager) {
            return std::unexpected { winError("Cannot open the service control manager", ::GetLastError()) };
        }
        auto error = DWORD {};
        auto service = openService(manager.handle, serviceNameW(spec), SERVICE_QUERY_STATUS, error);
        if(!service) {
            if(error == ERROR_SERVICE_DOES_NOT_EXIST) {
                return Status { State::NotInstalled, 0, {}, "not installed" };
            }
            return std::unexpected { winError("Cannot open the service", error) };
        }
        auto status = SERVICE_STATUS_PROCESS {};
        auto needed = DWORD {};
        if(!::QueryServiceStatusEx(service.handle, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&status),
               sizeof status, &needed)) {
            return std::unexpected { winError("Cannot query the service status", ::GetLastError()) };
        }
        auto state = State::Unknown;
        switch(status.dwCurrentState) {
        case SERVICE_RUNNING: state = State::Running; break;
        case SERVICE_START_PENDING: state = State::Starting; break;
        case SERVICE_STOP_PENDING: state = State::Stopping; break;
        case SERVICE_STOPPED:
            // A stopped service with a failure exit code is a failed service.
            state = status.dwWin32ExitCode != NO_ERROR && status.dwWin32ExitCode != ERROR_SERVICE_NEVER_STARTED
                ? State::Failed
                : State::Stopped;
            break;
        case SERVICE_PAUSED:
        case SERVICE_PAUSE_PENDING:
        case SERVICE_CONTINUE_PENDING:
            // A paused service is not executing the body; calling that "running" hides
            // a stuck service from the caller.
            state = State::Unknown;
            break;
        default: state = State::Unknown; break;
        }
        const auto detail = status.dwCurrentState == SERVICE_RUNNING ? std::string { "running" }
            : systemMessage(status.dwWin32ExitCode);
        return Status { state, status.dwProcessId, {}, detail };
    }

    std::expected<int, Error> run(const ServiceSpec& spec, const std::function<int()>& body,
        const std::function<void()>& onStop)
    {
        auto contextValue = ServiceContext {};
        contextValue.body = body;
        contextValue.stopCallback = onStop;
        contextValue.name = serviceNameW(spec);
        contextValue.channel = std::make_unique<StopChannel>();
        if(auto installed = contextValue.channel->install(); !installed) {
            return std::unexpected { installed.error() };
        }
        auto watcher = StopWatcher {};
        contextValue.watcher = &watcher;
        context = &contextValue;

        auto table = std::array<SERVICE_TABLE_ENTRYW, 2> {
            SERVICE_TABLE_ENTRYW { const_cast<LPWSTR>(contextValue.name.c_str()), serviceMain },
            SERVICE_TABLE_ENTRYW { nullptr, nullptr },
        };
        // Must be called on the thread that owns main(), before anything slow.
        if(!::StartServiceCtrlDispatcherW(table.data())) {
            const auto code = ::GetLastError();
            context = nullptr;
            if(code == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                return std::unexpected { unsupported(
                    "This process was not started by the Service Control Manager",
                    "run without the service verb, or use the console mode") };
            }
            return std::unexpected { winError("Cannot start the service dispatcher", code) };
        }
        context = nullptr;
        markSupervised(false);
        return contextValue.exitCode;
    }
}

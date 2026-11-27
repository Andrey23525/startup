#include "startup/service.h"

#include <algorithm>
#include <cctype>
#include <system_error>

#include "backend.h"

namespace startup {
    const char* toString(State state)
    {
        switch(state) {
        case State::Unknown: return "unknown";
        case State::NotInstalled: return "not-installed";
        case State::Stopped: return "stopped";
        case State::Starting: return "starting";
        case State::Running: return "running";
        case State::Stopping: return "stopping";
        case State::Failed: return "failed";
        }
        return "unknown";
    }

    const char* toString(Account account)
    {
        return account == Account::System ? "system" : "current-user";
    }

    const char* toString(RestartPolicy policy)
    {
        switch(policy) {
        case RestartPolicy::Never: return "never";
        case RestartPolicy::OnFailure: return "on-failure";
        case RestartPolicy::Always: return "always";
        }
        return "on-failure";
    }

    std::optional<Error> validate(const ServiceSpec& spec)
    {
        if(spec.name.empty()) {
            return Error::make(ErrorCode::InvalidSpec, "Service name is empty");
        }
        if(spec.name.size() > 64) {
            return Error::make(ErrorCode::InvalidSpec, "Service name is longer than 64 bytes: " + spec.name);
        }
        const auto valid = std::all_of(spec.name.begin(), spec.name.end(), [](char character) {
            return std::isalnum(static_cast<unsigned char>(character)) || character == '_' || character == '-'
                || character == '.';
        });
        if(!valid || spec.name.front() == '.' || spec.name.front() == '-') {
            return Error::make(ErrorCode::InvalidSpec,
                "Service name must match [A-Za-z0-9][A-Za-z0-9_.-]*: " + spec.name);
        }
        for(const auto& [key, value] : spec.environment) {
            static_cast<void>(value);
            if(key.empty() || key.find('=') != std::string::npos) {
                return Error::make(ErrorCode::InvalidSpec, "Invalid environment variable name: " + key);
            }
        }
        if(spec.restartDelay < std::chrono::seconds(0)) {
            return Error::make(ErrorCode::InvalidSpec, "Service restart delay cannot be negative");
        }
        if(spec.restartDelay > std::chrono::hours(24)) {
            // The Windows failure action stores milliseconds in a DWORD and multiplies
            // the configured delay; a larger value would silently wrap.
            return Error::make(ErrorCode::InvalidSpec, "Service restart delay is longer than 24 hours");
        }
        // Display name and description become single-line unit fields and registry /
        // service database strings; a raw newline would inject a second directive.
        const auto controlFree = [](const std::string& value) {
            return std::none_of(value.begin(), value.end(), [](char character) {
                const auto byte = static_cast<unsigned char>(character);
                return byte < 0x20 || byte == 0x7f;
            });
        };
        if(!controlFree(spec.displayName)) {
            return Error::make(ErrorCode::InvalidSpec, "Service display name contains a control character");
        }
        if(!controlFree(spec.description)) {
            return Error::make(ErrorCode::InvalidSpec, "Service description contains a control character");
        }
        if(spec.environment.size() > 128) {
            return Error::make(ErrorCode::InvalidSpec, "Too many environment variables");
        }
        if(spec.arguments.size() > 256) {
            return Error::make(ErrorCode::InvalidSpec, "Too many service arguments");
        }
        // Unit names go into After= / WantedBy= verbatim; anything outside the systemd
        // name alphabet would inject a second directive into the unit file.
        const auto validUnit = [](const std::string& value) {
            if(value.empty() || value.size() > 255) {
                return false;
            }
            return std::all_of(value.begin(), value.end(), [](char character) {
                return std::isalnum(static_cast<unsigned char>(character)) || character == '_' || character == '-'
                    || character == '.' || character == '@' || character == ':' || character == '\\';
            });
        };
        for(const auto& unit : spec.after) {
            if(!validUnit(unit)) {
                return Error::make(ErrorCode::InvalidSpec, "Invalid unit in After=: " + unit);
            }
        }
        if(!validUnit(spec.wantedBy)) {
            return Error::make(ErrorCode::InvalidSpec, "Invalid unit in WantedBy=: " + spec.wantedBy);
        }
        const auto validUser = [](const std::string& value) {
            return std::all_of(value.begin(), value.end(), [](char character) {
                return std::isalnum(static_cast<unsigned char>(character)) || character == '_' || character == '-'
                    || character == '.';
            });
        };
        if(!spec.runAsUser.empty() && !validUser(spec.runAsUser)) {
            return Error::make(ErrorCode::InvalidSpec, "Invalid runAsUser: " + spec.runAsUser);
        }
        if(spec.workingDirectory.string().find('\n') != std::string::npos) {
            return Error::make(ErrorCode::InvalidSpec, "Working directory contains a newline");
        }
        return std::nullopt;
    }

    static std::optional<Error> rejectAccount(const ServiceSpec& spec)
    {
#ifdef _WIN32
        if(spec.account == Account::CurrentUser) {
            return Error::make(ErrorCode::Unsupported,
                "Windows services cannot run as an interactive user without stored credentials", 0,
                "use startup::setAutostartEnabled for per-user login start instead of a service");
        }
#else
        static_cast<void>(spec);
#endif
        return std::nullopt;
    }

    Service::Service(ServiceSpec spec)
        : spec_(detail::normalize(std::move(spec)))
    {
    }

    std::expected<void, Error> Service::install()
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        if(auto error = rejectAccount(spec_)) {
            return std::unexpected { *error };
        }
        return detail::install(spec_);
    }

    std::expected<void, Error> Service::uninstall()
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        return detail::uninstall(spec_);
    }

    std::expected<void, Error> Service::start()
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        return detail::start(spec_);
    }

    std::expected<void, Error> Service::stop(std::chrono::milliseconds timeout)
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        return detail::stop(spec_, timeout);
    }

    std::expected<void, Error> Service::restart(std::chrono::milliseconds timeout)
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        const auto current = detail::query(spec_);
        if(!current) {
            return std::unexpected { current.error() };
        }
        if(current->state == State::Running || current->state == State::Starting) {
            if(auto stopped = detail::stop(spec_, timeout); !stopped) {
                return stopped;
            }
        }
        return detail::start(spec_);
    }

    std::expected<Status, Error> Service::query() const
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        return detail::query(spec_);
    }

    std::expected<int, Error> runSupervised(const ServiceSpec& spec, const std::function<int()>& body,
        const std::function<void()>& onStop)
    {
        const auto normalized = detail::normalize(spec);
        if(auto error = validate(normalized)) {
            return std::unexpected { *error };
        }
        if(auto error = rejectAccount(normalized)) {
            return std::unexpected { *error };
        }
        return detail::run(normalized, body, onStop);
    }

    std::expected<void, Error> Service::installAndStart()
    {
        if(auto error = validate(spec_)) {
            return std::unexpected { *error };
        }
        // Roll back only what this call created: deleting a pre-existing, working
        // installation because the new build failed to start is a classic uninstaller bug.
        const auto before = detail::query(spec_);
        const auto wasInstalled = before && before->state != State::NotInstalled;
        if(auto installed = install(); !installed) {
            return installed;
        }
        if(auto started = start(); !started) {
            if(!wasInstalled) {
                static_cast<void>(detail::uninstall(spec_));
            }
            return started;
        }
        return {};
    }
}

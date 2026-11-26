#pragma once

#include <functional>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "startup/error.h"
#include "startup/export.h"
#include "startup/service.h"

namespace startup {
    /// @brief A verb the process is asked to perform.
    enum class Action {
        Console,    ///< No `--service`: run the application normally.
        Run,        ///< `--service run`: become the supervised process.
        Install,
        Uninstall,
        Start,
        Stop,
        Restart,
        Status,
    };

    /// @brief Parsed service-related command line.
    ///
    /// Only the tokens the library owns are consumed; everything after a standalone
    /// `--` is opaque pass-through for the application or for the supervised child.
    struct Invocation {
        Action action = Action::Console;
        /// `--name <name>`: overrides `ServiceSpec::name` for this invocation.
        std::string name;
        /// Tokens after `--`, untouched. They are appended to `ServiceSpec::arguments`
        /// at install time and ignored by the other verbs.
        std::vector<std::string> passthrough;
    };

    /// @brief Parses service verbs without touching the rest of the CLI.
    ///
    /// Accepts `--service <verb>`, `--service=<verb>`, `--name <name>` when the caller
    /// wants a name override, and `--` for pass-through. Unknown `--service` verbs are a
    /// usage error, not a silent fallback to console: falling back would start a second
    /// copy of a daemon every time an installer typo happened.
    [[nodiscard]] STARTUP_API std::expected<Invocation, Error> parseCommandLine(
        int argc, const char* const argv[], std::string_view option = "--service");

    [[nodiscard]] STARTUP_API std::string usage(std::string_view program, std::string_view option = "--service");

    /// @brief Full CLI for a self-installing service; returns the process exit code.
    ///
    /// Handles Console/Run/Install/Uninstall/Start/Stop/Restart/Status, installs the
    /// stop handler for console mode, and prints diagnostics to stderr. On Windows a
    /// `Run` invocation that was not started by the SCM (i.e. a human typed it) falls
    /// back to console mode instead of failing with a cryptic 1063.
    ///
    /// `body` is the application's engine: it must return the process exit code and
    /// must return promptly once `onStop` is called. `onStop` is required for the `run`
    /// verb; without it a stop request cannot reach the engine (see `runSupervised`).
    [[nodiscard]] STARTUP_API int runMain(int argc, const char* const argv[], ServiceSpec spec,
        const std::function<int()>& body, const std::function<void()>& onStop = {});
}

#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "startup/error.h"

namespace startup::detail {
    /// @brief Result of an external supervisor command.
    struct ProcessResult {
        int exitCode = -1;
        std::string out;
        std::string err;
    };

    /// @brief Runs a command without a shell, capturing stdout and stderr.
    ///
    /// No shell on purpose: service names, unit paths and user names must never be
    /// re-parsed by `sh`. The timeout kills the process group so a hanging `systemctl`
    /// cannot wedge an installer.
    [[nodiscard]] std::expected<ProcessResult, Error> runCommand(const std::vector<std::string>& arguments,
        std::chrono::milliseconds timeout = std::chrono::seconds(30));

    /// @brief True when the executable exists on PATH and is runnable.
    [[nodiscard]] bool commandExists(const std::string& name);

    /// @brief First line of stderr/stdout, trimmed; for embedding in a message.
    [[nodiscard]] std::string firstLine(const std::string& text);
}

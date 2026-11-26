#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace startup {
    /// @brief Stable, caller-facing failure classification.
    ///
    /// Native error numbers are meaningful only next to `nativeCode`; `code` is what
    /// application code is supposed to branch on, so a new backend cannot change it.
    enum class ErrorCode {
        None,
        InvalidSpec,      ///< The ServiceSpec is malformed; nothing was attempted.
        InvalidArgument,  ///< Bad command-line usage.
        AccessDenied,     ///< The caller lacks the privilege the operation needs.
        NotFound,         ///< The service is not installed.
        AlreadyExists,    ///< The service exists and the operation does not tolerate that.
        AlreadyRunning,
        NotRunning,
        Unsupported,      ///< Platform cannot host this service model (no systemd, Flatpak, ...).
        SupervisorError,  ///< The service manager rejected the request.
        IoError,          ///< The unit file / registry key could not be read or written.
        Failed,           ///< The service exists but its state is failed.
        Timeout,
        Internal,
    };

    /// @brief Diagnostics of a failed operation.
    ///
    /// `message` is a full human sentence; `hint` is optional remediation, printed
    /// only when it adds information the message does not already carry.
    struct Error {
        ErrorCode code = ErrorCode::None;
        std::string message;
        std::string hint;
        long nativeCode = 0;

        [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::None; }
        explicit operator bool() const noexcept { return code != ErrorCode::None; }

        /// @brief Builds an error; `nativeCode` keeps the platform errno / Win32 code.
        static Error make(ErrorCode code, std::string message, long nativeCode = 0, std::string hint = {})
        {
            Error error;
            error.code = code;
            error.message = std::move(message);
            error.hint = std::move(hint);
            error.nativeCode = nativeCode;
            return error;
        }
    };

    /// @brief One-line rendering for logs and CLI output.
    inline std::string toString(const Error& error)
    {
        auto text = error.message;
        if(!error.hint.empty()) {
            text += " (" + error.hint + ")";
        }
        return text;
    }
}

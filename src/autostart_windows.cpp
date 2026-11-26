#include "startup/autostart.h"

// Windows login autostart: one value under HKCU\...\CurrentVersion\Run.
// Per-user, no elevation, starts at sign-in. Task Manager shows it and users can
// disable it there, which is the correct amount of control for a login item.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>

#include "win_quote.h"

namespace startup {
    namespace {
        constexpr auto runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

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

        std::string narrow(std::wstring_view text)
        {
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

        std::wstring commandLine(const AutostartSpec& spec)
        {
            auto error = std::error_code {};
            auto executable = spec.executable;
            const auto absolute = std::filesystem::absolute(executable, error);
            if(!error) {
                executable = absolute;
            }
            auto command = detail::quoteWindowsArgument(executable.wstring(), true);
            for(const auto& argument : spec.arguments) {
                command += L' ';
                command += detail::quoteWindowsArgument(widen(argument));
            }
            return command;
        }

        Error registryError(const std::string& action, LSTATUS status)
        {
            auto error = Error::make(ErrorCode::IoError, action + ": Win32 error " + std::to_string(status),
                static_cast<long>(status));
            if(status == ERROR_ACCESS_DENIED) {
                error.code = ErrorCode::AccessDenied;
                error.hint = "the Run key belongs to the current user; check the process token";
            }
            return error;
        }
    }

    bool supportsAutostart()
    {
        return true;
    }

    namespace {
        /// @brief Rejects names that could escape the Run key namespace or inject lines.
        std::optional<Error> validateAutostart(const AutostartSpec& spec)
        {
            if(spec.name.empty()) {
                return Error::make(ErrorCode::InvalidSpec, "Autostart name is empty");
            }
            const auto validName = std::all_of(spec.name.begin(), spec.name.end(), [](char character) {
                return std::isalnum(static_cast<unsigned char>(character)) || character == '_' || character == '-'
                    || character == '.';
            });
            if(!validName || spec.name.front() == '.') {
                return Error::make(ErrorCode::InvalidSpec,
                    "Autostart name must match [A-Za-z0-9][A-Za-z0-9_.-]*: " + spec.name);
            }
            const auto singleLine = [](const std::string& value) {
                return std::none_of(value.begin(), value.end(), [](char character) {
                    const auto byte = static_cast<unsigned char>(character);
                    return byte < 0x20 || byte == 0x7f;
                });
            };
            if(!singleLine(spec.displayName) || !singleLine(spec.comment) || !singleLine(spec.icon)) {
                return Error::make(ErrorCode::InvalidSpec,
                    "Autostart display name, comment and icon must be single-line");
            }
            return std::nullopt;
        }
    }

    std::expected<void, Error> setAutostartEnabled(const AutostartSpec& spec, bool enabled)
    {
        if(auto error = validateAutostart(spec)) {
            return std::unexpected { *error };
        }
        if(spec.executable.empty()) {
            return std::unexpected { Error::make(ErrorCode::InvalidSpec,
                "Autostart requires an explicit executable") };
        }
        auto key = HKEY {};
        const auto opened = ::RegCreateKeyExW(HKEY_CURRENT_USER, runKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE,
            nullptr, &key, nullptr);
        if(opened != ERROR_SUCCESS) {
            return std::unexpected { registryError("Cannot open the Run registry key", opened) };
        }
        const auto name = widen(spec.name);
        if(enabled) {
            const auto command = commandLine(spec);
            const auto bytes = static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t));
            const auto written = ::RegSetValueExW(key, name.c_str(), 0, REG_SZ,
                reinterpret_cast<const BYTE*>(command.c_str()), bytes);
            ::RegCloseKey(key);
            if(written != ERROR_SUCCESS) {
                return std::unexpected { registryError("Cannot register the login item", written) };
            }
            return {};
        }
        const auto removed = ::RegDeleteValueW(key, name.c_str());
        ::RegCloseKey(key);
        if(removed != ERROR_SUCCESS && removed != ERROR_FILE_NOT_FOUND) {
            return std::unexpected { registryError("Cannot remove the login item", removed) };
        }
        return {};
    }

    std::expected<bool, Error> isAutostartEnabled(const AutostartSpec& spec)
    {
        auto key = HKEY {};
        const auto opened = ::RegOpenKeyExW(HKEY_CURRENT_USER, runKey, 0, KEY_QUERY_VALUE, &key);
        if(opened == ERROR_FILE_NOT_FOUND) {
            return false;
        }
        if(opened != ERROR_SUCCESS) {
            return std::unexpected { registryError("Cannot open the Run registry key", opened) };
        }
        auto type = DWORD {};
        auto size = DWORD {};
        auto status = ::RegQueryValueExW(key, widen(spec.name).c_str(), nullptr, &type, nullptr, &size);
        if(status == ERROR_FILE_NOT_FOUND) {
            ::RegCloseKey(key);
            return false;
        }
        if(status != ERROR_SUCCESS || type != REG_SZ || size == 0) {
            ::RegCloseKey(key);
            if(status != ERROR_SUCCESS) {
                return std::unexpected { registryError("Cannot read the login item", status) };
            }
            return false;
        }
        auto stored = std::wstring(size / sizeof(wchar_t), L'\0');
        status = ::RegQueryValueExW(key, widen(spec.name).c_str(), nullptr, &type,
            reinterpret_cast<BYTE*>(stored.data()), &size);
        ::RegCloseKey(key);
        if(status != ERROR_SUCCESS) {
            return std::unexpected { registryError("Cannot read the login item", status) };
        }
        while(!stored.empty() && stored.back() == L'\0') {
            stored.pop_back();
        }
        // Compare the exact command: a moved executable or changed arguments mean the
        // entry is stale, and "stale" must read as "not enabled" so the caller rewrites it.
        const auto expected = commandLine(spec);
        if(stored.size() != expected.size()) {
            return false;
        }
        return ::CompareStringOrdinal(stored.c_str(), static_cast<int>(stored.size()), expected.c_str(),
                   static_cast<int>(expected.size()), TRUE)
            == CSTR_EQUAL;
    }
}

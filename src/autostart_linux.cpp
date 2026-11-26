#include "startup/autostart.h"

// Linux login autostart: one .desktop file in the user's XDG autostart directory.
// This is a per-session mechanism, not a service: no root, no boot, no supervisor.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <random>
#include <sstream>

#include <sys/stat.h>
#include <unistd.h>

namespace startup {
    namespace {
        namespace fs = std::filesystem;

        fs::path testRoot()
        {
#if defined(STARTUP_TESTING)
            const auto* value = std::getenv("STARTUP_ROOT");
            if(value && *value != '\0') {
                return fs::path { value };
            }
#endif
            return {};
        }

        fs::path autostartDirectory()
        {
            if(const auto* value = std::getenv("XDG_CONFIG_HOME"); value && *value != '\0') {
                return testRoot() / fs::path { value }.relative_path() / "autostart";
            }
            if(const auto* home = std::getenv("HOME"); home && *home != '\0') {
                return testRoot() / fs::path { home }.relative_path() / ".config/autostart";
            }
            return testRoot() / ".config/autostart";
        }

        fs::path desktopPath(const AutostartSpec& spec)
        {
            return autostartDirectory() / (spec.name + ".desktop");
        }

        bool isFlatpak()
        {
            return fs::exists("/.flatpak-info");
        }

        /// @brief Exec quoting for a .desktop file.
        ///
        /// The Desktop Entry spec parses Exec with its own rules: arguments may be
        /// double-quoted, inside quotes `"`, `` ` ``, `$` and `\` must be backslash
        /// escaped, and a literal percent must be written `%%` because `%` starts a
        /// field code (`%f`, `%u`, ...). A shell-style quoting is wrong here.
        std::string quoteDesktopArgument(const std::string& value)
        {
            auto quoted = std::string { '"' };
            for(const auto character : value) {
                if(character == '"' || character == '`' || character == '$' || character == '\\') {
                    quoted += '\\';
                }
                quoted += character;
                if(character == '%') {
                    quoted += '%';
                }
            }
            quoted += '"';
            return quoted;
        }

        std::string desktopFile(const AutostartSpec& spec)
        {
            auto executable = spec.executable;
            auto pathError = std::error_code {};
            const auto absolute = fs::absolute(executable, pathError);
            if(!pathError) {
                executable = absolute;
            }
            auto exec = quoteDesktopArgument(executable.string());
            for(const auto& argument : spec.arguments) {
                exec += ' ';
                exec += quoteDesktopArgument(argument);
            }
            auto text = std::string { "[Desktop Entry]\n" };
            text += "Type=Application\n";
            text += "Version=1.0\n";
            text += "Name=" + (spec.displayName.empty() ? spec.name : spec.displayName) + "\n";
            if(!spec.comment.empty()) {
                text += "Comment=" + spec.comment + "\n";
            }
            if(!spec.icon.empty()) {
                text += "Icon=" + spec.icon + "\n";
            }
            text += "Exec=" + exec + "\n";
            text += "Terminal=false\n";
            // Hidden=false + the GNOME key: a stale `Hidden=true` left by a desktop
            // environment's "remove from startup" action would otherwise keep winning.
            text += "Hidden=false\n";
            text += "X-GNOME-Autostart-enabled=true\n";
            if(spec.gnomeDelaySeconds > 0) {
                text += "X-GNOME-Autostart-Delay=" + std::to_string(spec.gnomeDelaySeconds) + "\n";
            }
            text += "X-KDE-autostart-after=panel\n";
            return text;
        }

        Error ioError(const std::string& action, const fs::path& path, int code)
        {
            return Error::make(ErrorCode::IoError, action + " " + path.string() + ": " + std::strerror(code), code);
        }
    }

    bool supportsAutostart()
    {
        return true;
    }

    namespace {
        /// @brief Validates the desktop entry name and single-line fields.
        ///
        /// The name becomes a file name ("<name>.desktop"). A name containing `/` would
        /// let the caller write outside the autostart directory, and a newline in a field
        /// would inject extra keys into the desktop entry.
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
        if(isFlatpak()) {
            return std::unexpected { Error::make(ErrorCode::Unsupported,
                "A Flatpak sandbox ignores writes to the XDG autostart directory",
                0, "request background autostart through org.freedesktop.portal.Background instead") };
        }
        if(spec.executable.empty()) {
            return std::unexpected { Error::make(ErrorCode::InvalidSpec,
                "Autostart requires an explicit executable") };
        }
        const auto path = desktopPath(spec);
        if(!enabled) {
            std::error_code code;
            fs::remove(path, code);
            if(code && code != std::errc::no_such_file_or_directory) {
                return std::unexpected { ioError("Cannot remove", path, code.value()) };
            }
            return {};
        }
        std::error_code code;
        fs::create_directories(path.parent_path(), code);
        if(code) {
            return std::unexpected { ioError("Cannot create", path.parent_path(), code.value()) };
        }
        // Temp + rename: a half-written .desktop file makes some shells show an error
        // dialog at every login, which is worse than not starting at all.
        const auto temporary = path.string() + ".tmp." + std::to_string(std::random_device {}());
        {
            auto stream = std::ofstream { temporary, std::ios::binary | std::ios::trunc };
            if(!stream) {
                return std::unexpected { ioError("Cannot write", temporary, errno) };
            }
            stream << desktopFile(spec);
            stream.flush();
            if(!stream) {
                std::error_code ignored;
                fs::remove(temporary, ignored);
                return std::unexpected { ioError("Cannot write", temporary, errno) };
            }
        }
        ::chmod(temporary.c_str(), 0644);
        fs::rename(temporary, path, code);
        if(code) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            return std::unexpected { ioError("Cannot replace", path, code.value()) };
        }
        return {};
    }

    std::expected<bool, Error> isAutostartEnabled(const AutostartSpec& spec)
    {
        const auto path = desktopPath(spec);
        auto stream = std::ifstream { path };
        if(!stream) {
            return false;
        }
        auto disabled = false;
        auto hidden = false;
        auto exec = std::string {};
        for(auto line = std::string {}; std::getline(stream, line);) {
            if(line.rfind("X-GNOME-Autostart-enabled=", 0) == 0) {
                disabled = line.substr(26) == "false";
            }
            else if(line.rfind("Hidden=", 0) == 0) {
                hidden = line.substr(7) == "true";
            }
            else if(line.rfind("Exec=", 0) == 0) {
                exec = line.substr(5);
            }
        }
        if(disabled || hidden || exec.empty()) {
            return false;
        }
        // A stale entry pointing at a removed build is the usual "it stopped starting"
        // report after an update; treat it as not enabled so the caller rewrites it.
        auto pathError = std::error_code {};
        const auto absoluteTarget = fs::absolute(spec.executable, pathError);
        const auto target = (pathError ? spec.executable : absoluteTarget).string();
        auto unquoted = std::string {};
        auto quoted = false;
        for(std::size_t index = 0; index < exec.size(); ++index) {
            const auto character = exec[index];
            if(character == '\\' && index + 1 < exec.size()) {
                unquoted += exec[++index];
                continue;
            }
            if(character == '"') {
                quoted = !quoted;
                continue;
            }
            if(!quoted && (character == ' ' || character == '\t')) {
                break;
            }
            unquoted += character;
        }
        return unquoted == target;
    }
}

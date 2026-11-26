#include "systemd_unit.h"

// Pure renderers shared by the Linux backend and the tests. They live in their own
// translation unit so unit syntax can be tested on every platform, not only where
// systemd exists.

#include <algorithm>
#include <cstdint>
#include <string>

#include "backend.h"

namespace startup::detail {
    std::string unitName(const ServiceSpec& spec)
    {
        return spec.name + ".service";
    }

    std::string escapeUnitArgument(const std::string& value)
    {
        auto escaped = std::string {};
        escaped.reserve(value.size() + 2);
        escaped += '"';
        auto backslashes = std::size_t { 0 };
        for(const auto character : value) {
            if(character == '\\') {
                ++backslashes;
                continue;
            }
            if(character == '"') {
                escaped.append(backslashes * 2 + 1, '\\');
                escaped += '"';
            }
            else {
                // Every backslash is doubled: systemd's unit parser treats a lone
                // backslash as the start of a C escape and warns about `\d` in a path.
                escaped.append(backslashes * 2, '\\');
                escaped += character;
            }
            backslashes = 0;
            if(character == '$') {
                escaped += '$';
            }
            else if(character == '%') {
                escaped += '%';
            }
        }
        if(backslashes > 0) {
            escaped.append(backslashes * 2, '\\');
        }
        escaped += '"';
        return escaped;
    }

    static std::string escapeEnvironmentValue(const std::string& value)
    {
        // systemd.exec: "Variable expansion is not performed inside the strings and the
        // '$' character has no special meaning. Specifier expansion is performed."
        // So unlike ExecStart, `$` must NOT be doubled; `%` must.
        auto escaped = std::string { '"' };
        for(const auto character : value) {
            if(character == '\\' || character == '"') {
                escaped += '\\';
            }
            escaped += character;
            if(character == '%') {
                escaped += '%';
            }
        }
        escaped += '"';
        return escaped;
    }

    namespace {
        /// @brief Replaces control characters that would break the one-line value.
        std::string oneLine(std::string text)
        {
            for(auto& character : text) {
                const auto byte = static_cast<unsigned char>(character);
                if(byte < 0x20 || byte == 0x7f) {
                    character = ' ';
                }
            }
            return text;
        }

        /// @brief Doubles `%` so systemd does not read it as a specifier.
        std::string escapeSpecifier(std::string text)
        {
            auto escaped = std::string {};
            escaped.reserve(text.size());
            for(const auto character : text) {
                escaped += character;
                if(character == '%') {
                    escaped += '%';
                }
            }
            return escaped;
        }
    }

    std::string unitText(const ServiceSpec& spec, std::uint32_t version)
    {
        const auto executable = executablePath(spec);
        const auto arguments = supervisedArguments(spec);
        auto execStart = escapeUnitArgument(executable.string());
        for(const auto& argument : arguments) {
            execStart += ' ';
            execStart += escapeUnitArgument(argument);
        }

        auto text = std::string {};
        text += "[Unit]\n";
        text += "Description=" + escapeSpecifier(oneLine(spec.displayName.empty() ? spec.name : spec.displayName)) + "\n";
        if(!spec.description.empty()) {
            text += "Documentation=local: " + escapeSpecifier(oneLine(spec.description)) + "\n";
        }
        for(const auto& unit : spec.after) {
            if(!unit.empty()) {
                text += "After=" + unit + "\n";
            }
        }
        if(std::find(spec.after.begin(), spec.after.end(), "network-online.target") != spec.after.end()) {
            text += "Wants=network-online.target\n";
        }
        text += "StartLimitIntervalSec=300\n";
        text += "StartLimitBurst=5\n";
        text += "\n[Service]\n";
        // Type=exec (v240+) turns a failed exec into a start failure instead of a
        // silent "active (running)" that stops a millisecond later. Older systemd
        // falls back to simple, the only type every version understands.
        text += version >= 240 ? "Type=exec\n" : "Type=simple\n";
        text += "ExecStart=" + execStart + "\n";
        if(!spec.workingDirectory.empty()) {
            // Tested against systemd 262: WorkingDirectory= does NOT strip surrounding
            // quotes (a quoted path fails with "path is not absolute"), and the rest of
            // the line is the path, spaces included. Only specifier expansion applies.
            text += "WorkingDirectory=" + escapeSpecifier(spec.workingDirectory.string()) + "\n";
        }
        if(!spec.runAsUser.empty() && spec.account == Account::System) {
            text += "User=" + spec.runAsUser + "\n";
        }
        for(const auto& [key, value] : spec.environment) {
            text += "Environment=" + escapeEnvironmentValue(key + "=" + value) + "\n";
        }
        switch(spec.restart) {
        case RestartPolicy::Never: text += "Restart=no\n"; break;
        case RestartPolicy::OnFailure: text += "Restart=on-failure\n"; break;
        case RestartPolicy::Always: text += "Restart=always\n"; break;
        }
        if(spec.restart != RestartPolicy::Never) {
            text += "RestartSec=" + std::to_string(spec.restartDelay.count()) + "s\n";
        }
        text += "StandardOutput=journal\n";
        text += "StandardError=journal\n";
        text += "KillMode=mixed\n";
        text += "TimeoutStopSec=30s\n";
        text += "\n[Install]\n";
        text += "WantedBy=" + (spec.account == Account::CurrentUser ? std::string { "default.target" }
                                                                   : spec.wantedBy)
            + "\n";
        return text;
    }

}

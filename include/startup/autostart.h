#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "startup/error.h"
#include "startup/export.h"
#include "startup/service.h"

namespace startup {
    /// @brief Per-login autostart: a different product from a boot-time service.
    ///
    /// A service is machine-wide, starts without a session, and is installed by an
    /// administrator. A login item starts when *this user* signs in, lives in that
    /// user's session, needs no privilege, and is what end users expect from a tray
    /// application. Both are legitimate; confusing them is the usual bug. This module
    /// covers the second one:
    ///
    /// * Windows: `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`
    /// * Linux: `$XDG_CONFIG_HOME/autostart/<name>.desktop` (freedesktop autostart spec)
    /// * Flatpak: `org.freedesktop.portal.Background.RequestBackground` is required;
    ///   a bare `.desktop` write is ignored inside the sandbox. Not implemented here
    ///   (it would drag in a D-Bus dependency); `setEnabled` reports Unsupported with
    ///   that explanation instead of pretending to work.
    ///
    /// The two mechanisms can coexist: a service for the machine, a login item for the
    /// user's own instance. Do not install both for the same daemon or it runs twice.
    struct AutostartSpec {
        /// Identifier; also the registry value name / desktop file stem.
        std::string name;
        /// Shown in GNOME/KDE startup lists and in Task Manager.
        std::string displayName;
        /// Executable. Empty means the running image.
        std::filesystem::path executable;
        std::vector<std::string> arguments;
        /// Desktop file fields, Linux only.
        std::string comment;
        std::string icon;
        /// GNOME starts login items after a delay to keep the session responsive.
        int gnomeDelaySeconds = 0;
    };

    /// @brief Writes or removes the current user's login item; idempotent.
    [[nodiscard]] STARTUP_API std::expected<void, Error> setAutostartEnabled(const AutostartSpec& spec, bool enabled);

    /// @brief Reads the current user's login item; also validates its target.
    ///
    /// Returns false for a stale entry pointing to a moved executable, which is the
    /// failure mode users report as "it does not start any more" after an update.
    [[nodiscard]] STARTUP_API std::expected<bool, Error> isAutostartEnabled(const AutostartSpec& spec);

    /// @brief Machine scope login items are not portable; this exists to fail loudly.
    [[nodiscard]] STARTUP_API bool supportsAutostart();
}

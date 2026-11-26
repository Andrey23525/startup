#pragma once

// Internal pieces of the systemd backend exposed for unit tests only: the escaping
// rules and the generated unit text are pure functions and must be testable without a
// running systemd.

#include <cstdint>
#include <string>

#include "startup/export.h"
#include "startup/service.h"

namespace startup::detail {
    /// @brief `<name>.service`, the unit the backend manages.
    [[nodiscard]] STARTUP_INTERNAL_API std::string unitName(const ServiceSpec& spec);

    /// @brief Escapes one ExecStart argument per systemd.exec quoting rules.
    [[nodiscard]] STARTUP_INTERNAL_API std::string escapeUnitArgument(const std::string& value);

    /// @brief Renders the unit file; `systemdVersion` selects Type=exec vs Type=simple.
    [[nodiscard]] STARTUP_INTERNAL_API std::string unitText(const ServiceSpec& spec, std::uint32_t systemdVersion);
}

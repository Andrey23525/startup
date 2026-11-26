#pragma once

// Windows command-line quoting, kept platform-neutral so it can be unit-tested on
// Linux: getting this wrong is a security bug (CWE-428), not a cosmetic one.

#include <string>
#include <string_view>

#include "startup/export.h"

namespace startup::detail {
    /// @brief Quotes one argument exactly as CommandLineToArgvW will parse it back.
    ///
    /// * No space, tab, newline, vertical tab or quote and not `force`: returned as is.
    /// * Otherwise wrapped in quotes; a run of n backslashes before the closing quote
    ///   becomes 2n, and before an embedded quote becomes 2n+1.
    ///
    /// The two cases naive quoting breaks are a path ending in a backslash
    /// (`C:\build\` swallows the closing quote) and an embedded quote (the argument is
    /// split in two). An unquoted ImagePath with spaces is CWE-428: Windows then tries
    /// `C:\Program.exe`.
    [[nodiscard]] STARTUP_INTERNAL_API std::wstring quoteWindowsArgument(std::wstring_view value, bool force = false);
}

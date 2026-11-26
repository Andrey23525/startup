#include "win_quote.h"

namespace startup::detail {
    std::wstring quoteWindowsArgument(std::wstring_view value, bool force)
    {
        const auto needsQuotes = force || value.empty() || value.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
        if(!needsQuotes) {
            return std::wstring { value };
        }
        auto quoted = std::wstring { L'"' };
        auto backslashes = std::size_t { 0 };
        for(const auto character : value) {
            if(character == L'\\') {
                ++backslashes;
                continue;
            }
            if(character == L'"') {
                quoted.append(backslashes * 2 + 1, L'\\');
                quoted += L'"';
            }
            else {
                quoted.append(backslashes, L'\\');
                quoted += character;
            }
            backslashes = 0;
        }
        if(backslashes > 0) {
            quoted.append(backslashes * 2, L'\\');
        }
        quoted += L'"';
        return quoted;
    }
}

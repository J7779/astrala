#pragma once

#include <string>
#include <string_view>

// The message a reference case expects here. Windows knows no file name with a trailing dot, so such a member is
// refused there one check earlier, by its name.
inline std::string expected_refusal(std::string_view want) {
#if ASTRALA_WINDOWS
    if (want.starts_with("Refused: config.json. is never")) return "Refused: invalid member name 'files/config.json./'.";
#endif
    return std::string(want);
}

#pragma once

#include <string_view>

namespace astrala::text {

// Where the last folder separator of a file path is (npos: none): '/', and on Windows the backslash as well.
[[nodiscard]] inline std::size_t last_separator(std::string_view path) noexcept {
#if ASTRALA_WINDOWS
    return path.find_last_of("/\\");
#else
    return path.rfind('/');
#endif
}

}   // namespace astrala::text

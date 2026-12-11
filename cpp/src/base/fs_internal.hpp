// Pieces of astrala::fs shared by the POSIX (fs.cpp) and Windows (fs_windows.cpp) implementations, and the few
// Windows file helpers other parts of astrala_base (log.cpp) use. Internal to astrala_base: not a public header.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::fs::detail {

// The relative path as shown in messages (cleaned, capped).
[[nodiscard]] std::string shown(std::string_view relative);

// Splits and checks a relative member name (engines._safe_member rules). On Windows each component must also be a
// name Windows stores as given: no device names (CON, NUL, COM1, ...), no trailing dot or space, no ':' (drive or
// alternate data stream), no <>"|?* or control characters.
[[nodiscard]] Result<std::vector<std::string_view>> relative_parts(std::string_view relative);

// Component-wise "p is root or below it".
[[nodiscard]] bool under(const std::filesystem::path& root, const std::filesystem::path& p) noexcept;

#if ASTRALA_WINDOWS
// Opens (creating if needed) `file` for appending, owner-only DACL on creation, without following a reparse point
// at the file (refused). Returns a C runtime descriptor (its handle has FILE_APPEND_DATA only, so every write goes
// to the end) or -1; *size_out is the size of the file when opened.
[[nodiscard]] int open_append_private(const std::filesystem::path& file, std::uint64_t* size_out) noexcept;
// Writes all of data to a C runtime descriptor with WriteFile (no 4 GB / text-mode limits of _write).
bool write_all_crt(int fd, std::string_view data) noexcept;
#endif

}   // namespace astrala::fs::detail

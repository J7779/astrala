// Process hygiene, private files and directories, passphrase input and dates for the licence generator.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/license/codec.hpp"

namespace astrala::licensing {

inline constexpr std::size_t kMinPassphrase = 12;     // characters (bytes)
inline constexpr std::size_t kMaxPassphrase = 1024;
inline constexpr std::size_t kMaxSmallFile = 16 * 1024 * 1024;

// umask 077, no core dumps, refuse root, and (release builds) PT_DENY_ATTACH. Error = refuse to run.
[[nodiscard]] Status harden_process();

// Reads a regular file (no symlinks), at most max_bytes.
[[nodiscard]] Result<std::string> read_file(const std::string& path, std::size_t max_bytes);
// Creates a new file 0600 (fails if it exists or is a symlink), writes, fsyncs.
[[nodiscard]] Status write_new_file(const std::string& path, std::string_view content);
// Atomically replaces a file (temporary file 0600 in the same directory + fsync + rename).
[[nodiscard]] Status replace_file(const std::string& path, std::string_view content);
[[nodiscard]] bool file_exists(const std::string& path) noexcept;

// The directory exists, is not a symlink, belongs to this user and has no group/other permissions.
[[nodiscard]] Status check_private_dir(const std::string& path);
// Creates the directory 0700 if missing (its parent must exist), then check_private_dir.
[[nodiscard]] Status ensure_private_dir(const std::string& path);
// A regular file of this user with no group/other permissions.
[[nodiscard]] Status check_private_file(const std::string& path);
// True if path (or its nearest existing ancestor) is inside a git work tree (an ancestor contains ".git").
[[nodiscard]] bool inside_git_repository(const std::string& path);
// Refuses paths inside a git repository or in a directory others can read or write.
[[nodiscard]] Status check_secret_location(const std::string& path);
[[nodiscard]] std::string parent_dir(const std::string& path);
[[nodiscard]] std::string join(const std::string& dir, std::string_view name);
[[nodiscard]] std::string home_dir();

// Reads a passphrase: from file descriptor `fd` (one line) when given, else from /dev/tty with echo off. With
// `confirm` (terminal only) it is asked twice and both entries must match (constant-time compare).
[[nodiscard]] Result<license::SecureBytes> read_passphrase(std::string_view prompt, std::optional<int> fd,
                                                           bool confirm, bool enforce_minimum);

[[nodiscard]] std::string current_user();
[[nodiscard]] std::int64_t unix_now() noexcept;
// "YYYY-MM-DD" -> unix seconds at 00:00:00 UTC of that day.
[[nodiscard]] Result<std::int64_t> parse_date(std::string_view text);
// unix seconds -> "YYYY-MM-DD HH:MM:SS UTC".
[[nodiscard]] std::string format_time(std::int64_t t);

}   // namespace astrala::licensing

// Resumable downloads to a file (port of astrala/hub.py `_install_resumable_downloads` and the Job progress model):
// a stable partial file that survives failures, Range + If-Range resume validated by the strong ETag, stall
// detection with bounded automatic retries and backoff, progress (bytes, total, speed), cancellation, size and
// SHA-256 verification (CommonCrypto on macOS, the crypto library elsewhere), fsync + atomic rename, nothing written outside the destination root, a
// free-space hook, and an advisory lock so two downloads of one file cannot interleave.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::netclient {

inline constexpr int kMaxDownloadAttempts = 20;                       // ceiling for DownloadOptions::max_attempts
inline constexpr std::chrono::milliseconds kSpeedWindow{5000};        // speed = bytes over the last 5 s (hub.Job)
inline constexpr std::string_view kPartialSuffix = ".incomplete";
inline constexpr std::string_view kMetaSuffix = ".meta";              // partial's validator (ETag) sidecar

struct DownloadProgress {
    std::uint64_t bytes = 0;                  // bytes in the file so far (including resumed ones)
    std::optional<std::uint64_t> total;
    double bytes_per_second = 0;
    std::uint64_t resumed_from = 0;           // bytes that were already on disk when this attempt started
    int attempt = 1;
};

struct DownloadOptions {
    std::string url;
    std::vector<Header> headers;              // e.g. Authorization for the first origin (dropped across origins)
    std::filesystem::path root;               // nothing is written outside this folder (created if missing)
    std::filesystem::path relative;           // destination below root: no absolute path, no "..", no symlink parts
    std::optional<std::filesystem::path> partial_relative;   // default: relative + ".incomplete"
    std::optional<std::uint64_t> expected_size;
    std::optional<std::string> expected_sha256;   // lower-case hex; checked over the whole file
    int max_attempts = 5;
    std::chrono::milliseconds backoff_initial{500};
    std::chrono::milliseconds backoff_max{8000};
    Stall stall{1024, std::chrono::milliseconds(20'000)};
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds lock_timeout{0};    // 0 = wait for another download of the same file until stopped
    std::chrono::milliseconds progress_interval{250};
    std::function<void(const DownloadProgress&)> on_progress;
    // Called before data is written with the bytes still needed (when known); return an error to refuse
    // (default: statvfs, error code "space").
    std::function<Status(const std::filesystem::path& dir, std::uint64_t needed)> check_free_space;
    bool keep_partial_on_checksum_error = false;   // default: a mismatching partial is deleted (hub.py)
};

struct DownloadResult {
    std::filesystem::path path;
    std::uint64_t size = 0;
    std::string sha256;              // lower-case hex of the final file
    std::string etag;                // validator of the response that produced the file, quotes removed
    std::uint64_t resumed_bytes = 0; // bytes reused from an earlier partial
    int attempts = 0;
    bool already_present = false;    // the destination existed (another download finished it); nothing fetched
};

// Downloads `options.url` to root/relative. Errors: "blocked", "invalid", "cancelled", "space", "checksum",
// "size", "http" (a 4xx answer), "io" / "stalled" / "timeout" after the last attempt.
[[nodiscard]] Result<DownloadResult> download_file(const Client& client, const DownloadOptions& options,
                                                   std::stop_token stop = {});

// SHA-256 of a file (lower-case hex). Error code "io".
[[nodiscard]] Result<std::string> sha256_file(const std::filesystem::path& path);

// SHA-256 of bytes (lower-case hex).
[[nodiscard]] std::string sha256_hex(std::string_view data);

// root/relative after checking that `relative` stays inside root: not absolute, no "..", "." or empty parts.
// Error code "blocked".
[[nodiscard]] Result<std::filesystem::path> contained_path(const std::filesystem::path& root, const std::filesystem::path& relative);

// Creates the directories of root/relative's parent one by one, refusing any part that exists as a symlink or a
// non-directory. Error code "blocked" or "io".
[[nodiscard]] Status make_parent_dirs(const std::filesystem::path& root, const std::filesystem::path& relative);

// Default free-space check: statvfs on `dir`; error "space" when fewer than `needed` bytes are available.
[[nodiscard]] Status statvfs_free_space(const std::filesystem::path& dir, std::uint64_t needed);

}   // namespace astrala::netclient

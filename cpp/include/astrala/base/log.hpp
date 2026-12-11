// Logging of the Astrala core. One process-wide logger, thread-safe, writing to stderr and/or a size-rotated file.
//
// Line formats match the Python server:
//   text: uvicorn's "%(levelprefix)s %(message)s": "INFO:     message", "WARNING:  message" (no timestamp: the
//         Mac app's server.log captures the server's output as is);
//   json (server.log_format = "json"): server.JsonLogFormatter:
//         {"ts": 1700000000.123, "level": "info", "logger": "astrala", "msg": "..."}  (json.dumps default separators)
// Every message is passed through redact() (astrala/redact.py) and, in text format, text::clean_line() so that
// untrusted text cannot forge log lines. Rotation as the Mac app's LogWriter: name.log -> name.1.log ... name.<keep>.log.
#pragma once

#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace astrala::log {

enum class Level { debug = 10, info = 20, warning = 30, error = 40, critical = 50 };
enum class Format { text, json };

// Python redact.MASK.
inline constexpr std::string_view kMask = "[REDACTED]";
// Mac app defaults: 5 MB per file, 3 old files.
inline constexpr std::uint64_t kDefaultMaxFileBytes = 5 * 1024 * 1024;
inline constexpr int kDefaultKeep = 3;
// Longest message written (longer ones are cut at a code-point boundary and "…" appended).
inline constexpr std::size_t kMaxMessageBytes = 16 * 1024;

struct Options {
    Level min_level = Level::info;
    Format format = Format::text;
    bool to_stderr = true;
    std::filesystem::path file;                         // empty = no file
    std::uint64_t max_file_bytes = kDefaultMaxFileBytes;
    int keep = kDefaultKeep;                            // rotated files kept (0 = truncate by renaming away nothing)
};

// Replaces the configuration (thread-safe). The file, if any, is opened O_APPEND | O_CREAT with mode 0600.
void configure(const Options& options);
// The current configuration.
[[nodiscard]] Options options();
// True if a message at `level` would be written.
[[nodiscard]] bool enabled(Level level) noexcept;

// Writes one record (redacted, cleaned, formatted) if level >= min_level. Never throws; I/O errors are ignored.
void write(Level level, std::string_view logger, std::string_view message) noexcept;

// The formatted line (with '\n') write() would produce at `ts_unix` seconds; for tests and for callers that need it.
[[nodiscard]] std::string format_line(Format format, Level level, std::string_view logger, std::string_view message,
                                      double ts_unix);

// Python redact.redact(): API keys, bearer/basic credentials, URL passwords, PEM private keys, cookie values, Astrala
// web keys (wk_…) and API keys (ak_…), webhook trigger tokens, common provider formats (OpenAI/Anthropic sk-,
// GitHub, GitLab, Hugging Face, AWS key ids, Google, Slack, Stripe, JWTs, Azure keys), secret-named query
// parameters, name=value / "name": "value" pairs with a secret-sounding name, x-…-key headers and --secret flags
// replaced by [REDACTED]. Best effort, as the Python original; idempotent.
[[nodiscard]] std::string redact(std::string_view text);

// std::format front ends; the logger name is "astrala".
template <class... Args>
void debug(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::debug)) write(Level::debug, "astrala", std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void info(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::info)) write(Level::info, "astrala", std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void warning(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::warning)) write(Level::warning, "astrala", std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void error(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::error)) write(Level::error, "astrala", std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void critical(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::critical)) write(Level::critical, "astrala", std::format(fmt, std::forward<Args>(args)...));
}

}   // namespace astrala::log

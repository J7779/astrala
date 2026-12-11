// Private declarations of the chats package (feat_chats). Python sources are named in each .cpp.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_chats {

// ---------------------------------------------------------------- Python text semantics (util.cpp)
// str.isspace() for one code point.
[[nodiscard]] bool py_isspace(char32_t c) noexcept;
// str.strip() / lstrip() / rstrip() with Python's whitespace set (valid UTF-8 input).
[[nodiscard]] std::string_view py_strip(std::string_view s) noexcept;
[[nodiscard]] std::string_view py_rstrip(std::string_view s) noexcept;
// s[:n] in code points (valid UTF-8 input; invalid bytes count as one code point each).
[[nodiscard]] std::string_view cp_prefix(std::string_view s, std::size_t n) noexcept;
// len(s) in code points.
[[nodiscard]] std::size_t cp_len(std::string_view s) noexcept;
// ASCII lower-casing (str.lower() for ASCII; other characters unchanged).
[[nodiscard]] std::string ascii_lower(std::string_view s);
// re.sub(r"\s+", repl, s) with Python's \s.
[[nodiscard]] std::string collapse_space(std::string_view s, std::string_view repl);
// str(value) as Python prints a JSON-decoded value (True, None, 1.5, ['a'], {'k': 1}).
[[nodiscard]] std::string py_str(const Json& value);
// repr(str).
[[nodiscard]] std::string py_repr_str(std::string_view s);
// json.dumps(value, ensure_ascii=False) (default separators ", " ": ").
[[nodiscard]] std::string dumps(const Json& value);
// json.dumps(value) (ensure_ascii=True, default separators).
[[nodiscard]] std::string dumps_ascii(const Json& value);
// json.dumps(value, ensure_ascii=False, indent=n).
[[nodiscard]] std::string dumps_indent(const Json& value, int indent, bool ensure_ascii = false);
// datetime.fromtimestamp(ts).strftime(...) for "%Y-%m-%d %H:%M" (minutes=true) or "%Y-%m-%d".
[[nodiscard]] std::string local_stamp(double ts, bool minutes = true);
// datetime.fromtimestamp(ts).isoformat(timespec="seconds").
[[nodiscard]] std::string local_iso_seconds(double ts);
// time.time().
[[nodiscard]] double now_unix() noexcept;
// Python truthiness of an optional JSON member (missing = false).
[[nodiscard]] inline bool truthy(const Json& obj, std::string_view key) noexcept {
    const Json* v = obj.find(key);
    return v != nullptr && v->truthy();
}
// obj.get(key) or fallback, Python style: the member when truthy, else the fallback.
// The returned reference may be `fallback`: never pass a temporary.
[[nodiscard]] const Json& get_or(const Json& obj, std::string_view key, const Json& fallback) noexcept;
const Json& get_or(const Json&, std::string_view, Json&&) = delete;

// ---------------------------------------------------------------- share as HTML (sharehtml.cpp)
inline constexpr std::size_t kShareMaxImage = 300 * 1024;          // sharehtml.MAX_IMAGE
inline constexpr int kShareMaxQuoteDepth = 8;                      // markdown() recursion
inline constexpr int kShareMaxSubDepth = 4;                        // nested tool-call transcripts
inline constexpr std::size_t kShareMaxTableRows = 5000;
inline constexpr std::size_t kShareMaxResultChars = 20'000;
// sharehtml.markdown(src): escaped, fixed-tag HTML.
[[nodiscard]] Result<std::string> share_markdown(std::string_view src, int depth = 0);
// sharehtml.inline(text).
[[nodiscard]] Result<std::string> share_inline(std::string_view text);
// sharehtml.render_chat. `today` = datetime.now() (seconds); `uploads` empty = no images.
[[nodiscard]] Result<std::string> render_chat(const Json& chat, bool reasoning, bool tools, const std::filesystem::path& uploads,
                                              std::string_view app_name, double today);

// ---------------------------------------------------------------- analytics (analytics.cpp)
struct Scope {                     // server._scope result; nullopt fields are not filtered
    std::optional<std::string> user, channel, end_user;
    std::optional<bool> channels;
};
[[nodiscard]] bool known_metrics_table(std::string_view table) noexcept;
[[nodiscard]] Result<Json> analytics_summary(db::Database& db, std::optional<double> start, std::optional<double> end,
                                             const std::optional<std::string>& agent, const std::optional<std::string>& model,
                                             const std::optional<Scope>& scope, double now);
[[nodiscard]] Result<std::string> metrics_csv(db::Database& db, std::string_view table, const std::optional<std::string>& agent,
                                              std::optional<double> start, std::optional<double> end,
                                              const std::optional<std::string>& model, const std::optional<Scope>& scope);
[[nodiscard]] Result<Json> metrics_json(db::Database& db, const std::optional<std::string>& agent, std::optional<double> start,
                                        std::optional<double> end, const std::optional<std::string>& model,
                                        const std::optional<Scope>& scope, double now);
// analytics.csv_safe for a text cell.
[[nodiscard]] std::string csv_safe(std::string_view cell);
// analytics.session_markdown(chat, level).
[[nodiscard]] std::string session_markdown(const Json& chat, int level, double now);
// analytics.sessions_export: (content, media type).
[[nodiscard]] Result<std::pair<std::string, std::string>> sessions_export(db::Database& db, bool markdown,
                                                                          const std::optional<std::string>& agent,
                                                                          const std::optional<Scope>& scope, double now);

// ---------------------------------------------------------------- attachments (extract_client.cpp)
inline constexpr std::size_t kExtractLimitMb = 25;                         // chatx.EXTRACT_LIMIT_MB
inline constexpr std::chrono::milliseconds kExtractTimeout{60'000};        // child wall-clock limit
inline constexpr std::uint64_t kExtractCpuSeconds = 60;                    // child RLIMIT_CPU (when a trampoline exists)
inline constexpr std::size_t kExtractMaxOutput = 48 * 1024 * 1024;         // bytes read from the child (pictures: base64)
// extract.py's name rule: PurePosixPath(name.replace("\\", "/")).name[:200] or "file".
[[nodiscard]] std::string attachment_name(std::string_view raw);
// extract.extract(name, data) through the sandboxed child program; HttpError 415 / 422 with Python's texts.
// vision: the chat's model sees pictures, so pictures in the file (and pictures the page cannot draw) come back as
// JPEG data URLs in "pictures"; otherwise the text recognised in them is added to "text".
[[nodiscard]] std::expected<Json, app::HttpError> extract_attachment(std::string_view name, std::string_view data,
                                                                    const std::filesystem::path& work_dir, bool vision = false);
// Where the extractor program is (ASTRALA_CHATS_EXTRACT, else next to / near the running executable).
[[nodiscard]] Result<std::filesystem::path> extractor_path();
// Attachment triage before the extractor runs. looks_like_image: by extension or by the first bytes (PNG, JPEG, GIF,
// WebP, TIFF, HEIC, BMP). unreadable_kind: a clear reason for a kind of file no extractor reads (old Office, iWork,
// OpenDocument, video, archives, programs, design and camera files, databases), or nothing.
[[nodiscard]] bool looks_like_image(std::string_view lower_ext, std::string_view data);
[[nodiscard]] std::optional<std::string> unreadable_kind(std::string_view lower_ext, std::string_view data);

}   // namespace astrala::feat_chats

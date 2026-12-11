// Shared pieces of image and video generation: Python value helpers, Python `re` search with the one negative
// look-ahead the family tables use, per-account media storage (astrala/media.py save_file / find_file / _safe_user /
// user_bytes / check_storage / input_image_too_big / sniff_image), job limits and engine failure texts
// (media.job_limit / timeout_message / engine_failure) and the generation child records (track_child / reap_strays).
// Python reference: astrala/media.py, astrala/imagegen.py (png_size, tiny_png), astrala/videogen.py.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/db/database.hpp"
#include "astrala/base/result.hpp"
#include "astrala/textlib/regex.hpp"

namespace astrala::feat_imagegen {

namespace stdfs = std::filesystem;

// ------------------------------------------------------------------------------------------------ constants
inline constexpr std::int64_t kStorageMbDefault = 10240;          // media.STORAGE_MB_DEFAULT
inline constexpr std::uint32_t kMaxInputSide = 4096;               // media.MAX_INPUT_SIDE (G8)
inline constexpr double kJobLimitImage = 1800, kJobLimitVideo = 7200, kJobLimit3d = 3600, kJobLimitAudio = 3600;
inline constexpr std::size_t kEngineLineMax = 400;                 // engine_failure: line[:400]
inline constexpr std::size_t kMaxMediaRead = 512u * 1024 * 1024;  // largest stored media file read back

// ------------------------------------------------------------------------------------------------ utilities
// Python time.time().
[[nodiscard]] double now() noexcept;
// Python round(x, digits) (half to even on the decimal representation).
[[nodiscard]] double pround(double x, int digits) noexcept;
// Python f"{x:g}".
[[nodiscard]] std::string fmt_g(double v);
// Python str(x) of a JSON scalar (as str(body.get(k) or "") uses it); "" for null.
[[nodiscard]] std::string py_str(const Json& v);
// Python int(v) / float(v): numbers, bools and numeric strings; nullopt where Python raises.
[[nodiscard]] std::optional<std::int64_t> py_int(const Json& v);
[[nodiscard]] std::optional<double> py_float(const Json& v);
// Python `v in (None, "")`.
[[nodiscard]] bool none_or_empty(const Json& v) noexcept;
[[nodiscard]] std::string lower(std::string_view s);
// Python str.strip() for the whitespace a prompt can carry (ASCII + common Unicode spaces).
[[nodiscard]] std::string strip(std::string_view s);
// Python len(str) for UTF-8 text (invalid bytes count one each).
[[nodiscard]] std::size_t char_len(std::string_view s) noexcept;
// ^[A-Za-z0-9_-]{lo,hi}$
[[nodiscard]] bool id_chars(std::string_view s, std::size_t lo, std::size_t hi) noexcept;
// secrets.token_urlsafe(n)
[[nodiscard]] std::string token(std::size_t nbytes);
// secrets.randbelow(2**31 - 1)
[[nodiscard]] std::int64_t random_seed();
// Path(p).stem and Path(p).name of a POSIX path string.
[[nodiscard]] std::string path_stem(std::string_view p);
[[nodiscard]] std::string path_name(std::string_view p);
[[nodiscard]] std::string path_parent(std::string_view p);

// Python re.search(pattern, text[, re.I]) for the application's own patterns. textlib refuses look-ahead, so one
// `(?!...)` per top-level alternative is emulated exactly: PRE fullmatches text[s:e], NEG does not match at e, POST
// matches at e. A pattern textlib refuses makes search() false (never for the built-in tables: tested).
class PyRe {
public:
    [[nodiscard]] static PyRe make(std::string_view pattern, bool ignore_case = false);
    [[nodiscard]] bool search(std::string_view text) const;
    [[nodiscard]] bool valid() const noexcept { return ok_; }
    [[nodiscard]] const std::string& pattern() const noexcept { return pattern_; }

private:
    struct Alt {
        std::optional<textlib::Regex> plain;          // no look-ahead
        std::optional<textlib::Regex> whole;          // PRE + POST (necessary condition)
        std::optional<textlib::Regex> pre, neg, post;
    };
    std::string pattern_;
    std::vector<Alt> alts_;
    bool ok_ = false;
};
// Cached PyRe for a pattern (compiled once per process).
[[nodiscard]] const PyRe& re_of(std::string_view pattern, bool ignore_case = false);
[[nodiscard]] bool re_search(std::string_view pattern, std::string_view text, bool ignore_case = false);

// ------------------------------------------------------------------------------------------------ media files
// media._safe_user: the id if it is [A-Za-z0-9_.-]{1,80} and not "."/"..", else "u-" + sha256 hex[:24].
[[nodiscard]] std::string safe_user(std::string_view user);
// media.MEDIA_TYPES (png jpg webp wav mp3 webm), in Python's order.
[[nodiscard]] std::span<const std::pair<std::string_view, std::string_view>> media_types() noexcept;
[[nodiscard]] std::optional<std::string_view> media_type(std::string_view ext) noexcept;
// media.ID_RE ^[A-Za-z0-9_-]{16,64}$
[[nodiscard]] bool valid_file_id(std::string_view fid) noexcept;
// media.save_file: <data>/media/<safe user>/<token_urlsafe(18)>.<ext> (0600; folders 0700). Refuses other
// extensions with Python's text ("Refusing to store a .x file.").
[[nodiscard]] Result<std::string> save_file(const stdfs::path& data, std::string_view user, std::string_view bytes,
                                            std::string_view ext);
// media.find_file: the caller's own regular file (never a symlink) with that id, and its content type.
[[nodiscard]] std::optional<std::pair<stdfs::path, std::string>> find_file(const stdfs::path& data, std::string_view user,
                                                                         std::string_view fid);
// Removes the caller's own file with that id (no-op when absent).
void remove_file(const stdfs::path& data, std::string_view user, std::string_view fid) noexcept;
// Reads a regular file that is not a symlink, at most `max` bytes ("limit" beyond).
[[nodiscard]] Result<std::string> read_regular(const stdfs::path& path, std::size_t max = kMaxMediaRead);
// media.user_bytes: the account's media folder plus its voice recordings.
[[nodiscard]] std::uint64_t user_bytes(const stdfs::path& data, std::string_view user);
// media.check_storage (X8): server mode only; 507 when the account stores >= media_storage_mb.
[[nodiscard]] Status check_storage(app::Services& svc, std::string_view user);
// media.sniff_image: "png" | "jpg" | "webp"; Python's MediaError(502) text otherwise.
[[nodiscard]] Result<std::string> sniff_image(std::string_view data);
// media.input_image_too_big (G8): header only; nullopt when the picture is small enough.
[[nodiscard]] std::optional<std::string> input_image_too_big(std::string_view data, std::uint32_t max_side = kMaxInputSide);
// imagegen.png_size: (w, h) from the IHDR of a PNG.
[[nodiscard]] std::optional<std::pair<std::int64_t, std::int64_t>> png_size(std::string_view data) noexcept;

// ------------------------------------------------------------------------------------------------ jobs
// Settings with this package's defaults merged (imagegen.SETTINGS, videogen.SETTINGS, media.SETTINGS parts).
[[nodiscard]] Json settings_of(app::Services& svc);
// int(settings.get(k) or 0) (0 where Python raises).
[[nodiscard]] std::int64_t setting_int(const Json& settings, std::string_view key);
// media.job_limit(settings, kind)
[[nodiscard]] double job_limit(const Json& settings, std::string_view kind);
// media.timeout_message
[[nodiscard]] std::string timeout_message(double limit);
// media.engine_failure: the account's text. The engine's own line (<= 400 chars) is returned in `detail` and logged.
[[nodiscard]] std::string engine_failure(std::string_view what, std::optional<int> rc, std::string_view line,
                                         std::optional<std::string>& detail, app::Log* log = nullptr);
// media.track_child / untrack_child: <data>/runtime/gen/<pid>.json {"pid","server","exe","started"}.
void track_child(const stdfs::path& data, pid_t pid, std::string_view exe) noexcept;
void untrack_child(const stdfs::path& data, pid_t pid) noexcept;
// media.reap_strays: stops recorded children whose server is gone, that still lead their own group and whose command
// still names the recorded executable. Returns how many were stopped.
std::int64_t reap_strays(const stdfs::path& data, app::Log* log = nullptr);

// ------------------------------------------------------------------------------------------------ db rows
[[nodiscard]] Result<std::optional<Json>> one_json(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params);
[[nodiscard]] Result<std::vector<Json>> query_json(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params);
// A JSON scalar as a database value (int / real / text / NULL).
[[nodiscard]] db::Value to_value(const Json& v);

}   // namespace astrala::feat_imagegen

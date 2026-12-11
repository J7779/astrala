// Shared pieces of the three generators: per-account media storage (astrala/media.py save_file / find_file /
// _safe_user / ID_RE / user_bytes / check_storage), job time limits and engine failure texts (media.job_limit,
// timeout_message, engine_failure), child records (track_child), the sandboxed media probe child (astrala-media-probe:
// audio is probed and its duration capped before any decoding), the child runner of the engines (engines.cpp), the GPU gate, usage recording and the per-request rate limit / quota (server._prepare_run).
#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/db/value.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"

namespace astrala::feat_audio3d {

namespace stdfs = std::filesystem;
using clock::format_date_local;
using clock::now_micros;
using clock::now_unix;
using ids::random_below;
using ids::token_hex;
using ids::token_urlsafe;

// ------------------------------------------------------------------------------------------------ constants
inline constexpr double kStorageMbDefault = 10240;                  // media.STORAGE_MB_DEFAULT
inline constexpr double kJobLimitImage = 1800, kJobLimitVideo = 7200, kJobLimit3d = 3600, kJobLimitAudio = 3600;
inline constexpr std::size_t kEngineLineMax = 400;                  // engine_failure: line[:400]
inline constexpr std::size_t kChildLineMax = std::size_t{1} << 20;  // audiogen _run_worker limit=2**20
inline constexpr std::size_t kStderrTailLines = 30;                 // audiogen: del tail[:-30]
inline constexpr std::size_t kThreeDTailLines = 40;                 // threed: del tail[:-40]
inline constexpr std::chrono::milliseconds kStopGrace{5000};        // imagegen._stop: SIGTERM, 5 s, SIGKILL
inline constexpr std::chrono::seconds kProbeTimeout{60};            // wall clock for one probe child
inline constexpr std::size_t kProbeMaxInput = 64u * 1024 * 1024;    // the probe's own stdin limit

// --------------------------------------------------------------------------------------------- utilities
// Python time.time().
[[nodiscard]] double now() noexcept;
// Python round(x, digits) (half to even on the decimal value).
[[nodiscard]] double pround(double x, int digits) noexcept;
// [A-Za-z0-9_-]{lo,hi}
[[nodiscard]] bool id_chars(std::string_view s, std::size_t lo, std::size_t hi) noexcept;
// media.ID_RE: ^[A-Za-z0-9_-]{16,64}$
[[nodiscard]] bool media_id_ok(std::string_view s) noexcept;
// The first `n` code points of UTF-8 text (Python s[:n]); invalid bytes count as one each.
[[nodiscard]] std::string cut_chars(std::string_view s, std::size_t n);
// Python len(str) for UTF-8 text.
[[nodiscard]] std::size_t char_len(std::string_view s) noexcept;
// Python str.strip() (Unicode whitespace of the ASCII range and NBSP-free; enough for user text here).
[[nodiscard]] std::string strip(std::string_view s);
// re.sub(r"\s+", " ", s).strip()
[[nodiscard]] std::string squash_spaces(std::string_view s);
// Python str(value) for a JSON scalar as the routes do with str(body.get(k) or "").
[[nodiscard]] std::string py_str(const Json& value);
// Python float(v) / int(v) of a JSON value (numbers and numeric strings); nullopt where Python raises.
[[nodiscard]] std::optional<double> py_float(const Json& value);
[[nodiscard]] std::optional<std::int64_t> py_int(const Json& value);
// Python "{:g}" formatting of a float and str(float) for messages.
[[nodiscard]] std::string fmt_g(double v);
[[nodiscard]] std::string py_float_str(double v);
// Environment variable or nullopt.
[[nodiscard]] std::optional<std::string> env(const char* name);

// --------------------------------------------------------------------------------------------- storage
// Where an account's files live, below the data folder.
struct Storage {
    stdfs::path data;
    [[nodiscard]] stdfs::path media_root() const { return data / "media"; }
    [[nodiscard]] stdfs::path user_dir(std::string_view user) const;
    [[nodiscard]] stdfs::path voices_dir(std::string_view user) const;   // data/audiogen/voices/<safe user>
    [[nodiscard]] stdfs::path threed_dir(std::string_view user) const;   // data/media/<safe user>/threed
};
// media._safe_user: the name if it is [A-Za-z0-9_.-]{1,80} and not "."/"..", else "u-" + sha256 hex[:24].
[[nodiscard]] std::string safe_user(std::string_view user);
// media.MEDIA_TYPES content type for an extension, or nullopt (only png jpg webp wav mp3 webm are stored).
[[nodiscard]] std::optional<std::string_view> media_type(std::string_view ext) noexcept;
// media.save_file: a new token_urlsafe(18) id; "invalid" for an extension outside MEDIA_TYPES.
[[nodiscard]] Result<std::string> save_file(const Storage& st, std::string_view user, std::span<const std::uint8_t> data,
                                            std::string_view ext);
[[nodiscard]] Result<std::string> save_file(const Storage& st, std::string_view user, std::string_view data,
                                            std::string_view ext);
// media.find_file: the caller's own regular file (no symlink) with that id and its content type.
[[nodiscard]] std::optional<std::pair<stdfs::path, std::string>> find_file(const Storage& st, std::string_view user,
                                                                          std::string_view fid);
// Writes a file (0600) creating parent folders (0700); refuses to follow a symlink at the target.
[[nodiscard]] Status write_bytes(const stdfs::path& path, std::string_view data);
// Reads a regular file that is not a symlink, at most `max` bytes.
[[nodiscard]] Result<std::string> read_regular(const stdfs::path& path, std::size_t max);
// True for an existing regular file that is not a symlink.
[[nodiscard]] bool regular_file(const stdfs::path& path) noexcept;
// media.user_bytes: bytes in the account's media folder and voice folder.
[[nodiscard]] std::uint64_t user_bytes(const Storage& st, std::string_view user);
// media.check_storage (X8): server mode only; 507 with Python's text when the account stores >= media_storage_mb.
[[nodiscard]] Status check_storage(app::Services& svc, const Storage& st, std::string_view user);

// ------------------------------------------------------------------------------------- jobs and engines
// media.job_limit(settings, kind): generation_max_seconds_<kind> when > 0, else the default.
[[nodiscard]] double job_limit(const Json& settings, std::string_view kind);
// media.timeout_message
[[nodiscard]] std::string timeout_message(double limit_seconds);
// media.engine_failure: the account's text; the engine's own line (<= 400 chars) goes to the log and *detail.
[[nodiscard]] std::string engine_failure(app::Services* svc, std::string_view what, std::optional<int> rc,
                                         std::string_view line, std::optional<std::string>* detail);
// media.track_child / untrack_child: <data>/runtime/gen/<pid>.json {"pid","server","exe","started"}.
void track_child(const stdfs::path& data, pid_t pid, std::string_view exe) noexcept;
void untrack_child(const stdfs::path& data, pid_t pid) noexcept;
// One legacy worker child: argv (absolute program first), its job on stdin, lines from stdout (and stderr when
// merged), a deadline and a stop token. On stop / deadline: SIGTERM to the group, 5 s, SIGKILL.
struct ChildJob {
    std::vector<std::string> argv;
    std::vector<std::pair<std::string, std::string>> env;   // exactly this environment
    stdfs::path cwd;
    std::string stdin_data;                                  // empty: stdin is /dev/null
    bool merge_stderr = false;                               // threed: stderr=STDOUT
    std::chrono::milliseconds limit{3'600'000};
    std::function<void(std::string_view line)> on_line;      // every stdout line (\r and \n split), <= 1 MiB
    std::function<void(pid_t pid)> on_started;
    // Seatbelt profile text (empty = none) and where to write it; the profile file is removed when the child ends.
    std::string sandbox_profile;
    stdfs::path sandbox_profile_path;
    // Elsewhere (bubblewrap) the same sandbox as a policy: the whole file system read-only, these folders writable,
    // no network (what the Seatbelt text of engines.cpp sandbox_profile() says on macOS).
    std::vector<stdfs::path> sandbox_write;
};
struct ChildOutcome {
    int rc = -1;                       // returncode (negative signal)
    bool timed_out = false;
    bool cancelled = false;
    bool out_of_memory = false;        // stopped: the Mac stayed under the 1 GiB reserve (proc/memguard.hpp)
    std::vector<std::string> stderr_tail;   // last 30 non-empty-or-empty lines (audiogen keeps stripped lines)
    pid_t pid = -1;
};
[[nodiscard]] Result<ChildOutcome> run_child(const ChildJob& job, std::stop_token stop);
// The environment a model child gets: PATH HOME TMPDIR LANG LC_ALL (+ extra names) from this process, plus `add`.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> child_env(
    std::initializer_list<std::string_view> extra_names, std::vector<std::pair<std::string, std::string>> add);

// --------------------------------------------------------------------------------------------- media probe
// AudioProbe, probe_audio_child, decode_wav_child: the public header.
// The probe executable, or "unavailable".
[[nodiscard]] Result<stdfs::path> probe_executable();

// --------------------------------------------------------------------------------------------- GPU gate
// gpu_jobs.heavy: one heavy generation at a time across every generator, first come first served, cancellable
// while waiting (error "cancelled"). Shares feat_providers' gate when built with ASTRALA_AUDIO3D_SHARED_GPU.
class GpuHold {
public:
    GpuHold() = default;
    GpuHold(GpuHold&&) noexcept = default;
    GpuHold& operator=(GpuHold&&) noexcept = default;
    GpuHold(const GpuHold&) = delete;
    GpuHold& operator=(const GpuHold&) = delete;
    ~GpuHold() = default;
    struct Impl;
    explicit GpuHold(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

private:
    std::shared_ptr<Impl> impl_;
};
[[nodiscard]] Result<GpuHold> gpu_heavy(std::string_view kind, std::string_view label, std::stop_token stop);
// gpu_jobs.status() without the label: {"busy","kind","seconds","waiting"}.
[[nodiscard]] Json gpu_status_public();

// ------------------------------------------------------------------------------------- accounts and usage
// server._prepare_run({}) in server mode (the account's rate limit and daily token quota); nothing in local mode.
[[nodiscard]] std::expected<void, app::HttpError> prepare_run(app::Context& ctx);
// server._v1_record through UsageRecorder when provided, else the replies row.
void record_usage(app::Services& svc, const app::Principal& principal, std::string_view model_id, const Json& stats);
// Unloads chat models whose memory Astrala manages and the speech engines (audiogen.free_memory).
void free_memory(app::Services& svc) noexcept;
// Settings with this package's defaults (audiogen.SETTINGS, threed.SETTINGS).
[[nodiscard]] Json settings_of(app::Services& svc);
// A non-negative number setting (Python float(settings.get(k) or 0) with the given default when absent).
[[nodiscard]] double setting_number(const Json& settings, std::string_view key, double fallback);

// Database rows as JSON objects (dict(row)); errors are returned.
[[nodiscard]] Result<std::optional<Json>> one_json(app::Services& svc, std::string_view sql,
                                                   std::initializer_list<db::Value> params);
[[nodiscard]] Result<std::vector<Json>> query_json(app::Services& svc, std::string_view sql,
                                                   std::initializer_list<db::Value> params);
// bool(re.search(pattern, text)) with Python re semantics (textlib); false when the pattern is refused.
[[nodiscard]] bool re_search(std::string_view pattern, std::string_view text, bool ignore_case = false);

// The HTTP error for an Error carrying a status (MediaError -> HTTPException(e.status, str(e))).
[[nodiscard]] app::HttpError http_of(const Error& e);
// A file reply with the headers of the audio / 3D routes.
[[nodiscard]] app::Reply file_reply(const stdfs::path& path, std::string content_type,
                                    std::vector<std::pair<std::string, std::string>> headers);

// The Engines policy (astrala/engines.py policy(cfg)): may executables be installed. Optional: without it the 3D
// engine setup answers 403 with the reason below.
class EnginePolicy {
public:
    EnginePolicy() = default;
    EnginePolicy(const EnginePolicy&) = delete;
    EnginePolicy& operator=(const EnginePolicy&) = delete;
    virtual ~EnginePolicy() = default;
    [[nodiscard]] virtual Json policy() const = 0;   // {"can_change": bool, "reason": str}
};

}   // namespace astrala::feat_audio3d

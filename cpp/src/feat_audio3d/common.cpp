// Python reference: astrala/media.py (MEDIA_TYPES, ID_RE, _safe_user, save_file, find_file, user_bytes, check_storage,
// job_limit, JOB_LIMITS, timeout_message, ENGINE_REASONS, engine_failure, track_child, supervise), astrala/gpu_jobs.py,
// astrala/imagegen.py (_stop: SIGTERM, 5 s, SIGKILL to the group), astrala/audiogen.py (_run_worker: JSON lines,
// stderr tail), server.py (_prepare_run, _v1_record), astrala/features/media.py (_record).
#include "common.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#else
#include "astrala/crypto/hash.hpp"
#endif
#if ASTRALA_WINDOWS
#include <process.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif
#include <csignal>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <format>
#include <mutex>
#include <system_error>
#include <thread>

#include "astrala/app/provider.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/textlib/regex.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/memguard.hpp"
#include "astrala/proc/locks.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"
#ifdef ASTRALA_AUDIO3D_SHARED_GPU
#include "astrala/feat_providers/gpu_jobs.hpp"
#endif

namespace astrala::feat_audio3d {

// --------------------------------------------------------------------------------------------- utilities
double now() noexcept { return now_unix(); }

double pround(double x, int digits) noexcept {
    if (!std::isfinite(x)) return x;
    // Python rounds the exact binary value half to even; through the shortest repr this matches for the magnitudes
    // used here (seconds, dB, GB).
    const double scale = std::pow(10.0, digits);
    const double y = x * scale;
    double r = std::nearbyint(y);   // ties to even (default rounding mode)
    if (std::fabs(y - std::trunc(y)) != 0.5) r = std::round(y);
    return r / scale;
}

bool id_chars(std::string_view s, std::size_t lo, std::size_t hi) noexcept {
    if (s.size() < lo || s.size() > hi) return false;
    return std::ranges::all_of(s, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

bool media_id_ok(std::string_view s) noexcept { return id_chars(s, 16, 64); }

namespace {
std::size_t utf8_step(std::string_view s, std::size_t i) noexcept {
    const auto c = static_cast<unsigned char>(s[i]);
    std::size_t n = 1;
    if (c >= 0xF0 && c <= 0xF4) n = 4;
    else if (c >= 0xE0) n = 3;
    else if (c >= 0xC2 && c < 0xE0) n = 2;
    if (i + n > s.size()) return 1;
    for (std::size_t k = 1; k < n; ++k)
        if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return 1;
    return n;
}
bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
}   // namespace

std::string cut_chars(std::string_view s, std::size_t n) {
    std::size_t i = 0, count = 0;
    while (i < s.size() && count < n) {
        i += utf8_step(s, i);
        ++count;
    }
    return std::string(s.substr(0, i));
}

std::size_t char_len(std::string_view s) noexcept {
    std::size_t i = 0, count = 0;
    while (i < s.size()) {
        i += utf8_step(s, i);
        ++count;
    }
    return count;
}

std::string strip(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && is_space(s[a])) ++a;
    while (b > a && is_space(s[b - 1])) --b;
    return std::string(s.substr(a, b - a));
}

std::string squash_spaces(std::string_view s) {
    std::string out;
    bool space = false;
    for (char c : s) {
        if (is_space(c)) {
            space = true;
            continue;
        }
        if (space && !out.empty()) out.push_back(' ');
        space = false;
        out.push_back(c);
    }
    return out;
}

std::string fmt_g(double v) {
    // Python "{:g}": 6 significant digits, no trailing zeros.
    std::string s = std::format("{:.6g}", v);
    return s;
}

std::string py_float_str(double v) { return python_float_repr(v, false); }

std::string py_str(const Json& value) {
    switch (value.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return value.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(value.int_or(0));
        case Json::Kind::real: return py_float_str(value.double_or(0));
        case Json::Kind::string: return value.str();
        default: return python_json_dumps(value, {.ensure_ascii = false});
    }
}

std::optional<double> py_float(const Json& value) {
    if (value.is_bool()) return value.bool_or(false) ? 1.0 : 0.0;
    if (value.is_number()) return value.double_or(0);
    if (!value.is_string()) return std::nullopt;
    const std::string t = strip(value.str());
    if (t.empty()) return std::nullopt;
    std::string low;
    for (char c : t) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (low == "nan" || low == "+nan" || low == "-nan") return std::nan("");
    if (low == "inf" || low == "+inf" || low == "infinity" || low == "+infinity") return HUGE_VAL;
    if (low == "-inf" || low == "-infinity") return -HUGE_VAL;
    double d = 0;
    std::string_view v(t);
    if (!v.empty() && v.front() == '+') v.remove_prefix(1);
    const auto r = std::from_chars(v.data(), v.data() + v.size(), d);
    if (r.ec != std::errc{} || r.ptr != v.data() + v.size()) return std::nullopt;
    return d;
}

std::optional<std::int64_t> py_int(const Json& value) {
    if (value.is_bool()) return value.bool_or(false) ? 1 : 0;
    if (value.is_int()) return value.int_or(0);
    if (value.kind() == Json::Kind::real) {
        const double d = value.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (!value.is_string()) return std::nullopt;
    std::string t = strip(value.str());
    std::erase(t, '_');
    std::string_view v(t);
    if (!v.empty() && v.front() == '+') v.remove_prefix(1);
    std::int64_t out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (v.empty() || r.ec != std::errc{} || r.ptr != v.data() + v.size()) return std::nullopt;
    return out;
}

std::optional<std::string> env(const char* name) {
    const char* v = std::getenv(name);   // NOLINT(concurrency-mt-unsafe): read-only after start
    if (v == nullptr) return std::nullopt;
    return std::string(v);
}

// --------------------------------------------------------------------------------------------- storage
std::string safe_user(std::string_view user) {
    std::string u = user.empty() ? std::string("owner") : std::string(user);
    const bool ok = !u.empty() && u.size() <= 80 && u != "." && u != ".." &&
                    std::ranges::all_of(u, [](char c) {
                        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                               c == '.' || c == '-';
                    });
    if (ok) return u;
#if ASTRALA_MACOS
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> md{};
    CC_SHA256(u.data(), static_cast<CC_LONG>(u.size()), md.data());
#else
    std::array<unsigned char, 32> md{};
    const auto digest = crypto::sha256(u);
    for (std::size_t i = 0; i < md.size(); ++i) md[i] = std::to_integer<unsigned char>(digest[i]);
#endif
    std::string hex;
    for (unsigned char b : md) hex += std::format("{:02x}", b);
    return "u-" + hex.substr(0, 24);
}

stdfs::path Storage::user_dir(std::string_view user) const { return media_root() / safe_user(user); }
stdfs::path Storage::voices_dir(std::string_view user) const { return data / "audiogen" / "voices" / safe_user(user); }
stdfs::path Storage::threed_dir(std::string_view user) const { return user_dir(user) / "threed"; }

namespace {
constexpr std::pair<std::string_view, std::string_view> kMediaTypes[] = {
    {"png", "image/png"}, {"jpg", "image/jpeg"}, {"webp", "image/webp"},
    {"wav", "audio/wav"}, {"mp3", "audio/mpeg"}, {"webm", "video/webm"},
};
}   // namespace

std::optional<std::string_view> media_type(std::string_view ext) noexcept {
    for (const auto& [e, t] : kMediaTypes)
        if (e == ext) return t;
    return std::nullopt;
}

bool regular_file(const stdfs::path& path) noexcept {
    std::error_code ec;
    const auto st = stdfs::symlink_status(path, ec);
    return !ec && stdfs::is_regular_file(st);
}

Status write_bytes(const stdfs::path& path, std::string_view data) {
    if (auto st = fs::create_directories(path.parent_path(), 0700); !st) return st;
    std::error_code ec;
    if (stdfs::is_symlink(stdfs::symlink_status(path, ec))) return fail("forbidden", "Refusing to write through a link.", 403);
    return fs::write_file_atomic(path, data, 0600);
}

Result<std::string> read_regular(const stdfs::path& path, std::size_t max) {
    if (!regular_file(path)) return fail("not_found", "No such file", 404);
    return fs::read_file(path, max);
}

Result<std::string> save_file(const Storage& st, std::string_view user, std::string_view data, std::string_view ext) {
    if (!media_type(ext)) return fail("invalid", std::format("Refusing to store a .{} file.", ext), 400);
    const std::string fid = token_urlsafe(18);
    if (auto s = write_bytes(st.user_dir(user) / std::format("{}.{}", fid, ext), data); !s) return std::unexpected(s.error());
    return fid;
}

Result<std::string> save_file(const Storage& st, std::string_view user, std::span<const std::uint8_t> data,
                              std::string_view ext) {
    return save_file(st, user, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()), ext);   // byte view
}

std::optional<std::pair<stdfs::path, std::string>> find_file(const Storage& st, std::string_view user,
                                                            std::string_view fid) {
    if (!media_id_ok(fid)) return std::nullopt;
    const stdfs::path d = st.user_dir(user);
    for (const auto& [ext, ctype] : kMediaTypes) {
        stdfs::path f = d / std::format("{}.{}", fid, ext);
        if (regular_file(f)) return std::pair{std::move(f), std::string(ctype)};
    }
    return std::nullopt;
}

std::uint64_t user_bytes(const Storage& st, std::string_view user) {
    std::uint64_t total = 0;
    for (const stdfs::path& root : {st.user_dir(user), st.voices_dir(user)}) {
        std::error_code ec;
        if (!stdfs::is_directory(root, ec)) continue;
        for (stdfs::recursive_directory_iterator it(root, stdfs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2)) {
                const auto n = it->file_size(e2);
                if (!e2) total += n;
            }
        }
    }
    return total;
}

double setting_number(const Json& settings, std::string_view key, double fallback) {
    const Json* v = settings.find(key);
    if (v == nullptr) return fallback;
    if (!v->truthy()) return 0;
    return py_float(*v).value_or(fallback);
}

Json settings_of(app::Services& svc) {
    Json s = svc.settings().settings();
    if (!s.is_object()) s = Json::object();
    const std::pair<std::string_view, Json> defaults[] = {
        {"audiogen_daily_seconds", Json(0)}, {"audiogen_tokens_per_second", Json(25)},
    };
    for (const auto& [k, v] : defaults)
        if (!s.contains(k)) s.set(k, v);
    return s;
}

Status check_storage(app::Services& svc, const Storage& st, std::string_view user) {
    if (!svc.config().is_server()) return {};
    const Json s = settings_of(svc);
    double cap = kStorageMbDefault;
    if (const Json* v = s.find("media_storage_mb"); v != nullptr) cap = py_float(*v).value_or(kStorageMbDefault);
    if (cap > 0 && static_cast<double>(user_bytes(st, user)) >= cap * 1048576.0)
        return fail("storage", std::format("Your stored images, videos, 3D models and audio use more than {} GB. "
                                           "Delete some on the Create page first.", fmt_g(cap / 1024)), 507);
    return {};
}

// ------------------------------------------------------------------------------------- jobs and engines
double job_limit(const Json& settings, std::string_view kind) {
    const double v = setting_number(settings, std::format("generation_max_seconds_{}", kind), 0);
    if (v > 0 && std::isfinite(v)) return v;
    if (kind == "image") return kJobLimitImage;
    if (kind == "video") return kJobLimitVideo;
    if (kind == "3d") return kJobLimit3d;
    return kJobLimitAudio;
}

std::string timeout_message(double limit) {
    return std::format("The job took longer than the limit of {:.0f} min and was stopped.", limit / 60.0);
}

namespace {
std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}
bool word_at(std::string_view s, std::size_t pos, std::size_t len) {
    auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    const bool left = pos == 0 || !word(s[pos - 1]);
    const bool right = pos + len >= s.size() || !word(s[pos + len]);
    return left && right;
}
bool has_word(std::string_view s, std::string_view w) {
    for (std::size_t p = s.find(w); p != std::string_view::npos; p = s.find(w, p + 1))
        if (word_at(s, p, w.size())) return true;
    return false;
}
}   // namespace

std::string engine_failure(app::Services* svc, std::string_view what, std::optional<int> rc, std::string_view line,
                           std::optional<std::string>* detail) {
    const std::string l = cut_chars(strip(line), kEngineLineMax);
    if (!l.empty() && svc != nullptr)
        svc->log().write(app::LogLevel::warning, "astrala.media",
                         std::format("{} failed (code {}): {}", what, rc ? std::to_string(*rc) : "None", l));
    if (detail != nullptr) *detail = l.empty() ? std::nullopt : std::optional<std::string>(l);
    const std::string low = lower(l);
    std::string reason;
    if (low.contains("out of memory") || has_word(low, "oom") || low.contains("memoryerror") ||
        low.contains("insufficient memory"))
        reason = "The machine ran out of memory.";
    else if (low.contains("no such file") || low.contains("not found") || low.contains("cannot open") ||
             low.contains("can not open") || low.contains("can not found") || low.contains("failed to open") ||
             low.contains("failed to load"))
        reason = "A model file could not be opened.";
    const std::string code = rc && *rc != 0 ? std::format(" with code {}", *rc) : "";
    return strip(std::format("The {} stopped{}. {}", what, code, reason));
}

namespace {
long long this_pid() noexcept {
#if ASTRALA_WINDOWS
    return ::_getpid();
#else
    return ::getpid();
#endif
}
}   // namespace

void track_child(const stdfs::path& data, pid_t pid, std::string_view exe) noexcept {
    const stdfs::path d = data / "runtime" / "gen";
    const std::string name = cut_chars(stdfs::path(std::string(exe)).filename().string(), 80);
    const Json rec = Json::object({{"pid", Json(static_cast<long long>(pid))},
                                   {"server", Json(static_cast<long long>(this_pid()))},
                                   {"exe", Json(name)}, {"started", Json(now())}});
    (void)write_bytes(d / std::format("{}.json", pid), python_json_dumps(rec));
}

void untrack_child(const stdfs::path& data, pid_t pid) noexcept {
    if (pid <= 0) return;
    std::error_code ec;
    stdfs::remove(data / "runtime" / "gen" / std::format("{}.json", pid), ec);
}

std::vector<std::pair<std::string, std::string>> child_env(std::initializer_list<std::string_view> extra_names,
                                                           std::vector<std::pair<std::string, std::string>> add) {
    std::vector<std::pair<std::string, std::string>> out;
    auto take = [&](std::string_view n) {
        if (auto v = env(std::string(n).c_str())) out.emplace_back(std::string(n), *v);
    };
    for (std::string_view n : {"PATH", "HOME", "TMPDIR", "LANG", "LC_ALL"}) take(n);
    for (std::string_view n : extra_names) take(n);
    for (auto& kv : add) {
        std::erase_if(out, [&](const auto& e) { return e.first == kv.first; });
        out.push_back(std::move(kv));
    }
    return out;
}

namespace {
// Splits complete lines (\r or \n) off `buf`, whose last `added` bytes are new (the rest holds no line end: looking at it
// again for every read would take quadratic time on a long line); lines over the cap are dropped (audiogen: limit=2**20).
void drain_lines(std::string& buf, std::size_t added, bool& skipping, const std::function<void(std::string_view)>& sink) {
    std::size_t start = 0;
    for (std::size_t i = buf.size() - added; i < buf.size(); ++i) {
        if (buf[i] != '\n' && buf[i] != '\r') continue;
        if (!skipping && sink) sink(std::string_view(buf).substr(start, i - start));
        skipping = false;
        start = i + 1;
    }
    buf.erase(0, start);
    if (buf.size() > kChildLineMax) {
        buf.clear();
        skipping = true;
    }
}
}   // namespace

Result<ChildOutcome> run_child(const ChildJob& job, std::stop_token stop) {
    proc::SpawnOptions o;
    o.argv = job.argv;
    for (const auto& [k, v] : job.env) o.env.set(k, v);
    o.cwd = job.cwd;
    o.in = job.stdin_data.empty() ? proc::Stdio::null() : proc::Stdio::pipe();
    o.out = proc::Stdio::pipe();
    o.err = job.merge_stderr ? proc::Stdio::to_stdout() : proc::Stdio::pipe();
    o.group = proc::Group::new_session;
    struct ProfileFile {
        stdfs::path path;
        ~ProfileFile() {
            std::error_code ec;
            if (!path.empty()) stdfs::remove(path, ec);
        }
    } profile_file;
    if (!job.sandbox_profile.empty()) {
#if ASTRALA_MACOS
        auto wrapped = proc::wrap_in_sandbox(std::move(o), job.sandbox_profile, job.sandbox_profile_path);
#else
        proc::SandboxPolicy policy;
        policy.files = proc::SandboxPolicy::Files::read_all;
        policy.write = job.sandbox_write;
        policy.network = proc::SandboxPolicy::Network::none;
        policy.seatbelt = job.sandbox_profile;
#if ASTRALA_WINDOWS
        // Windows (AppContainer): read_all with no network can only read what the policy lists. The engine reads its
        // program folder (the program and the DLLs beside it) and the files and folders its arguments name.
        for (std::size_t i = 0; i < job.argv.size(); ++i) {
            std::error_code ec;
            const stdfs::path a(job.argv[i]);
            if (!a.is_absolute() || !stdfs::exists(a, ec)) continue;
            policy.read.push_back(i == 0 ? a.parent_path() : a);
        }
#endif
        auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, job.sandbox_profile_path);
#endif
        profile_file.path = job.sandbox_profile_path;
        if (!wrapped) return std::unexpected(wrapped.error());
        o = std::move(*wrapped);
    }
    // The 1 GiB reserve: the weights the engine loads (+10%) and 1 GiB of working memory must fit before it starts.
    if (const std::uint64_t weights = proc::weight_file_bytes(job.argv); weights > 0) {
        if (auto st = proc::check_fits(weights + weights / 10 + (std::uint64_t{1} << 30), "this job"); !st) {
            Error e = st.error();
            e.status = 503;
            return std::unexpected(std::move(e));
        }
    }
    auto spawned = proc::Process::spawn(o);
    if (!spawned) return std::unexpected(spawned.error());
    proc::Process p = std::move(*spawned);
    ChildOutcome out;
    out.pid = p.pid();
    if (job.on_started) job.on_started(out.pid);
    proc::UniqueFd in = job.stdin_data.empty() ? proc::UniqueFd() : p.take_stdin();
    proc::UniqueFd so = p.take_stdout();
    proc::UniqueFd se = job.merge_stderr ? proc::UniqueFd() : p.take_stderr();
    std::size_t written = 0;
    std::string obuf, ebuf;
    bool oskip = false, eskip = false;
    std::vector<std::string> tail;
    auto err_line = [&](std::string_view l) {
        tail.push_back(strip(text::repair_utf8(l)));
        if (tail.size() > kStderrTailLines) tail.erase(tail.begin());
    };
    const auto deadline = std::chrono::steady_clock::now() + job.limit;
    std::array<char, 4096> chunk{};
    bool stopped = false;
    proc::LowMemoryWatch memory;
#if ASTRALA_WINDOWS
    // Windows: proc's pipe handles are read with wait_any_readable / read_some; stdin is fed by its own thread (an
    // overlapped write with the deadline), which ends when everything is written, the child closes its end or the
    // run stops.
    std::jthread feeder;
    if (in.valid()) {
        feeder = std::jthread([&in, &job, deadline](std::stop_token st) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            (void)proc::write_all(in.get(), job.stdin_data, std::max(left, std::chrono::milliseconds(1)), st);
            in = proc::UniqueFd();
        });
    }
    (void)written;
#endif
    while (so.valid() || se.valid()) {
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
            out.cancelled = stop.stop_requested();
            out.timed_out = !out.cancelled;
            stopped = true;
            break;
        }
        if (memory.low()) {
            out.out_of_memory = true;
            stopped = true;
            break;
        }
#if ASTRALA_WINDOWS
        const std::array<int, 2> fds{so.valid() ? so.get() : -1, se.valid() ? se.get() : -1};
        auto ready = proc::wait_any_readable(fds, std::chrono::milliseconds(100));
        if (!ready) break;
        if (!*ready) continue;
        const bool is_out = **ready == 0;
        proc::UniqueFd& fd = is_out ? so : se;
        auto r = proc::read_some(fd.get(), chunk);
        if (!r) {
            fd = proc::UniqueFd();
        } else if (*r) {
            if (**r == 0) {
                fd = proc::UniqueFd();
            } else {
                std::string& buf = is_out ? obuf : ebuf;
                buf.append(chunk.data(), **r);
                if (is_out) drain_lines(buf, **r, oskip, job.on_line);
                else drain_lines(buf, **r, eskip, err_line);
            }
        }
#else
        std::array<pollfd, 3> fds{};
        nfds_t n = 0;
        if (so.valid()) fds[n++] = {so.get(), POLLIN, 0};
        if (se.valid()) fds[n++] = {se.get(), POLLIN, 0};
        if (in.valid()) fds[n++] = {in.get(), POLLOUT, 0};
        if (::poll(fds.data(), n, 100) < 0 && errno != EINTR) break;
        for (nfds_t i = 0; i < n; ++i) {
            if (fds[i].revents == 0) continue;
            if (in.valid() && fds[i].fd == in.get()) {
                const std::string_view rest = std::string_view(job.stdin_data).substr(written);
                const ssize_t w = ::write(in.get(), rest.data(), rest.size());
                if (w > 0) written += static_cast<std::size_t>(w);
                if (w < 0 && errno != EAGAIN && errno != EINTR) written = job.stdin_data.size();
                if (written >= job.stdin_data.size()) in = proc::UniqueFd();
                continue;
            }
            const bool is_out = so.valid() && fds[i].fd == so.get();
            proc::UniqueFd& fd = is_out ? so : se;
            const ssize_t r = ::read(fd.get(), chunk.data(), chunk.size());
            if (r > 0) {
                std::string& buf = is_out ? obuf : ebuf;
                const auto got = static_cast<std::size_t>(r);
                buf.append(chunk.data(), got);
                if (is_out) drain_lines(buf, got, oskip, job.on_line);
                else drain_lines(buf, got, eskip, err_line);
            } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
                fd = proc::UniqueFd();
            }
        }
#endif
    }
    if (stopped) {
        (void)p.stop(kStopGrace);
        out.rc = -SIGTERM;
    } else {
        if (!obuf.empty() && !oskip && job.on_line) job.on_line(obuf);
        if (!ebuf.empty() && !eskip) err_line(ebuf);
        const auto st = p.wait_for(std::chrono::milliseconds(std::max<std::int64_t>(
            0, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count())));
        if (st) {
            out.rc = st->returncode();
        } else {
            (void)p.stop(kStopGrace);
            out.timed_out = !stop.stop_requested();
            out.cancelled = stop.stop_requested();
            out.rc = -SIGTERM;
        }
    }
    out.stderr_tail = std::move(tail);
    return out;
}

// --------------------------------------------------------------------------------------------- media probe
Result<stdfs::path> probe_executable() {
#if ASTRALA_WINDOWS
    // Windows: no execute bit; a regular file named astrala-media-probe.exe.
    auto runnable = [](const stdfs::path& c) {
        std::error_code ec;
        return stdfs::is_regular_file(c, ec);
    };
    if (auto p = env("ASTRALA_MEDIA_PROBE"); p && !p->empty()) {
        if (runnable(*p)) return stdfs::path(*p);
        return fail("unavailable", "Audio decoding is not available in this build.", 503);
    }
    if (auto self = proc::current_executable()) {
        const stdfs::path dir = self->parent_path();
        for (const stdfs::path& c : {dir / "astrala-media-probe.exe", dir.parent_path() / "media" / "astrala-media-probe.exe"})
            if (runnable(c)) return c;
    }
    return fail("unavailable", "Audio decoding is not available in this build.", 503);
#else
    if (auto p = env("ASTRALA_MEDIA_PROBE"); p && !p->empty()) {
        if (::access(p->c_str(), X_OK) == 0) return stdfs::path(*p);
        return fail("unavailable", "Audio decoding is not available in this build.", 503);
    }
    if (auto self = proc::current_executable()) {
        const stdfs::path dir = self->parent_path();
        for (const stdfs::path& c : {dir / "astrala-media-probe", dir.parent_path() / "media" / "astrala-media-probe"})
            if (::access(c.c_str(), X_OK) == 0) return c;
    }
    return fail("unavailable", "Audio decoding is not available in this build.", 503);
#endif
}

namespace {
constexpr std::string_view kProbeProfile =
    "(version 1)\n(allow default)\n(deny network*)\n(deny file-write*)\n"
    "(allow file-write* (literal \"/dev/null\"))\n";

struct ProbeRun {
    int rc = -1;
    std::string out;
};

Result<ProbeRun> run_probe(const stdfs::path& work, std::vector<std::string> args, std::span<const std::uint8_t> data,
                           std::size_t max_out) {
    if (data.size() > kProbeMaxInput) return fail("limit", "input too large", 413);
    auto exe = probe_executable();
    if (!exe) return std::unexpected(exe.error());
    if (auto st = fs::create_directories(work, 0700); !st) return std::unexpected(st.error());
    proc::SpawnOptions o;
    o.argv.push_back(exe->string());
    for (auto& a : args) o.argv.push_back(std::move(a));
    o.env.set("PATH", "/usr/bin:/bin");
    const stdfs::path profile = work / std::format("probe-{}.sb", token_hex(8));
#if ASTRALA_MACOS
    auto wrapped = proc::wrap_in_sandbox(std::move(o), kProbeProfile, profile);
#else
    // The same sandbox as kProbeProfile: everything readable, nothing writable, no network.
    proc::SandboxPolicy policy;
    policy.files = proc::SandboxPolicy::Files::read_all;
    policy.network = proc::SandboxPolicy::Network::none;
    policy.seatbelt = std::string(kProbeProfile);
#if ASTRALA_WINDOWS
    policy.read.push_back(exe->parent_path());   // AppContainer: the program and its DLLs (input comes on stdin)
#endif
    auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, profile);
#endif
    std::error_code ec;
    if (!wrapped) {
        stdfs::remove(profile, ec);
        return std::unexpected(wrapped.error());
    }
    proc::CaptureLimits lim;
    lim.timeout = kProbeTimeout;
    lim.head_bytes = max_out;
    lim.tail_bytes = 4096;
    lim.stdin_data.assign(reinterpret_cast<const char*>(data.data()), data.size());   // byte view
    auto r = proc::run_capture(std::move(*wrapped), lim);
    stdfs::remove(profile, ec);
    if (!r) return std::unexpected(r.error());
    if (r->timed_out) return fail("timeout", "decoding took too long", 415);
    if (r->omitted_bytes > 0 || !r->tail.empty()) return fail("limit", "decoded audio too large", 413);
    return ProbeRun{r->status.returncode(), std::move(r->head)};
}

Error probe_refusal(const ProbeRun& r) {
    std::string_view t = r.out;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.remove_suffix(1);
    const auto colon = t.find(": ");
    // Exit 2 is a refusal "<code>: <text>". "limit" is over a size or duration cap (the input, or MAX_SECONDS
    // since the child takes the cap): 413. Every other refusal is "not audio we can read": 415.
    if (r.rc == 2 && colon != std::string_view::npos && colon < 32) {
        std::string code(t.substr(0, colon));
        const int status = code == "limit" ? 413 : 415;
        return Error{std::move(code), std::string(t.substr(colon + 2, 300)), status};
    }
    return Error{"unsupported", std::format("probe exit {}", r.rc), 415};
}
}   // namespace

namespace {
// The cap as the probe's argument; the default is left off (the child's built-in 300 s).
Result<std::optional<std::string>> cap_arg(double max_seconds) {
    if (!std::isfinite(max_seconds) || max_seconds <= 0 || max_seconds > kProbeMaxSecondsLimit)
        return fail("invalid", "bad audio length cap", 400);
    if (max_seconds == kProbeDefaultMaxSeconds) return std::optional<std::string>();
    return std::optional<std::string>(std::format("{:.3f}", max_seconds));
}
}   // namespace

Result<AudioProbe> probe_audio_child(const stdfs::path& work, std::span<const std::uint8_t> data, double max_seconds) {
    auto cap = cap_arg(max_seconds);
    if (!cap) return std::unexpected(cap.error());
    std::vector<std::string> args{"audio-info"};
    if (*cap) args.push_back(**cap);
    auto r = run_probe(work, std::move(args), data, 4096);
    if (!r) return std::unexpected(r.error());
    if (r->rc != 0) return std::unexpected(probe_refusal(*r));
    auto j = Json::parse(strip(r->out));
    if (!j || !j->is_object()) return fail("unsupported", "unreadable probe answer", 415);
    AudioProbe p;
    p.container = (*j)["container"].str();
    p.codec = (*j)["codec"].str();
    p.rate = (*j)["rate"].double_or(0);
    p.channels = static_cast<std::uint32_t>(std::clamp<std::int64_t>((*j)["channels"].int_or(0), 0, 64));
    p.seconds = (*j)["seconds"].double_or(0);
    if (!std::isfinite(p.seconds) || p.seconds < 0) return fail("unsupported", "bad duration", 415);
    if (p.seconds > max_seconds) return fail("limit", "audio longer than the cap", 413);
    return p;
}

Result<std::vector<std::uint8_t>> decode_wav_child(const stdfs::path& work, std::span<const std::uint8_t> data,
                                                   std::uint32_t rate, double max_seconds) {
    auto cap = cap_arg(max_seconds);
    if (!cap) return std::unexpected(cap.error());
    if (rate == 0 || rate > 384'000) return fail("invalid", "bad sample rate", 400);
    // 16-bit mono for at most max_seconds + 1 s, plus header slack: anything longer is refused, whatever the header
    // said, so the server never holds more than the cap's worth of samples.
    const auto seconds = static_cast<std::size_t>(std::ceil(max_seconds)) + 1;
    const std::size_t max_out = seconds * rate * 2 + 65536;
    std::vector<std::string> args{"audio-wav", std::to_string(rate), "1"};
    if (*cap) args.push_back(**cap);
    auto r = run_probe(work, std::move(args), data, max_out);
    if (!r) return std::unexpected(r.error());
    if (r->rc != 0) return std::unexpected(probe_refusal(*r));
    // The cap itself, on what came back (the child's WAV header is 44 bytes; 1 KiB of slack).
    if (r->out.size() > static_cast<std::size_t>(std::ceil(max_seconds * rate)) * 2 + 1024)
        return fail("limit", "audio longer than the cap", 413);
    return std::vector<std::uint8_t>(r->out.begin(), r->out.end());
}

// --------------------------------------------------------------------------------------------- GPU gate
struct GpuHold::Impl {
#ifdef ASTRALA_AUDIO3D_SHARED_GPU
    feat_providers::HeavyJob job;
#else
    proc::HeavyLease lease;
#endif
};

namespace {
#ifndef ASTRALA_AUDIO3D_SHARED_GPU
proc::HeavyGate& gate() {
    static proc::HeavyGate g;
    return g;
}
#endif
}   // namespace

Result<GpuHold> gpu_heavy(std::string_view kind, std::string_view label, std::stop_token stop) {
    auto impl = std::make_shared<GpuHold::Impl>();
#ifdef ASTRALA_AUDIO3D_SHARED_GPU
    auto j = feat_providers::heavy(kind, label, stop);
    if (!j) return std::unexpected(j.error());
    impl->job = std::move(*j);
#else
    auto l = gate().acquire(kind, label, std::chrono::milliseconds::max(), stop);
    if (!l) return fail("cancelled", "The job was cancelled while it waited for its turn.", 499);
    impl->lease = std::move(*l);
#endif
    return GpuHold(std::move(impl));
}

Json gpu_status_public() {
#ifdef ASTRALA_AUDIO3D_SHARED_GPU
    Json s = feat_providers::gpu_status();
    s.erase("label");
    return s;
#else
    const proc::HeavyStatus s = gate().status();
    return Json::object({{"busy", Json(s.busy)}, {"kind", s.busy ? Json(s.kind) : Json()},
                         {"seconds", Json(s.busy ? s.seconds : 0.0)},
                         {"waiting", Json(static_cast<unsigned long long>(s.waiting))}});
#endif
}

// ------------------------------------------------------------------------------------- accounts and usage
std::expected<void, app::HttpError> prepare_run(app::Context& ctx) {
    app::Services& svc = ctx.services();
    if (!svc.config().is_server()) return {};
    auto r = svc.agent().prepare(ctx, Json::object());
    if (!r) return std::unexpected(r.error());
    return {};
}

void record_usage(app::Services& svc, const app::Principal& principal, std::string_view model_id, const Json& stats) {
    if (auto rec = svc.find<UsageRecorder>()) {
        rec->record(principal, model_id, stats, 0);
        return;
    }
    const std::string model = std::string(model_id);
    const std::string provider = model.substr(0, model.find("::"));
    auto v = [&](std::string_view k) -> db::Value {
        const Json& x = stats[k];
        if (x.is_int()) return db::Value(static_cast<long long>(x.int_or(0)));
        if (x.is_number()) return db::Value(x.double_or(0));
        if (x.is_string()) return db::Value(x.str());
        return db::Value();
    };
    (void)svc.db().execute(
        "INSERT INTO replies (user_id, session_id, ts, agent_id, agent_name, model, provider, subagent, step, "
        "prompt_tokens, cached_tokens, output_tokens, tps, ttft, elapsed, finish_reason, tool_calls) "
        "VALUES (?,NULL,?,'api','API',?,?,NULL,0,?,?,?,?,?,?,?,0)",
        {db::Value(principal.id), db::Value(now()), db::Value(model), db::Value(provider), v("prompt_tokens"),
         v("cached_tokens"), v("output_tokens"), v("tps"), v("ttft"), v("elapsed"), v("finish_reason")});
}

void free_memory(app::Services& svc) noexcept {
    for (const auto& p : svc.models().providers()) {
        if (!p || !p->managed()) continue;
        for (const std::string& name : p->loaded()) (void)svc.models().unload(std::format("{}::{}", p->id(), name));
    }
    if (auto media = svc.find<MediaEngine>()) media->unload_all();
}

Result<std::optional<Json>> one_json(app::Services& svc, std::string_view sql, std::initializer_list<db::Value> params) {
    auto r = svc.db().one(sql, params);
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    auto j = db::to_json(**r, db::BlobPolicy::null);
    if (!j) return std::unexpected(j.error());
    return std::optional<Json>(std::move(*j));
}

Result<std::vector<Json>> query_json(app::Services& svc, std::string_view sql, std::initializer_list<db::Value> params) {
    auto r = svc.db().query(sql, params);
    if (!r) return std::unexpected(r.error());
    std::vector<Json> out;
    out.reserve(r->size());
    for (const auto& row : *r) {
        auto j = db::to_json(row, db::BlobPolicy::null);
        if (!j) return std::unexpected(j.error());
        out.push_back(std::move(*j));
    }
    return out;
}

bool re_search(std::string_view pattern, std::string_view text, bool ignore_case) {
    auto rx = textlib::Regex::compile(pattern, {.flags = ignore_case ? unsigned{textlib::kIgnoreCase} : 0U});
    if (!rx) return false;
    auto m = rx->search(text);
    return m && m->has_value();
}

app::HttpError http_of(const Error& e) {
    if (e.status != 0) return app::http_error(e.status, e.message);
    return app::to_http_error(e);
}

app::Reply file_reply(const stdfs::path& path, std::string content_type,
                      std::vector<std::pair<std::string, std::string>> headers) {
    app::RawReply r;
    r.status = 200;
    r.content_type = std::move(content_type);
    r.headers = std::move(headers);
    r.body = app::FileBody{path.string(), true};
    return r;
}

}   // namespace astrala::feat_audio3d

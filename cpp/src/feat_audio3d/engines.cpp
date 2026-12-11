// The acestep.cpp and whisper.cpp children (engines.hpp). No Python reference: these engines replace the MLX helpers
// (cpp/helpers/audiogen_worker.py, cpp/helpers/mlx_speech.py) that were removed on 2026-12-10. The child handling is
// common.cpp run_child (process group, deadline, stop token, SIGTERM then SIGKILL), as every generator here uses.
#include "astrala/feat_audio3d/engines.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <deque>
#include <format>
#include <string>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/proc/memguard.hpp"
#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/platform/paths.hpp"
#include "common.hpp"

namespace astrala::feat_audio3d::engines {

namespace {

constexpr std::size_t kTokenBytes = 12;

Error engine_error(std::string message, int status = 500) { return Error{"engine", std::move(message), status}; }

std::string sb_quote(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

#if ASTRALA_WINDOWS
// Windows: the same job folder. It is created with the owner-only DACL (inherited by what is created in it) and held
// open for its whole life through a handle that does not share delete, so it cannot be renamed, replaced or removed
// while the engine runs (the device + inode check of POSIX). Inputs and outputs are opened without following a reparse
// point, and each one's final path must be directly inside the folder; an output must be a plain file with one link
// on the folder's volume.
class JobFolder {
public:
    JobFolder() = default;
    JobFolder(const JobFolder&) = delete;
    JobFolder& operator=(const JobFolder&) = delete;
    JobFolder(JobFolder&& o) noexcept
        : path_(std::move(o.path_)), dir_(std::move(o.dir_)), final_(std::move(o.final_)), volume_(o.volume_) {
        o.path_.clear();
    }
    JobFolder& operator=(JobFolder&&) = delete;
    ~JobFolder() {
        if (path_.empty()) return;
        dir_.reset();
        (void)fs::remove_tree(path_);   // never follows a junction the engine may have made
        std::error_code ec;
        stdfs::remove(profile(), ec);
    }

    [[nodiscard]] static Result<JobFolder> make(const stdfs::path& data, std::string_view kind) {
        const stdfs::path base = data / "runtime" / std::string(kind);
        std::error_code ec;
        stdfs::create_directories(base, ec);
        if (ec) return fail("io", "Cannot create the job folder.", 500);
        {   // chmod 0700 of the runtime folder: the owner-only DACL, inherited below it
            winpriv::Handle b(::CreateFileW(base.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (b.valid()) (void)winpriv::set_owner_only(b.get(), true);
        }
        JobFolder f;
        const stdfs::path p = base / token_hex(kTokenBytes);
        if (!winpriv::create_private_dir(p)) return fail("io", "Cannot create the job folder.", 500);
        f.path_ = p;
        f.dir_ = winpriv::Handle(::CreateFileW(p.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | SYNCHRONIZE,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (!f.dir_.valid() || !::GetFileInformationByHandle(f.dir_.get(), &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            return fail("io", "Cannot create the job folder.", 500);
        f.volume_ = info.dwVolumeSerialNumber;
        f.final_ = final_path(f.dir_.get());
        if (f.final_.empty()) return fail("io", "Cannot create the job folder.", 500);
        return f;
    }

    [[nodiscard]] const stdfs::path& path() const noexcept { return path_; }
    [[nodiscard]] stdfs::path profile() const { return stdfs::path(path_.wstring() + L".sb"); }

    // Writes a new file (CREATE_NEW, no reparse point followed) in the folder.
    [[nodiscard]] Status write(std::string_view name, std::string_view bytes) const {
        if (!dir_.valid()) return fail("escape", "The engine's job folder was replaced.", 500);
        if (!plain_name(name)) return fail("io", "Cannot write the engine's input.", 500);
        const stdfs::path p = path_ / stdfs::path(std::u8string(name.begin(), name.end()));
        winpriv::Handle h(::CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!h.valid()) return fail("io", "Cannot write the engine's input.", 500);
        if (!inside(h.get(), name)) return fail("escape", "The engine's job folder was replaced.", 500);
        if (!winpriv::write_all(h.get(), bytes.data(), bytes.size())) return fail("io", "Cannot write the engine's input.", 500);
        return {};
    }

    // Reads an output the engine wrote: a regular file with one link on the folder's volume, at most `max` bytes,
    // directly inside the folder, opened without following a reparse point. "not_found" when missing or not acceptable.
    [[nodiscard]] Result<std::string> read(std::string_view name, std::size_t max) const {
        if (!dir_.valid()) return fail("escape", "The engine's job folder was replaced.", 500);
        if (!plain_name(name)) return fail("not_found", "The engine wrote no output.", 500);
        const stdfs::path p = path_ / stdfs::path(std::u8string(name.begin(), name.end()));
        winpriv::Handle h(::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!h.valid()) return fail("not_found", "The engine wrote no output.", 500);
        if (!inside(h.get(), name)) return fail("escape", "The engine's job folder was replaced.", 500);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!winpriv::is_plain_disk_file(h.get()) || !::GetFileInformationByHandle(h.get(), &info) ||
            info.dwVolumeSerialNumber != volume_ || info.nNumberOfLinks != 1 ||
            ((std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow) > max)
            return fail("not_found", "The engine's output is not a plain file of an acceptable size.", 500);
        std::string data(static_cast<std::size_t>((std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow), '\0');
        std::size_t off = 0;
        while (off < data.size()) {
            const std::int64_t k = winpriv::read_some(h.get(), data.data() + off, data.size() - off);
            if (k <= 0) break;
            off += static_cast<std::size_t>(k);
        }
        data.resize(off);
        return data;
    }

private:
    // One component: no separator, no drive or stream colon, not "." / "..", no trailing dot or space.
    static bool plain_name(std::string_view n) noexcept {
        if (n.empty() || n == "." || n == ".." || n.back() == '.' || n.back() == ' ') return false;
        return n.find_first_of("/\\:") == std::string_view::npos && n.find('\0') == std::string_view::npos;
    }
    static std::wstring final_path(HANDLE h) {
        std::wstring buf(512, L'\0');
        for (;;) {
            const DWORD n = ::GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
            if (n == 0) return {};
            if (n < buf.size()) {
                buf.resize(n);
                return buf;
            }
            buf.resize(n + 1);
        }
    }
    // The opened file's final path is <folder>\<name> (case-insensitive, as NTFS compares names).
    [[nodiscard]] bool inside(HANDLE h, std::string_view name) const {
        const std::wstring got = final_path(h);
        const std::wstring want = final_ + L"\\" + stdfs::path(std::u8string(name.begin(), name.end())).wstring();
        return !got.empty() && ::CompareStringOrdinal(got.c_str(), static_cast<int>(got.size()), want.c_str(),
                                                      static_cast<int>(want.size()), TRUE) == CSTR_EQUAL;
    }

    stdfs::path path_;
    winpriv::Handle dir_;
    std::wstring final_;
    DWORD volume_ = 0;
};
#else
// A private job folder: created 0700 below <data>/runtime/<kind>, identified by device + inode, removed with its
// sandbox profile when this object goes away.
class JobFolder {
public:
    JobFolder() = default;
    JobFolder(const JobFolder&) = delete;
    JobFolder& operator=(const JobFolder&) = delete;
    JobFolder(JobFolder&& o) noexcept : path_(std::move(o.path_)), dev_(o.dev_), ino_(o.ino_) { o.path_.clear(); }
    JobFolder& operator=(JobFolder&&) = delete;
    ~JobFolder() {
        if (path_.empty()) return;
        std::error_code ec;
        stdfs::remove_all(path_, ec);
        stdfs::remove(profile(), ec);
    }

    [[nodiscard]] static Result<JobFolder> make(const stdfs::path& data, std::string_view kind) {
        const stdfs::path base = data / "runtime" / std::string(kind);
        std::error_code ec;
        stdfs::create_directories(base, ec);
        if (ec) return fail("io", "Cannot create the job folder.", 500);
        ::chmod(base.c_str(), 0700);
        JobFolder f;
        f.path_ = base / token_hex(kTokenBytes);
        if (::mkdir(f.path_.c_str(), 0700) != 0) {
            f.path_.clear();
            return fail("io", "Cannot create the job folder.", 500);
        }
        struct stat st {};
        if (::lstat(f.path_.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("io", "Cannot create the job folder.", 500);
        f.dev_ = st.st_dev;
        f.ino_ = st.st_ino;
        return f;
    }

    [[nodiscard]] const stdfs::path& path() const noexcept { return path_; }
    [[nodiscard]] stdfs::path profile() const { return stdfs::path(path_.string() + ".sb"); }

    // Writes a new file (0600, O_EXCL, no link followed) in the folder.
    [[nodiscard]] Status write(std::string_view name, std::string_view bytes) const {
        const int dfd = open_dir();
        if (dfd < 0) return fail("escape", "The engine's job folder was replaced.", 500);
        const std::string n(name);
        const int fd = ::openat(dfd, n.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        ::close(dfd);
        if (fd < 0) return fail("io", "Cannot write the engine's input.", 500);
        std::size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t k = ::write(fd, bytes.data() + off, bytes.size() - off);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) {
                ::close(fd);
                return fail("io", "Cannot write the engine's input.", 500);
            }
            off += static_cast<std::size_t>(k);
        }
        ::close(fd);
        return {};
    }

    // Reads an output the engine wrote: a regular file with one link on the folder's device, at most `max` bytes,
    // opened relative to the folder without following a link. "not_found" when it is missing or not acceptable.
    [[nodiscard]] Result<std::string> read(std::string_view name, std::size_t max) const {
        const int dfd = open_dir();
        if (dfd < 0) return fail("escape", "The engine's job folder was replaced.", 500);
        const std::string n(name);
        const int fd = ::openat(dfd, n.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        struct stat dst {};
        const bool same = ::fstat(dfd, &dst) == 0 && dst.st_dev == dev_ && dst.st_ino == ino_;
        ::close(dfd);
        if (!same) {
            if (fd >= 0) ::close(fd);
            return fail("escape", "The engine's job folder was replaced.", 500);
        }
        if (fd < 0) return fail("not_found", "The engine wrote no output.", 500);
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_dev != dev_ || st.st_nlink != 1 || st.st_size < 0 ||
            static_cast<std::uint64_t>(st.st_size) > max) {
            ::close(fd);
            return fail("not_found", "The engine's output is not a plain file of an acceptable size.", 500);
        }
        std::string data(static_cast<std::size_t>(st.st_size), '\0');
        std::size_t off = 0;
        while (off < data.size()) {
            const ssize_t k = ::read(fd, data.data() + off, data.size() - off);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            off += static_cast<std::size_t>(k);
        }
        ::close(fd);
        data.resize(off);
        return data;
    }

private:
    [[nodiscard]] int open_dir() const {
        const int dfd = ::open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd < 0) return -1;
        struct stat st {};
        if (::fstat(dfd, &st) != 0 || st.st_dev != dev_ || st.st_ino != ino_) {
            ::close(dfd);
            return -1;
        }
        return dfd;
    }

    stdfs::path path_;
    dev_t dev_ = 0;
    ino_t ino_ = 0;
};
#endif

// One engine program in the job folder: sandboxed, tracked, every output line to `on_line`, the last kTailLines kept.
struct Run {
    std::vector<std::string> argv;
    std::chrono::milliseconds limit{0};
    std::function<void(std::string_view)> on_line;
    std::function<void(pid_t)> on_pid;
};
struct RunResult {
    ChildOutcome outcome;
    std::deque<std::string> tail;
};

Result<RunResult> run_program(const stdfs::path& data, const JobFolder& work, const Run& r, std::stop_token stop) {
    ChildJob cj;
    cj.argv = r.argv;
    cj.env = child_env({}, {{"TMPDIR", work.path().string() + "/"}, {"HOME", work.path().string()}});
    cj.cwd = work.path();
    cj.merge_stderr = true;
    cj.limit = r.limit;
    cj.sandbox_profile = sandbox_profile(work.path());
    cj.sandbox_profile_path = work.profile();
    cj.sandbox_write = {work.path()};
    RunResult out;
    cj.on_line = [&](std::string_view raw) {
        std::string line = strip(text::repair_utf8(raw.substr(0, std::min<std::size_t>(raw.size(), 4096))));
        if (line.empty()) return;
        out.tail.push_back(line);
        while (out.tail.size() > kTailLines) out.tail.pop_front();
        if (r.on_line) r.on_line(line);
    };
    pid_t tracked = -1;
    cj.on_started = [&](pid_t pid) {
        tracked = pid;
        track_child(data, pid, stdfs::path(r.argv.front()).filename().string());
        if (r.on_pid) r.on_pid(pid);
    };
    auto res = run_child(cj, stop);
    if (tracked > 0) untrack_child(data, tracked);
    if (!res) return std::unexpected(res.error());
    out.outcome = *res;
    return out;
}

// The error for a run that did not succeed (cancel, deadline, exit status), with the last line as the detail.
std::optional<Error> run_failure(const RunResult& r, std::string_view what, std::chrono::milliseconds limit,
                                 std::optional<std::string>* detail) {
    if (r.outcome.cancelled) return Error{"cancelled", "Cancelled.", 499};
    if (r.outcome.out_of_memory) return Error{"memory", proc::low_memory_message("this job"), 503};
    if (r.outcome.timed_out)
        return Error{"timeout", timeout_message(static_cast<double>(limit.count()) / 1000.0), 504};
    if (r.outcome.rc != 0) {
        const std::string last = r.tail.empty() ? std::string() : r.tail.back();
        if (detail != nullptr) *detail = cut_chars(last, kEngineLineMax);
        return engine_error(std::format("{} stopped with an error (exit status {}).", what, r.outcome.rc));
    }
    return std::nullopt;
}

std::chrono::milliseconds remaining(std::chrono::steady_clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    return std::max(left, std::chrono::milliseconds(1));
}

// The command prefix of engine tool `name`: a test's program run directly, else {astrala-engine, name}.
Result<std::vector<std::string>> program(const std::optional<stdfs::path>& given, std::string_view name) {
    if (given) {
#if ASTRALA_WINDOWS
        // Windows: an absolute path to a regular file (there is no execute bit; CreateProcessW decides).
        std::error_code ec;
        if (given->is_relative() || !stdfs::is_regular_file(*given, ec)) return std::unexpected(engine_missing(name));
#else
        struct stat st {};
        if (given->is_relative() || ::stat(given->c_str(), &st) != 0 || !S_ISREG(st.st_mode) || ::access(given->c_str(), X_OK) != 0)
            return std::unexpected(engine_missing(name));
#endif
        return std::vector<std::string>{given->string()};
    }
    if (auto c = platform::engine_command(name)) return *c;
    return std::unexpected(engine_missing(name));
}

// A command prefix followed by its arguments.
std::vector<std::string> with_args(const std::vector<std::string>& prefix, std::initializer_list<std::string> args) {
    std::vector<std::string> out = prefix;
    out.insert(out.end(), args.begin(), args.end());
    return out;
}

std::optional<std::int64_t> to_int(std::string_view s) {
    std::int64_t v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

}   // namespace

Error engine_missing(std::string_view program) {
    return Error{"unavailable",
                 std::format("The {} engine is not installed ({} was not found in the app's engines folder).",
                             program.starts_with("ace") ? "ACE-Step music" : "whisper.cpp speech-to-text", program),
                 503};
}

std::string sandbox_profile(const stdfs::path& work) {
    std::error_code ec;
    const auto real = stdfs::weakly_canonical(work, ec);
    const std::string w = (ec ? work : real).string();
    return std::format(
        "(version 1)\n"
        "(allow default)\n"
        "; the audio engines never need the network: model files are local, nothing is downloaded.\n"
        "(deny network*)\n"
        "; they write only into their own job folder.\n"
        "(deny file-write*)\n"
        "(allow file-write* (subpath {}) (literal \"/dev/null\") (literal \"/dev/stdout\") (literal \"/dev/stderr\")\n"
        "                   (regex #\"^/dev/tty\"))\n",
        sb_quote(w));
}

std::optional<std::pair<std::int64_t, std::int64_t>> parse_progress(std::string_view line) noexcept {
    // Only lines that speak of steps or a percentage (acestep: "[DiT] Step 3/8 t=...", whisper: "progress = 40%"); a
    // model description such as "Nh=16/16" is not progress.
    const bool stepish = line.find("Step") != std::string_view::npos || line.find("step") != std::string_view::npos;
    if (!stepish && line.find('%') == std::string_view::npos) return std::nullopt;
    // "N%" -> (N, 100)
    if (const auto pct = line.find('%'); pct != std::string_view::npos) {
        std::size_t b = pct;
        while (b > 0 && line[b - 1] == ' ') --b;
        std::size_t a = b;
        while (a > 0 && line[a - 1] >= '0' && line[a - 1] <= '9' && b - a < 3) --a;
        if (a < b)
            if (auto v = to_int(line.substr(a, b - a)); v && *v <= 100) return std::pair{*v, std::int64_t{100}};
    }
    if (!stepish) return std::nullopt;
    // "N/M" or "N / M"
    for (std::size_t slash = line.find('/'); slash != std::string_view::npos; slash = line.find('/', slash + 1)) {
        std::size_t b = slash;
        while (b > 0 && line[b - 1] == ' ') --b;
        std::size_t a = b;
        while (a > 0 && line[a - 1] >= '0' && line[a - 1] <= '9' && b - a < 9) --a;
        std::size_t c = slash + 1;
        while (c < line.size() && line[c] == ' ') ++c;
        std::size_t d = c;
        while (d < line.size() && line[d] >= '0' && line[d] <= '9' && d - c < 9) ++d;
        if (a == b || c == d) continue;
        const auto done = to_int(line.substr(a, b - a));
        const auto total = to_int(line.substr(c, d - c));
        if (done && total && *total > 0 && *total <= kMaxProgressTotal && *done <= *total) return std::pair{*done, *total};
    }
    return std::nullopt;
}

// ------------------------------------------------------------------------------------------------ music

Result<std::string> run_music(const MusicJob& job, std::stop_token stop) {
    auto lm = program(job.lm, kAceLm);
    if (!lm) return std::unexpected(lm.error());
    auto synth = program(job.synth, kAceSynth);
    if (!synth) return std::unexpected(synth.error());
    std::error_code ec;
    if (!stdfs::is_directory(job.models, ec)) return fail("unavailable", "The music model is not downloaded.", 503);
    if (!job.request.is_object() || !job.request["caption"].is_string())
        return fail("invalid", "The music request has no description.", 400);
    auto work = JobFolder::make(job.data, "acestep");
    if (!work) return std::unexpected(work.error());
    Json req = job.request;
    req.set("output_format", Json("wav16"));
    req.set("lm_batch_size", Json(1));
    req.set("synth_batch_size", Json(1));
    if (auto st = work->write("request.json", req.dump()); !st) return std::unexpected(st.error());
    const auto deadline = std::chrono::steady_clock::now() + job.limit;
    auto emit = [&](Json ev) {
        if (job.on_event) job.on_event(ev);
    };
    auto progress = [&](std::string_view line) {
        if (auto p = parse_progress(line))
            emit(Json::object({{"event", Json("progress")}, {"done", Json(static_cast<long long>(p->first))},
                               {"total", Json(static_cast<long long>(p->second))}}));
    };
    const std::string models = job.models.string();
    // 1. ace-lm: caption (+ lyrics) -> metadata, lyrics and audio codes in request0.json
    emit(Json::object({{"event", Json("phase")}, {"phase", Json("lyrics")}}));
    Run r1{with_args(*lm, {"--models", models, "--request", (work->path() / "request.json").string()}),
           remaining(deadline), progress, job.on_pid};
    auto a = run_program(job.data, *work, r1, stop);
    if (!a) return std::unexpected(a.error());
    if (auto e = run_failure(*a, "The music engine (ace-lm)", job.limit, job.error_detail)) return std::unexpected(*e);
    auto lm_out = work->read("request0.json", kMaxRequestJson);
    if (!lm_out) {
        if (lm_out.error().code == "escape") return std::unexpected(lm_out.error());
        return std::unexpected(engine_error("The music engine (ace-lm) wrote no usable request."));
    }
    auto parsed = Json::parse(*lm_out);
    if (!parsed || !parsed->is_object()) return std::unexpected(engine_error("The music engine (ace-lm) wrote no usable request."));
    // 2. ace-synth: DiT + VAE -> request00.wav. The request the synthesizer reads is rewritten by us: the engine's
    // own file is input data, and the output format stays WAV whatever it says.
    Json synth_req = *parsed;
    synth_req.set("output_format", Json("wav16"));
    synth_req.set("synth_batch_size", Json(1));
    if (auto st = work->write("synth.json", synth_req.dump()); !st) return std::unexpected(st.error());
    emit(Json::object({{"event", Json("phase")}, {"phase", Json("audio")}}));
    Run r2{with_args(*synth, {"--models", models, "--request", (work->path() / "synth.json").string()}),
           remaining(deadline), progress, job.on_pid};
    auto b = run_program(job.data, *work, r2, stop);
    if (!b) return std::unexpected(b.error());
    if (auto e = run_failure(*b, "The music engine (ace-synth)", job.limit, job.error_detail)) return std::unexpected(*e);
    auto wav = work->read("synth0.wav", kMaxAudioOutput);
    if (!wav) {
        if (wav.error().code == "escape") return std::unexpected(wav.error());
        return std::unexpected(engine_error("The music engine (ace-synth) wrote no audio."));
    }
    if (wav->size() < 44 || !std::string_view(*wav).starts_with("RIFF") || std::string_view(*wav).substr(8, 4) != "WAVE")
        return std::unexpected(engine_error("The music engine (ace-synth) wrote no WAV audio."));
    return std::move(*wav);
}

// ------------------------------------------------------------------------------------------------ speech to text

Result<Transcript> parse_whisper_json(std::string_view text) {
    if (text.size() > kMaxTranscriptJson) return std::unexpected(engine_error("The speech-to-text result is too large."));
    Json::ParseOptions po;
    po.max_depth = 16;
    auto j = Json::parse(text, po);
    if (!j || !j->is_object()) return std::unexpected(engine_error("The speech-to-text engine wrote no usable result."));
    Transcript t;
    const Json& lang = (*j)["result"]["language"];
    if (lang.is_string() && lang.str().size() <= kMaxLanguage &&
        std::ranges::all_of(lang.str(), [](char c) { return (c >= 'a' && c <= 'z') || c == '-' || c == '_'; }))
        t.language = lang.str();
    const Json& segs = (*j)["transcription"];
    if (!segs.is_array()) return std::unexpected(engine_error("The speech-to-text engine wrote no usable result."));
    if (segs.size() > kMaxSegments) return std::unexpected(engine_error("The speech-to-text result has too many segments."));
    std::string joined;
    long long id = 0;
    for (const Json& s : segs.items()) {
        if (!s.is_object() || !s["text"].is_string()) continue;
        std::string seg = text::repair_utf8(s["text"].str().substr(0, std::min<std::size_t>(s["text"].str().size(), kMaxSegmentText)));
        if (joined.size() + seg.size() > kMaxTranscriptBytes)
            return std::unexpected(engine_error("The speech-to-text result is too large."));
        joined += seg;
        auto ms = [&](const char* k) -> double {
            const Json& v = s["offsets"][k];
            const double d = v.is_number() ? v.double_or(0) : 0;
            return d >= 0 && d < 1e12 ? d / 1000.0 : 0;
        };
        t.segments.push_back(Json::object({{"id", Json(id++)}, {"start", Json(ms("from"))}, {"end", Json(ms("to"))},
                                           {"text", Json(strip(seg))}}));
    }
    t.text = strip(joined);
    return t;
}

Result<Transcript> run_whisper(const TranscribeJob& job, std::stop_token stop) {
    auto bin = program(job.binary, kWhisperCli);
    if (!bin) return std::unexpected(bin.error());
    // The model is data: a whisper.cpp GGML file (magic checked) or GGUF; never pickle, never a link to elsewhere.
    if (auto safe = feat_localmodels::require_safe_file(job.model, "This speech model"); !safe) return std::unexpected(safe.error());
    std::error_code ec;
    if (!stdfs::is_regular_file(job.model, ec)) return fail("unavailable", "The speech-to-text model is not downloaded.", 503);
    if (job.language.size() > kMaxLanguage ||
        !std::ranges::all_of(job.language, [](char c) { return (c >= 'a' && c <= 'z') || c == '-' || c == '_'; }))
        return fail("invalid", "Unknown language code.", 400);
    auto work = JobFolder::make(job.data, "whisper");
    if (!work) return std::unexpected(work.error());
    if (auto st = work->write("in.wav", job.wav); !st) return std::unexpected(st.error());
    std::vector<std::string> argv = with_args(*bin, {"-m", job.model.string(), "-f", (work->path() / "in.wav").string(),
                                     "-l", job.language.empty() ? std::string("auto") : job.language,
                                     "-oj", "-of", (work->path() / "out").string(), "-np"});
    if (!job.prompt.empty()) argv.insert(argv.end(), {"--prompt", cut_chars(job.prompt, 1000)});
    Run r{std::move(argv), job.limit, {}, job.on_pid};
    auto res = run_program(job.data, *work, r, stop);
    if (!res) return std::unexpected(res.error());
    if (auto e = run_failure(*res, "The speech-to-text engine", job.limit, nullptr)) return std::unexpected(*e);
    auto out = work->read("out.json", kMaxTranscriptJson);
    if (!out) {
        if (out.error().code == "escape") return std::unexpected(out.error());
        return std::unexpected(engine_error("The speech-to-text engine wrote no result."));
    }
    return parse_whisper_json(*out);
}

}   // namespace astrala::feat_audio3d::engines

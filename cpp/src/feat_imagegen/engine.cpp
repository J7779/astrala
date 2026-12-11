// Python matched: astrala/imagegen.py (ENGINE_DIR, sdcpp_binary, SdCppEngine.run: one child per job in its own
// session, cwd = the job folder, minimal environment, tail of 40 lines; _stop: SIGTERM to the group, 5 s, SIGKILL),
// astrala/videogen.py (SdCppVideoEngine.run, _ebml, _uint, webm_from_vp8, avi_read, avi_to_webm_wav),
// astrala/media.py (supervise: cancel / time limit; track_child / untrack_child).
#include "engine.hpp"

#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>

#include "astrala/base/fs.hpp"
#include "astrala/media/image.hpp"
#include "astrala/platform/paths.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/memguard.hpp"
#include "astrala/proc/process.hpp"
#include "common.hpp"
#include "requests.hpp"

namespace astrala::feat_imagegen {

namespace {
std::string sb_quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::uint32_t le32(std::string_view d, std::size_t i) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(d[i])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(d[i + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(d[i + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(d[i + 3])) << 24);
}
std::uint16_t le16(std::string_view d, std::size_t i) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(d[i]) | (static_cast<unsigned char>(d[i + 1]) << 8));
}
void put_le32(std::string& s, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
void put_le16(std::string& s, std::uint16_t v) {
    s.push_back(static_cast<char>(v & 0xff));
    s.push_back(static_cast<char>(v >> 8));
}
std::string be_bytes(std::uint64_t v, std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) s[n - 1 - i] = static_cast<char>((v >> (8 * i)) & 0xff);
    return s;
}
// videogen._uint
std::string uint_bytes(std::uint64_t v) {
    std::size_t n = 1;
    while (n < 8 && (v >> (8 * n)) != 0) ++n;
    return be_bytes(v, n);
}
// videogen._ebml: id, 8-byte size marker (0x01 + 7 bytes), data
std::string ebml(std::uint32_t id, std::string_view data) {
    std::size_t n = 1;
    while (n < 4 && (id >> (8 * n)) != 0) ++n;
    return be_bytes(id, n) + std::string("\x01", 1) + be_bytes(data.size(), 7) + std::string(data);
}
std::string be_double(double d) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof bits);
    return be_bytes(bits, 8);
}
}   // namespace

std::optional<std::vector<std::string>> sdcpp_command(const app::Paths&) { return platform::engine_command("sd-cli"); }

std::string sdcpp_sandbox_profile(const stdfs::path& work) {
    std::error_code ec;
    auto real = stdfs::weakly_canonical(work, ec);
    const std::string w = (ec ? work : real).string();
    return std::format(
        "(version 1)\n"
        "(allow default)\n"
        "; sd-cli never needs the network: model files are local, nothing is downloaded.\n"
        "(deny network*)\n"
        "; It writes only into its own job folder (outputs, preview, temporary files).\n"
        "(deny file-write*)\n"
        "(allow file-write* (subpath {}) (literal \"/dev/null\") (literal \"/dev/stdout\") (literal \"/dev/stderr\")\n"
        "                   (regex #\"^/dev/tty\"))\n",
        sb_quote(w));
}

proc::SandboxPolicy sdcpp_sandbox_policy(const stdfs::path& work, const std::vector<std::string>& argv) {
    proc::SandboxPolicy p;
    p.seatbelt = sdcpp_sandbox_profile(work);
    p.files = proc::SandboxPolicy::Files::listed;
    p.network = proc::SandboxPolicy::Network::none;
    for (const auto& a : argv) {
#if ASTRALA_WINDOWS
        if (a.empty() || !stdfs::path(a).is_absolute() || a.find('\0') != std::string::npos) continue;
#else
        if (a.empty() || a.front() != '/' || a.find('\0') != std::string::npos) continue;
#endif
        std::error_code ec;
        if (stdfs::exists(stdfs::path(a), ec)) p.read.emplace_back(a);   // the engine, model files, input images
    }
    p.write.push_back(work);
    return p;
}

// ------------------------------------------------------------------------------------------------ work folder
WorkDir::WorkDir(WorkDir&& o) noexcept : path(std::move(o.path)), dev(o.dev), ino(o.ino) { o.path.clear(); }

WorkDir::~WorkDir() {
    if (path.empty()) return;
    std::error_code ec;
#if ASTRALA_WINDOWS
    (void)fs::remove_tree(path);   // the engine wrote here: never through a junction (libc++ remove_all would follow one)
#else
    stdfs::remove_all(path, ec);
#endif
    stdfs::remove(stdfs::path(path.string() + ".sb"), ec);
}

#if ASTRALA_WINDOWS
// Windows form of the job folder: the folder is identified by volume serial and file index (st_dev, st_ino), held
// open without FILE_SHARE_DELETE while it is used (so it cannot be renamed or replaced meanwhile), and every file in
// it is opened with fs::open_beneath (a reparse point is refused, never followed).
namespace {
struct DirHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    DirHandle() = default;
    DirHandle(const DirHandle&) = delete;
    DirHandle& operator=(const DirHandle&) = delete;
    ~DirHandle() {
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
};
bool open_dir(const stdfs::path& p, DirHandle& d, std::uint64_t& dev, std::uint64_t& ino) {
    d.h = ::CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (d.h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(d.h, &info) == FALSE || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return false;
    dev = info.dwVolumeSerialNumber;
    ino = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}
bool open_work(const WorkDir& work, DirHandle& d) {
    std::uint64_t dev = 0, ino = 0;
    return open_dir(work.path, d, dev, ino) && dev == work.dev && ino == work.ino;
}
bool plain_name(std::string_view name) {
    return !name.empty() && !name.starts_with('.') && name.find_first_of("/\\:") == std::string_view::npos &&
           fs::is_windows_file_name(name);
}
}   // namespace

Result<WorkDir> make_work_dir(const stdfs::path& data, std::string_view prefix) {
    const stdfs::path base = data / "runtime" / "sdcpp";
    if (auto st = fs::create_directories(base, 0700); !st) return fail("io", "Cannot create the job folder.", 500);
    (void)fs::set_mode(base, 0700);
    WorkDir w;
    w.path = base / std::format("{}{}", prefix, token(12));
    if (::CreateDirectoryW(w.path.c_str(), nullptr) == FALSE) return fail("io", "Cannot create the job folder.", 500);
    (void)fs::set_mode(w.path, 0700);   // an explicit DACL: this user and SYSTEM (the sandbox adds its own grant)
    DirHandle d;
    std::uint64_t dev = 0, ino = 0;
    if (!open_dir(w.path, d, dev, ino)) return fail("io", "Cannot create the job folder.", 500);
    w.dev = dev;
    w.ino = ino;
    return w;
}

Status write_work_file(const WorkDir& work, std::string_view name, std::string_view bytes) {
    if (!plain_name(name)) return fail("invalid", "bad name", 500);
    DirHandle d;
    if (!open_work(work, d)) return fail("escape", "The job folder changed.", 500);
    auto f = fs::open_beneath(work.path, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (!f) return fail("io", "Cannot write the input picture.", 500);
    if (!f->write_all(bytes)) return fail("io", "Cannot write the input picture.", 500);
    return {};
}

Result<std::vector<std::pair<std::string, std::string>>> collect_outputs(const WorkDir& work, std::string_view prefix,
                                                                      std::string_view suffix) {
    DirHandle d;
    if (!open_work(work, d)) return fail("escape", "The engine's job folder was replaced.", 500);
    std::vector<std::string> names;
    {
        std::error_code ec;
        for (auto it = stdfs::directory_iterator(work.path, ec); !ec && it != stdfs::directory_iterator(); it.increment(ec)) {
            const std::string n = it->path().filename().string();
            if (n.starts_with(prefix) && n.ends_with(suffix) && n.size() >= prefix.size() + suffix.size()) names.push_back(n);
            if (names.size() > 1000) break;
        }
        if (ec) return fail("io", "Cannot read the job folder.", 500);
    }
    std::ranges::sort(names);
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& n : names) {
        if (out.size() >= kMaxOutputFiles) break;
        if (!plain_name(n)) continue;
        auto f = fs::open_beneath(work.path, n, O_RDONLY);
        if (!f) continue;   // a reparse point or gone: never followed
        const auto h = reinterpret_cast<HANDLE>(::_get_osfhandle(f->get()));   // C API boundary
        BY_HANDLE_FILE_INFORMATION info{};
        if (h == INVALID_HANDLE_VALUE || ::GetFileInformationByHandle(h, &info) == FALSE ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
            info.dwVolumeSerialNumber != work.dev || info.nNumberOfLinks != 1)
            continue;
        const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (size > kMaxOutputFile) continue;
        auto data = f->read_all(kMaxOutputFile);
        if (!data) continue;
        out.emplace_back(n, std::move(*data));
    }
    if (!open_work(work, d)) return fail("escape", "The engine's job folder was replaced.", 500);
    return out;
}
#else
Result<WorkDir> make_work_dir(const stdfs::path& data, std::string_view prefix) {
    const stdfs::path base = data / "runtime" / "sdcpp";
    std::error_code ec;
    stdfs::create_directories(base, ec);
    if (ec) return fail("io", "Cannot create the job folder.", 500);
    ::chmod(base.c_str(), 0700);
    WorkDir w;
    w.path = base / std::format("{}{}", prefix, token(12));
    if (::mkdir(w.path.c_str(), 0700) != 0) return fail("io", "Cannot create the job folder.", 500);
    struct stat st {};
    if (::lstat(w.path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("io", "Cannot create the job folder.", 500);
    w.dev = st.st_dev;
    w.ino = st.st_ino;
    return w;
}

namespace {
int open_work(const WorkDir& work) {
    const int dfd = ::open(work.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return -1;
    struct stat st {};
    if (::fstat(dfd, &st) != 0 || st.st_dev != work.dev || st.st_ino != work.ino) {
        ::close(dfd);
        return -1;
    }
    return dfd;
}
}   // namespace

Status write_work_file(const WorkDir& work, std::string_view name, std::string_view bytes) {
    if (name.find('/') != std::string_view::npos || name.empty() || name.starts_with('.')) return fail("invalid", "bad name", 500);
    const int dfd = open_work(work);
    if (dfd < 0) return fail("escape", "The job folder changed.", 500);
    const std::string n(name);
    const int fd = ::openat(dfd, n.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    ::close(dfd);
    if (fd < 0) return fail("io", "Cannot write the input picture.", 500);
    std::size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t k = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) {
            ::close(fd);
            return fail("io", "Cannot write the input picture.", 500);
        }
        off += static_cast<std::size_t>(k);
    }
    ::close(fd);
    return {};
}

Result<std::vector<std::pair<std::string, std::string>>> collect_outputs(const WorkDir& work, std::string_view prefix,
                                                                      std::string_view suffix) {
    const int dfd = open_work(work);
    if (dfd < 0) return fail("escape", "The engine's job folder was replaced.", 500);
    std::vector<std::string> names;
    {
        const int lfd = ::dup(dfd);
        DIR* d = lfd >= 0 ? ::fdopendir(lfd) : nullptr;
        if (d == nullptr) {
            if (lfd >= 0) ::close(lfd);
            ::close(dfd);
            return fail("io", "Cannot read the job folder.", 500);
        }
        while (dirent* e = ::readdir(d)) {
            const std::string_view n(e->d_name, ::strnlen(e->d_name, sizeof e->d_name));
            if (n.starts_with(prefix) && n.ends_with(suffix) && n.size() >= prefix.size() + suffix.size()) names.emplace_back(n);
            if (names.size() > 1000) break;
        }
        ::closedir(d);
    }
    std::ranges::sort(names);
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& n : names) {
        if (out.size() >= kMaxOutputFiles) break;
        const int fd = ::openat(dfd, n.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) continue;   // a symlink (ELOOP) or gone: never followed
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_dev != work.dev || st.st_nlink != 1 || st.st_size < 0 ||
            static_cast<std::uint64_t>(st.st_size) > kMaxOutputFile) {
            ::close(fd);
            continue;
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
        out.emplace_back(n, std::move(data));
    }
    struct stat st {};
    const bool same = ::fstat(dfd, &st) == 0 && st.st_dev == work.dev && st.st_ino == work.ino;
    ::close(dfd);
    if (!same) return fail("escape", "The engine's job folder was replaced.", 500);
    return out;
}
#endif

// ------------------------------------------------------------------------------------------------ the child
Result<EngineOutcome> run_engine(app::Services& svc, const WorkDir& work, const EngineRun& run, std::stop_token stop) {
    const stdfs::path data(svc.paths().data);
    proc::SpawnOptions o;
    o.argv = run.argv;
    o.env = proc::Environment::engine();
#if ASTRALA_WINDOWS
    o.env.set("TEMP", work.path.string()).set("TMP", work.path.string());
#else
    o.env.set("TMPDIR", work.path.string() + "/");
#endif
    o.cwd = work.path;
    o.in = proc::Stdio::null();
    o.out = proc::Stdio::pipe();
    o.err = proc::Stdio::to_stdout();
    o.group = proc::Group::new_session;
    // The 1 GiB reserve: the weights the engine loads (+10%) and its working memory must fit before it starts.
    if (const std::uint64_t weights = proc::weight_file_bytes(run.argv); weights > 0) {
        if (auto st = proc::check_fits(weights + weights / 10 + kEngineWorkMemory, "this job"); !st) {
            Error e = st.error();
            e.status = 503;
            return std::unexpected(std::move(e));
        }
    }
    auto policy = sdcpp_sandbox_policy(work.path, o.argv);
    auto wrapped = proc::wrap_in_sandbox(std::move(o), policy, stdfs::path(work.path.string() + ".sb"));
    if (!wrapped) return std::unexpected(wrapped.error());
    auto child = proc::Process::spawn(*wrapped);
    if (!child) return std::unexpected(child.error());
    const pid_t pid = child->pid();
    track_child(data, pid, path_name(run.argv.front()));   // G10: a later start stops it if this server dies
    std::optional<proc::Process> guardian;
    {
        stdfs::path gexe = run.guardian_exe;
        if (gexe.empty())
            if (auto self = proc::current_executable(); self && self->filename() == "astrala-server") gexe = *self;
        if (!gexe.empty())
            if (auto g = proc::launch_guardian(pid, gexe)) guardian.emplace(std::move(*g));
    }
    if (run.on_start) run.on_start(pid);
    EngineOutcome out;
    std::deque<std::string> tail;
    LineSplitter split;
    auto sink = [&](std::string_view raw) {
        std::string line = clean_line(raw);
        if (line.empty()) return;
        tail.push_back(line);
        while (tail.size() > kTailLines) tail.pop_front();
        if (run.on_line) run.on_line(line);
    };
    proc::UniqueFd fd = child->take_stdout();
    const auto start = std::chrono::steady_clock::now();
    const bool limited = run.limit_seconds > 0 && std::isfinite(run.limit_seconds);
    const auto deadline = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                      std::chrono::duration<double>(limited ? run.limit_seconds : 1e9));
    std::string buf(64 * 1024, '\0');
    bool eof = false;
    proc::LowMemoryWatch memory;
    while (true) {
        if (stop.stop_requested()) {
            out.cancelled = true;
            break;
        }
        if (memory.low()) {
            out.out_of_memory = true;
            break;
        }
        if (limited && std::chrono::steady_clock::now() >= deadline) {
            out.timed_out = true;
            break;
        }
        if (eof) {
            auto st = child->wait_for(std::chrono::milliseconds(100));
            if (st) break;
            continue;
        }
#if ASTRALA_WINDOWS
        auto ready = proc::wait_readable(fd.get(), std::chrono::milliseconds(100));
        if (!ready) eof = true;
        if (!ready || !*ready) continue;
        auto got = proc::read_some(fd.get(), buf);
        if (!got) {
            eof = true;
            continue;
        }
        if (!*got) continue;
        if (**got == 0) {
            eof = true;
            continue;
        }
        split.feed(std::string_view(buf.data(), **got), sink);
#else
        pollfd p{fd.get(), POLLIN, 0};
        const int r = ::poll(&p, 1, 100);
        if (r < 0 && errno != EINTR) eof = true;
        if (r <= 0) continue;
        const ssize_t k = ::read(fd.get(), buf.data(), buf.size());
        if (k < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (k <= 0) {
            eof = true;
            continue;
        }
        split.feed(std::string_view(buf.data(), static_cast<std::size_t>(k)), sink);
#endif
    }
    proc::ExitStatus st;
    if (out.cancelled || out.timed_out || out.out_of_memory) st = child->stop(kStopGrace);
    else st = child->wait();
    out.returncode = st.returncode();
    out.peak_rss = child->peak_rss().value_or(0);
    untrack_child(data, pid);
    out.tail.assign(tail.begin(), tail.end());
    return out;
}

// ------------------------------------------------------------------------------------------------ AVI -> WebM + WAV
Result<AviParts> avi_read(std::string_view data) {
    if (data.size() < 12 || data.substr(0, 4) != "RIFF" || data.substr(8, 4) != "AVI ") return fail("parse", "not an AVI file", 500);
    AviParts out;
    bool pending_auds = false;
    std::size_t total = 0;
    // Iterative walk of nested LIST/RIFF chunks (depth limited).
    struct Range { std::size_t i, end; };
    std::vector<Range> stack{{12, data.size()}};
    while (!stack.empty()) {
        Range& r = stack.back();
        if (r.i + 8 > r.end) {
            stack.pop_back();
            continue;
        }
        const std::string_view cid = data.substr(r.i, 4);
        const std::size_t size = le32(data, r.i + 4);
        const std::size_t body_at = r.i + 8;
        const std::size_t body_end = std::min(r.end, body_at + std::min(size, r.end - body_at));
        const std::string_view body = data.substr(body_at, body_end - body_at);
        std::size_t next = body_at + size + (size & 1U);
        if (next < body_at) next = r.end;   // overflow guard
        r.i = next;
        if (cid == "LIST" || cid == "RIFF") {
            if (stack.size() > 16) return fail("limit", "AVI nesting too deep", 500);
            if (body_at + 4 <= body_end) stack.push_back({body_at + 4, body_end});
        } else if (cid == "strh") {
            pending_auds = body.substr(0, 4) == "auds";
        } else if (cid == "strf" && pending_auds) {
            out.wfx = std::string(body);
        } else if (cid.substr(2) == "dc" || cid.substr(2) == "db") {
            out.frames.emplace_back(body);
            total += body.size();
        } else if (cid.substr(2) == "wb") {
            out.pcm.emplace_back(body);
            total += body.size();
        }
        if (out.frames.size() + out.pcm.size() > 1'000'000) return fail("limit", "too many AVI chunks", 500);
    }
    (void)total;
    return out;
}

std::string webm_from_vp8(const std::vector<std::string>& frames, std::uint32_t w, std::uint32_t h, std::int64_t fps) {
    const double ms = 1000.0 / static_cast<double>(std::max<std::int64_t>(1, fps));
    const std::string head = ebml(0x1A45DFA3, ebml(0x4286, uint_bytes(1)) + ebml(0x42F7, uint_bytes(1)) + ebml(0x42F2, uint_bytes(4)) +
                                                  ebml(0x42F3, uint_bytes(8)) + ebml(0x4282, "webm") + ebml(0x4287, uint_bytes(2)) +
                                                  ebml(0x4285, uint_bytes(2)));
    const std::string info = ebml(0x1549A966, ebml(0x2AD7B1, uint_bytes(1'000'000)) +
                                                  ebml(0x4489, be_double(ms * static_cast<double>(frames.size()))) +
                                                  ebml(0x4D80, "astrala") + ebml(0x5741, "astrala"));
    const std::string track = ebml(0xAE, ebml(0xD7, uint_bytes(1)) + ebml(0x73C5, uint_bytes(1)) + ebml(0x83, uint_bytes(1)) +
                                             ebml(0x86, "V_VP8") + ebml(0xE0, ebml(0xB0, uint_bytes(w)) + ebml(0xBA, uint_bytes(h))));
    std::string clusters;
    constexpr std::size_t per = 300;
    for (std::size_t c0 = 0; c0 < frames.size(); c0 += per) {
        const auto t0 = static_cast<std::int64_t>(static_cast<double>(c0) * ms);
        std::string blocks;
        for (std::size_t i = c0; i < std::min(frames.size(), c0 + per); ++i) {
            const auto rel = static_cast<std::int64_t>(static_cast<double>(i) * ms) - t0;
            const auto tc = static_cast<std::uint16_t>(static_cast<std::int16_t>(rel));
            blocks += ebml(0xA3, std::string("\x81", 1) + be_bytes(tc, 2) + std::string("\x80", 1) + frames[i]);
        }
        clusters += ebml(0x1F43B675, ebml(0xE7, uint_bytes(static_cast<std::uint64_t>(t0))) + blocks);
    }
    return head + ebml(0x18538067, info + ebml(0x1654AE6B, track) + clusters);
}

Result<std::pair<std::string, std::optional<std::string>>> avi_to_webm_wav(std::string_view data, std::int64_t fps) {
    auto a = avi_read(data);
    if (!a) return std::unexpected(a.error());
    if (a->frames.empty()) return fail("engine", "The video engine wrote no frames.", 500);
    if (!media::webp_encoding_available()) return fail("unsupported", "Could not encode a video frame.", 500);
    std::vector<std::string> vp8;
    std::uint32_t w = 0, h = 0;
    for (const auto& jpg : a->frames) {
        auto img = media::decode_image(std::span(reinterpret_cast<const std::uint8_t*>(jpg.data()), jpg.size()));   // byte view
        if (!img) return fail("engine", "Could not encode a video frame.", 500);
        w = img->width();
        h = img->height();
        auto webp = media::encode_webp(*img, 88);
        if (!webp || webp->size() < 20) return fail("engine", "Could not encode a video frame.", 500);
        const std::string_view wv(reinterpret_cast<const char*>(webp->data()), webp->size());   // byte view
        if (wv.substr(12, 4) != "VP8 ") return fail("engine", "Could not encode a video frame.", 500);
        const std::size_t n = le32(wv, 16);
        if (20 + n > wv.size()) return fail("engine", "Could not encode a video frame.", 500);
        vp8.emplace_back(wv.substr(20, n));
    }
    std::string webm = webm_from_vp8(vp8, w, h, fps);
    std::optional<std::string> wav;
    if (a->wfx && a->wfx->size() >= 16 && !a->pcm.empty() && le16(*a->wfx, 0) == 1) {
        const std::uint16_t ch = le16(*a->wfx, 2);
        const std::uint32_t rate = le32(*a->wfx, 4);
        const std::uint16_t align = le16(*a->wfx, 12);
        const std::uint16_t bits = le16(*a->wfx, 14);
        std::string pcm;
        for (const auto& p : a->pcm) pcm += p;
        if (pcm.size() < 0xffff'0000U) {
            std::string out = "RIFF";
            put_le32(out, static_cast<std::uint32_t>(36 + pcm.size()));
            out += "WAVEfmt ";
            put_le32(out, 16);
            put_le16(out, 1);
            put_le16(out, ch);
            put_le32(out, rate);
            put_le32(out, rate * align);
            put_le16(out, align);
            put_le16(out, bits);
            out += "data";
            put_le32(out, static_cast<std::uint32_t>(pcm.size()));
            out += pcm;
            wav = std::move(out);
        }
    }
    return std::pair{std::move(webm), std::move(wav)};
}

}   // namespace astrala::feat_imagegen

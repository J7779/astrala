// WP-16 feat_devtools: code interpreter, core side. Python reference: astrala/interpreter.py (2026-12-09): profile(),
// _limits(), the watchdog (_rss_mb, _dir_bytes), validate_files(), run(), cleanup(), summary().
#include "astrala/feat_devtools/interpreter.hpp"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#if !ASTRALA_WINDOWS
#include <dirent.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <format>
#include <fstream>
#include <set>
#include <system_error>

#include "astrala/base/text.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "internal.hpp"

namespace astrala::feat_devtools::interpreter {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// What the JavaScript interpreter (JavaScriptCore) reads besides itself and its job folder (2026-12-10, measured with
// a Date / Intl / ICU / typed-array job under sandbox-exec): ICU data and time zones, and the system code it runs
// (system libraries, the frameworks, the dyld shared cache in its cryptex and older locations). Nothing else of
// /System/Library, /Library, /usr/share or /etc (no passwd, no hosts: the interpreter has no network and no users).
constexpr std::string_view kSystemRead[] = {"/usr/lib", "/usr/share/icu", "/usr/share/zoneinfo",
                                            "/System/Library/Frameworks", "/System/Library/PrivateFrameworks",
                                            "/System/Library/dyld", "/System/Cryptexes", "/System/Volumes/Preboot/Cryptexes",
                                            "/private/var/db/dyld", "/private/var/db/timezone"};
constexpr std::string_view kSystemFiles[] = {"/dev/null", "/dev/zero", "/dev/random", "/dev/urandom", "/private/etc/localtime",
                                             "/etc/localtime"};
[[maybe_unused]] constexpr std::string_view kReturnExt[] = {".png", ".jpg", ".jpeg", ".svg", ".gif", ".webp", ".csv", ".tsv", ".json", ".txt",
                                           ".md", ".html"};
constexpr std::pair<std::string_view, std::string_view> kMime[] = {
    {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".svg", "image/svg+xml"}, {".gif", "image/gif"},
    {".webp", "image/webp"}, {".csv", "text/csv"}, {".tsv", "text/tab-separated-values"}, {".json", "application/json"},
    {".txt", "text/plain"}, {".md", "text/markdown"}, {".html", "text/html"}};

std::string q(std::string_view path) {
    std::string out = "\"";
    for (char c : path) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else out += c;
    }
    return out + "\"";
}

std::string dirname(std::string_view p) {   // posixpath.dirname
    const auto i = p.rfind('/');
    if (i == std::string_view::npos) return {};
    std::string head(p.substr(0, i + 1));
    if (head.find_first_not_of('/') != std::string::npos) {
        while (!head.empty() && head.back() == '/') head.pop_back();
    }
    return head;
}

std::string normpath(std::string_view path) {   // posixpath.normpath for absolute paths
    std::vector<std::string> parts;
    for (std::size_t i = 0; i <= path.size();) {
        const auto j = std::min(path.find('/', i), path.size());
        const std::string c(path.substr(i, j - i));
        i = j + 1;
        if (c.empty() || c == ".") continue;
        if (c == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(c);
    }
    std::string out;
    for (const auto& c : parts) out += "/" + c;
    return out.empty() ? "/" : out;
}

std::string abspath(std::string_view p) {
    if (p.starts_with("/")) return normpath(p);
    std::error_code ec;
    return normpath(fs::current_path(ec).string() + "/" + std::string(p));
}

std::set<std::string> ancestors(std::string_view path) {
    std::set<std::string> out;
    std::string p = dirname(abspath(path));
    while (true) {
        out.insert(p);
        const std::string parent = dirname(p);
        if (parent == p) return out;
        p = parent;
    }
}

std::string joined(std::string_view kind, const std::vector<std::string>& paths) {
    std::string out;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (i) out += ' ';
        out += std::format("({} {})", kind, q(paths[i]));
    }
    return out;
}

std::vector<std::string> sorted_set(std::set<std::string> s) { return {s.begin(), s.end()}; }

[[maybe_unused]] std::string format_g(double v) {   // Python f"{v:g}" for the timeouts used here
    if (v == std::floor(v) && std::fabs(v) < 1e15) return std::format("{}", static_cast<std::int64_t>(v));
    return std::format("{}", v);
}

[[maybe_unused]] std::uint64_t dir_bytes(const fs::path& path, std::uint64_t stop_at) {
    std::uint64_t total = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
#if ASTRALA_WINDOWS
        std::error_code sec;
        const auto st = it->symlink_status(sec);
        if (sec || fs::is_directory(st) || !fs::is_regular_file(st)) continue;
        total += static_cast<std::uint64_t>(it->file_size(sec));
#else
        struct stat st {};
        if (::lstat(it->path().c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) continue;
        const auto size = static_cast<std::uint64_t>(st.st_size);
        const auto blocks = static_cast<std::uint64_t>(st.st_blocks) * 512;
        total += blocks ? std::min(size, blocks) : size;
#endif
        if (total > stop_at) return total;
    }
    return total;
}

[[maybe_unused]] std::string mime_of(std::string_view name) {
    const std::string ext = to_lower_ascii(fs::path(name).extension().string());
    for (auto [k, v] : kMime) {
        if (k == ext) return std::string(v);
    }
    return "application/octet-stream";
}

Json refusal(std::string why) {
    return Json::object({{"ok", false}, {"error", std::move(why)}, {"stdout", ""}, {"stderr", ""}, {"files", Json::array()},
                         {"workdir", Json()}});
}

// Sanitizer builds only (never the shipped app): the interpreter program of an ASan / TSan build loads the sanitizer
// runtime from the toolchain; the profile then also lets it read that one file. Empty in a normal build.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
extern "C" void __asan_init();
#define ASTRALA_SANITIZER_SYMBOL __asan_init
#elif __has_feature(thread_sanitizer)
extern "C" void __tsan_init();
#define ASTRALA_SANITIZER_SYMBOL __tsan_init
#endif
#endif
std::string sanitizer_runtime() {
#ifdef ASTRALA_SANITIZER_SYMBOL
    Dl_info info{};
    // dladdr (C API boundary): the address of a function of the sanitizer runtime names the file it was loaded from.
    if (::dladdr(reinterpret_cast<const void*>(&ASTRALA_SANITIZER_SYMBOL), &info) != 0 && info.dli_fname != nullptr) {
        const std::string path(info.dli_fname, ::strnlen(info.dli_fname, 4096));
        if (path.starts_with("/") && path.find("libclang_rt.") != std::string::npos) return path;
    }
#endif
    return {};
}

#if !ASTRALA_WINDOWS
Status write_some(int fd, std::string_view& data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), std::min<std::size_t>(data.size(), 65536));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) return {};
            return fail("io", "closed");
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}
#endif

}   // namespace

// ------------------------------------------------------------------------------------------------ profile

#if ASTRALA_WINDOWS
// Only the macOS sandbox profile uses it; on Windows (no interpreter) the lexical absolute path.
std::string py_realpath(std::string_view path) { return abspath(path); }
#else
std::string py_realpath(std::string_view path) {
    // posixpath._joinrealpath with strict=False.
    std::string result = "/";
    std::vector<std::string> todo;
    {
        const std::string a = abspath(path);
        std::vector<std::string> comps;
        for (std::size_t i = 0; i <= a.size();) {
            const auto j = std::min(a.find('/', i), a.size());
            if (j > i) comps.emplace_back(a.substr(i, j - i));
            i = j + 1;
        }
        todo.assign(comps.rbegin(), comps.rend());
    }
    int links = 0;
    while (!todo.empty()) {
        const std::string c = todo.back();
        todo.pop_back();
        if (c.empty() || c == ".") continue;
        if (c == "..") {
            result = dirname(result);
            if (result.empty()) result = "/";
            continue;
        }
        const std::string next = result == "/" ? "/" + c : result + "/" + c;
        struct stat st {};
        if (::lstat(next.c_str(), &st) != 0 || !S_ISLNK(st.st_mode) || ++links > 40) {
            result = next;
            continue;
        }
        std::array<char, 4096> buf{};
        const ssize_t n = ::readlink(next.c_str(), buf.data(), buf.size());
        if (n <= 0) {
            result = next;
            continue;
        }
        const std::string target(buf.data(), static_cast<std::size_t>(n));
        if (target.starts_with("/")) result = "/";
        std::vector<std::string> comps;
        for (std::size_t i = 0; i <= target.size();) {
            const auto j = std::min(target.find('/', i), target.size());
            if (j > i) comps.emplace_back(target.substr(i, j - i));
            i = j + 1;
        }
        for (auto it = comps.rbegin(); it != comps.rend(); ++it) todo.push_back(*it);
    }
    return result;
}
#endif

std::string profile(std::string_view workdir, const ProfileInputs& in) {
    const std::string home = py_realpath(in.home);
    const std::string work = py_realpath(workdir);
    const std::vector<std::string> exe = sorted_set({py_realpath(in.exe_path), in.exe_path});
    const std::string sanitizer_rt = sanitizer_runtime();   // empty except in a sanitizer build
    std::set<std::string> names;
    if (!sanitizer_rt.empty()) names.merge(ancestors(sanitizer_rt));
    for (const auto& p : exe) names.merge(ancestors(p));
    names.merge(ancestors(work));
    for (const auto& p : std::vector<std::string>(names.begin(), names.end())) {
        const std::string rp = py_realpath(p);
        names.merge(ancestors(rp));
        names.insert(rp);
    }
    const std::vector<std::string> data = sorted_set({in.data_dir, py_realpath(in.data_dir)});
    std::set<std::string> cfg;
    for (const auto& c : {in.config_env, dirname(data[0]) + "/astrala.toml", data[0] + "/astrala.toml"}) {
        if (!c.empty()) cfg.insert(c);
    }
    std::vector<std::string> sys_read(std::begin(kSystemRead), std::end(kSystemRead));
    std::vector<std::string> sys_files(std::begin(kSystemFiles), std::end(kSystemFiles));
    std::vector<std::string> lines = {
        "(version 1)",
        "(deny default)",
        std::format("(allow process-exec {})", joined("literal", exe)),
        "(allow signal (target self))",
        "(allow process-info* (target self))",
        "(allow sysctl-read (sysctl-name-prefix \"hw.\") (sysctl-name-prefix \"machdep.cpu.\") (sysctl-name-prefix \"kern.os\") "
        "(sysctl-name \"kern.version\") (sysctl-name \"kern.argmax\") (sysctl-name \"kern.maxfilesperproc\") "
        "(sysctl-name \"kern.usrstack64\") (sysctl-name \"kern.secure_kernel\") (sysctl-name \"kern.iossupportversion\") "
        "(sysctl-name \"sysctl.proc_native\") (sysctl-name \"sysctl.proc_translated\") (sysctl-name \"vm.pagesize\") "
        "(sysctl-name \"kern.ngroups\") (sysctl-name \"kern.clockrate\") (sysctl-name \"kern.boottime\") "
        "(sysctl-name \"kern.hostname\"))",
        "(allow file-ioctl (literal \"/dev/null\"))",
        std::format("(allow file-read* {} {})", joined("subpath", sys_read), joined("literal", sys_files)),
        "(allow file-read-metadata (literal \"/\") (literal \"/private\") (literal \"/private/etc\") (literal \"/private/var\") "
        "(literal \"/var\") (literal \"/etc\") (literal \"/usr\") (literal \"/System\") (literal \"/dev\"))",
        "(allow file-read* (literal \"/\") (literal \"/dev/dtracehelper\") (literal \"/dev/autofs_nowait\"))",
        std::format("(deny file-read* file-write* (subpath \"/Users\") (subpath {}) (subpath \"/Volumes\") (subpath \"/private/tmp\") "
                    "(subpath \"/private/var/tmp\") (subpath \"/private/var/folders\") (subpath \"/opt\") (subpath \"/Library/Keychains\") "
                    "(subpath \"/private/var/db/mds\") (subpath \"/private/var/root\") (subpath \"/Network\"))",
                    q(home)),
        "(deny file-read* file-write* (regex #\"^/dev/(tty|pty|cu\\.|console|disk|rdisk)\"))",
        std::format("(allow file-read* {} {})", joined("literal", exe), joined("subpath", {work})),
        std::format("(allow file-read-metadata {})", joined("literal", sorted_set(names))),
        std::format("(allow file-write* {} (literal \"/dev/null\"))", joined("subpath", {work})),
        std::format("(deny file-read* file-write* {} {})", joined("subpath", data), joined("literal", sorted_set(cfg))),
        "(deny network*)",
        "(deny process-fork)",
        "(deny signal (target others))",
        "(deny process-info* (target others))",
        "(deny appleevent-send)",
        "(deny mach-lookup)",
    };
    if (!sanitizer_rt.empty()) lines.insert(lines.end() - 6, std::format("(allow file-read* {})", joined("literal", {sanitizer_rt})));
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i) out += '\n';
        out += lines[i];
    }
    return out;
}

Result<Json> validate_files(const Json& files) {
    if (!files.truthy()) return Json::object();
    if (!files.is_object() || files.size() > kMaxInputFiles)
        return fail("invalid", std::format("'files' must map up to {} file names to their text.", kMaxInputFiles), 400);
    std::size_t total = 0;
    for (const auto& [name, text] : files.members()) {
        bool ok = !name.empty() && name.size() <= 100 && std::isalnum(static_cast<unsigned char>(name[0])) &&
                  static_cast<unsigned char>(name[0]) < 0x80 && text.is_string();
        for (char c : name) {
            const auto u = static_cast<unsigned char>(c);
            ok = ok && u < 0x80 && (std::isalnum(u) || c == '.' || c == '_' || c == '-');
        }
        if (!ok)
            return fail("invalid", "File names may use letters, digits, '.', '_' and '-' (no folders); contents must be text.", 400);
        total += text.str().size();
    }
    if (total > kMaxInputBytes) return fail("invalid", "The input files are too large.", 400);
    return files;
}

// ------------------------------------------------------------------------------------------------ run

std::pair<bool, std::string> Interpreter::available() {
#if defined(__APPLE__)
    if (::access(std::string(kSandboxExec).c_str(), X_OK) != 0)
        return {false, "sandbox-exec is missing, so the code interpreter is unavailable."};
    return {true, ""};
#else
    return {false, "The code interpreter needs macOS (sandbox-exec); it is unavailable on this system."};
#endif
}

Interpreter::~Interpreter() { shutdown(); }

void Interpreter::shutdown() {
    std::lock_guard lock(mu_);
    closed_ = true;
#if !ASTRALA_WINDOWS   // Windows never starts a job (available() is false there)
    for (const auto& [id, pgid] : jobs_) {
        if (pgid > 1) (void)::killpg(pgid, SIGKILL);
    }
#endif
}

std::size_t Interpreter::running() const {
    std::lock_guard lock(mu_);
    return jobs_.size();
}

Json Interpreter::run(const Runtime& rt, const Json& code, const Json& files_in, double timeout_in, std::int64_t memory_mb,
                      std::stop_token stop) {
    if (auto [ok, why] = available(); !ok) return refusal(why);
#if ASTRALA_WINDOWS
    (void)rt;
    (void)code;
    (void)files_in;
    (void)timeout_in;
    (void)memory_mb;
    (void)stop;
    return refusal("The code interpreter needs macOS (sandbox-exec); it is unavailable on this system.");
#else
    if (!code.is_string() || trim(code.str()).empty() || utf8_length(code.str()) > kMaxCodeChars)
        return refusal("Give the JavaScript code to run (at most 200 000 characters).");
    auto files = validate_files(files_in);
    if (!files) return refusal(files.error().message);
    const double timeout = std::clamp(timeout_in > 0 ? timeout_in : kDefaultTimeout, 1.0, kMaxTimeout);
    {
        std::lock_guard lock(mu_);
        if (closed_) return refusal("The code interpreter is shutting down.");
    }
    // The job folder: private (0700), fresh, resolved.
    fs::path troot = rt.temp_root;
    if (troot.empty()) {
        const char* t = std::getenv("TMPDIR");
        troot = (t && *t) ? fs::path(t) : fs::path("/tmp");
    }
    std::string templ = (troot / "astrala-js-XXXXXX").string();
    if (::mkdtemp(templ.data()) == nullptr) return refusal("The code interpreter could not create its folder.");
    const std::string workdir = py_realpath(templ);
    (void)::chmod(workdir.c_str(), 0700);
    // Input files are written by the interpreter program itself (inside the sandbox), as Python did.

    ProfileInputs pin;
    const char* home = std::getenv("HOME");
    pin.home = home ? home : "/";
    if (rt.program.empty() || !rt.program.starts_with("/") || ::access(rt.program.c_str(), X_OK) != 0) {
        std::error_code ec;
        fs::remove_all(workdir, ec);
        return refusal("The code interpreter's program is missing.");
    }
    pin.exe_path = rt.program;
    pin.data_dir = rt.data_dir;
    const char* cfg = std::getenv("ASTRALA_CONFIG");
    pin.config_env = cfg ? cfg : "";
    const std::string prof = profile(workdir, pin);

    proc::SpawnOptions so;
    so.argv = {rt.program};
    so.env.set("PATH", "/usr/bin:/bin").set("HOME", workdir).set("TMPDIR", workdir).set("LANG", "en_US.UTF-8");
    // sanitizer build: the sandbox has no symbolizer (atos); without this the runtime warns on stderr at every exit
    if (!sanitizer_runtime().empty()) so.env.set("ASAN_OPTIONS", "symbolize=0").set("TSAN_OPTIONS", "symbolize=0");
    so.cwd = workdir;
    so.in = proc::Stdio::pipe();
    so.out = proc::Stdio::pipe();
    so.err = proc::Stdio::pipe();
    so.group = proc::Group::new_session;
    so.limits.cpu_seconds = static_cast<std::uint64_t>(timeout) + 1;
    so.limits.file_bytes = kMaxFileBytes;
    so.limits.open_files = kOpenFiles;
    so.limits.no_core_dumps = true;
    std::uint64_t job_no = 0;
    {
        std::lock_guard lock(mu_);
        job_no = ++next_;
    }
    const fs::path prof_path = rt.profile_dir / std::format("interp-{}-{}.sb", ::getpid(), job_no);
    // The same sandbox as `prof`, as a policy for other systems (where available() refuses first today: no JavaScriptCore).
    proc::SandboxPolicy policy;
    policy.seatbelt = prof;
    policy.files = proc::SandboxPolicy::Files::listed;
    policy.write = {fs::path(workdir)};
    policy.network = proc::SandboxPolicy::Network::none;
    policy.fork = false;
    auto wrapped = proc::wrap_in_sandbox(std::move(so), policy, prof_path);
    if (!wrapped) {
        std::error_code ec;
        fs::remove_all(workdir, ec);
        return refusal(std::format("The code interpreter could not start: {}", wrapped.error().message));
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto child = proc::Process::spawn(*wrapped);
    if (!child) {
        std::error_code ec;
        fs::remove(prof_path, ec);
        fs::remove_all(workdir, ec);
        return refusal(std::format("The code interpreter could not start: {}", child.error().message));
    }
    {
        std::lock_guard lock(mu_);
        if (closed_) (void)child->signal_group(SIGKILL);
        jobs_[job_no] = child->pgid();
    }
    std::string killed;
    auto kill = [&](std::string_view reason) {
        if (killed.empty()) killed = reason;
        child->kill_tree();
    };

    // `timeout` lets the program arm its own alarm (defence in depth behind the wall clock below).
    const std::string payload = Json::object({{"code", code}, {"files", *files}, {"timeout", timeout}}).dump();
    std::string_view pending = payload;
    proc::UniqueFd in = child->take_stdin(), out = child->take_stdout(), err = child->take_stderr();
    std::string obuf, ebuf;
    const auto deadline = t0 + std::chrono::milliseconds(static_cast<std::int64_t>(timeout * 1000));
    auto next_watch = t0 + kWatchInterval;
    std::array<char, 8192> buf{};
    while (out.valid() || err.valid()) {
        if (stop.stop_requested()) {
            kill("cancelled");
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            kill("timeout");
            break;
        }
        if (now >= next_watch) {
            next_watch = now + kWatchInterval;
            if (auto m = proc::process_memory(child->pid());
                m && m->resident > static_cast<std::uint64_t>(memory_mb) * 1024 * 1024) {
                kill("memory");
                break;
            }
            if (dir_bytes(workdir, rt.workdir_max_bytes) > rt.workdir_max_bytes) {
                kill("disk");   // RLIMIT_FSIZE caps one file; this caps everything the job writes together
                break;
            }
        }
        std::array<pollfd, 3> p{};
        nfds_t n = 0;
        if (out.valid()) p[n++] = {out.get(), POLLIN, 0};
        if (err.valid()) p[n++] = {err.get(), POLLIN, 0};
        if (in.valid() && !pending.empty()) p[n++] = {in.get(), POLLOUT, 0};
        const int rc = ::poll(p.data(), n, static_cast<int>(kWatchInterval.count()));
        if (rc < 0 && errno != EINTR) break;
        bool over = false;
        for (nfds_t i = 0; i < n; ++i) {
            if (p[i].revents == 0) continue;
            if (in.valid() && p[i].fd == in.get()) {
                if (!write_some(in.get(), pending) || pending.empty()) in.reset();
                continue;
            }
            proc::UniqueFd& fd = p[i].fd == out.get() ? out : err;
            std::string& sink = p[i].fd == out.get() ? obuf : ebuf;
            const ssize_t got = ::read(fd.get(), buf.data(), buf.size());
            if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (got <= 0) {
                fd.reset();
                continue;
            }
            if (sink.size() < kMaxOutput) {
                sink.append(buf.data(), std::min(static_cast<std::size_t>(got), kMaxOutput - sink.size()));
            } else {
                over = true;
            }
        }
        if (pending.empty() && in.valid()) in.reset();
        if (over) {
            kill("output");
            break;
        }
    }
    in.reset();
    out.reset();
    err.reset();
    proc::ExitStatus st;
    if (auto w = child->wait_for(killed.empty() ? std::chrono::milliseconds(
                                                      std::max<std::int64_t>(100, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count()))
                                                : 5000ms)) {
        st = *w;
    } else {
        kill("timeout");
        st = child->wait();
    }
    child->kill_tree();   // anything left of the group
    {
        std::lock_guard lock(mu_);
        jobs_.erase(job_no);
    }
    {
        std::error_code ec;
        fs::remove(prof_path, ec);
    }
    const double duration = std::round(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1000) / 1000;

    std::vector<std::string> names;
    if (DIR* d = ::opendir(workdir.c_str())) {
        while (dirent* e = ::readdir(d)) {
            const std::string n(e->d_name, ::strnlen(e->d_name, sizeof(e->d_name)));
            if (n != "." && n != "..") names.push_back(n);
        }
        ::closedir(d);
    }
    std::ranges::sort(names);
    Json produced = Json::array();
    for (const auto& n : names) {
        if (files->contains(n)) continue;
        struct stat sb {};
        const std::string full = workdir + "/" + n;
        if (::lstat(full.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode)) continue;
        const std::string ext = to_lower_ascii(fs::path(n).extension().string());
        if (std::ranges::find(kReturnExt, ext) == std::end(kReturnExt)) continue;
        if (static_cast<std::uint64_t>(sb.st_size) > kMaxReturnBytes || produced.size() >= kMaxReturnFiles) continue;
        produced.push_back(Json::object({{"name", n}, {"path", full}, {"size", static_cast<std::int64_t>(sb.st_size)},
                                         {"mime", mime_of(n)}}));
    }
    const int rc = st.returncode();
    Json error;
    if (killed == "timeout") error = std::format("Stopped: the code ran longer than {} s.", format_g(timeout));
    else if (killed == "memory") error = std::format("Stopped: the code used more than {} MB of memory.", memory_mb);
    else if (killed == "disk") error = std::format("Stopped: the code wrote more than {} MB of files.", rt.workdir_max_bytes / (1024 * 1024));
    else if (killed == "output") error = std::format("Stopped: the code printed more than {} characters.", kMaxOutput);
    else if (rc < 0 && (-rc == SIGXCPU || -rc == SIGKILL)) error = "Stopped: the CPU time limit was reached.";
    if (killed == "cancelled") {
        std::error_code ec;
        fs::remove_all(workdir, ec);
    }
    return Json::object({{"ok", rc == 0 && killed.empty()}, {"exit_code", rc}, {"error", error},
                         {"timed_out", killed == "timeout"}, {"killed", killed.empty() ? Json() : Json(killed)},
                         {"stdout", repair_utf8(obuf)}, {"stderr", repair_utf8(ebuf)}, {"duration", duration},
                         {"files", produced}, {"workdir", killed == "cancelled" ? Json() : Json(workdir)}});
#endif
}

void cleanup(const Json& result) {
    const Json& w = result["workdir"];
    if (!w.is_string() || w.str().empty()) return;
    // Only a job folder this module made (name prefix), never anything else a caller might pass.
    if (!fs::path(w.str()).filename().string().starts_with("astrala-js-")) return;
    std::error_code ec;
    fs::remove_all(w.str(), ec);
}

std::pair<std::string, bool> summary(const Json& result, const std::vector<std::string>& links) {
    std::vector<std::string> parts;
    if (result["error"].truthy()) parts.push_back(result["error"].str());
    auto rstrip = [](std::string s) {
        while (!s.empty() && is_ascii_space(s.back())) s.pop_back();
        return s;
    };
    if (!trim(result["stdout"].str()).empty())
        parts.push_back("[stdout]\n" + detail::last_chars(rstrip(result["stdout"].str()), kSummaryStdout));
    if (!trim(result["stderr"].str()).empty())
        parts.push_back("[stderr]\n" + detail::last_chars(rstrip(result["stderr"].str()), kSummaryStderr));
    if (!links.empty()) {
        std::string l = "[files]";
        for (const auto& x : links) l += "\n" + x;
        parts.push_back(l);
    }
    if (parts.empty()) parts.emplace_back("[no output]");
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) out += "\n\n";
        out += parts[i];
    }
    return {out, !result["ok"].truthy()};
}

}   // namespace astrala::feat_devtools::interpreter

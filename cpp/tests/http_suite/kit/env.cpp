// Test kit: paths, scratch, ports, environment (tests/harness.py free_port / SCRATCH, tests/conftest.py).
#include "kit/env.hpp"

#include "http/tsock.hpp"   // POSIX sockets / Winsock
#include "http/testenv.hpp"   // test_pid

#if ASTRALA_WINDOWS
#include "astrala/proc/guardian.hpp"
#else
#include <unistd.h>
#endif

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "astrala/proc/process.hpp"
#include "kit/runner.hpp"

#if !ASTRALA_WINDOWS
extern char** environ;   // NOLINT: POSIX (the Windows C runtime declares it)
#endif

#ifndef ASTRALA_KIT_ROOT
#error "ASTRALA_KIT_ROOT must be defined by cpp/src/testkit/CMakeLists.txt"
#endif
#ifndef ASTRALA_KIT_BUILD
#define ASTRALA_KIT_BUILD "build"
#endif
#ifndef ASTRALA_KIT_OWNER
#define ASTRALA_KIT_OWNER "kit"
#endif
#ifndef ASTRALA_KIT_SERVER_BIN
#define ASTRALA_KIT_SERVER_BIN ""
#endif

namespace astrala::kit {

namespace {

constexpr std::size_t kMaxReadFile = 256u * 1024u * 1024u;   // read_file refuses larger files

bool safe_component(std::string_view s) {
    if (s.empty() || s.size() > 120 || s == "." || s == "..") return false;
    for (char c : s)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.')) return false;
    return true;
}

class Fd {
public:
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() {
        if (fd_ >= 0) tsock::close(fd_);
    }
    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    int fd_;
};

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

// Binding at the C API boundary: sockaddr_in is passed as sockaddr (POSIX).
bool try_bind(std::uint16_t port, std::uint16_t* got) {
    Fd s(tsock::socket(AF_INET, SOCK_STREAM, 0));
    if (s.get() < 0) return false;
    sockaddr_in a = loopback(port);
    if (tsock::bind(s.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) return false;
    tsock::socklen_type len = sizeof a;
    if (tsock::getsockname(s.get(), reinterpret_cast<sockaddr*>(&a), &len) != 0) return false;
    *got = ntohs(a.sin_port);
    return true;
}

std::optional<std::pair<std::uint16_t, std::uint16_t>> port_range() {
    auto v = getenv_str("ASTRALA_KIT_PORTS");
    if (!v || v->empty()) return std::nullopt;
    const auto dash = v->find('-');
    if (dash == std::string::npos) return std::nullopt;
    unsigned lo = 0, hi = 0;
    const std::string a = v->substr(0, dash), b = v->substr(dash + 1);
    if (std::from_chars(a.data(), a.data() + a.size(), lo).ec != std::errc() ||
        std::from_chars(b.data(), b.data() + b.size(), hi).ec != std::errc() || lo == 0 || hi > 65535 || lo > hi)
        throw std::runtime_error("ASTRALA_KIT_PORTS must look like 19800-19899");
    return std::pair{static_cast<std::uint16_t>(lo), static_cast<std::uint16_t>(hi)};
}

}   // namespace

const stdfs::path& repo_root() {
    static const stdfs::path root = stdfs::weakly_canonical(stdfs::path(ASTRALA_KIT_ROOT));
    return root;
}

const stdfs::path& scratch_owner_dir() {
    static const stdfs::path dir = [] {
        std::string owner = getenv_str("ASTRALA_KIT_OWNER").value_or(ASTRALA_KIT_OWNER);
        if (!safe_component(owner)) throw std::runtime_error("ASTRALA_KIT_OWNER must be a plain folder name");
        stdfs::path d = repo_root() / ".test-data" / owner;
        stdfs::create_directories(d);
        return d;
    }();
    return dir;
}

stdfs::path run_dir(std::string_view name, bool fresh) {
    if (!safe_component(name)) throw std::runtime_error(std::format("bad scratch run name: {}", name));
    stdfs::path d = scratch_owner_dir() / std::format("{}-{}", ASTRALA_KIT_BUILD, name);
    if (d.filename() == "data" || d == repo_root() / "data") throw std::runtime_error("refusing the real data folder");
    std::error_code ec;
    if (fresh) stdfs::remove_all(d, ec);
    stdfs::create_directories(d);
    return d;
}

stdfs::path tmp_path() {
    static std::atomic<unsigned> counter{0};
    std::string test(current_test_name());
    for (char& c : test)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) c = '_';
    if (test.empty()) test = "anon";
    if (test.size() > 80) test.resize(80);
    stdfs::path d = scratch_owner_dir() / std::format("{}-tmp", ASTRALA_KIT_BUILD) /
                    std::format("{}-{}-{}", test, test_pid(), counter.fetch_add(1));
    std::error_code ec;
    stdfs::remove_all(d, ec);
    stdfs::create_directories(d);
    return d;
}

std::string server_bin() {
    if (auto v = getenv_str("ASTRALA_SERVER_BIN"); v && !v->empty()) return *v;
    return ASTRALA_KIT_SERVER_BIN;
}

namespace {
// True when static/index.html is in the server executable's folder or a folder above it (how the server finds its root).
bool server_has_root() {
    const std::string bin = server_bin();
    if (bin.empty()) return true;
    std::error_code ec;
    for (stdfs::path dir = stdfs::absolute(bin, ec).parent_path(); !dir.empty(); dir = dir.parent_path()) {
        if (stdfs::is_regular_file(dir / "static" / "index.html", ec)) return true;
        if (dir == dir.root_path()) break;
    }
    return false;
}
}   // namespace

std::uint16_t free_port() {
    static std::mutex mu;
    static std::set<std::uint16_t> handed;   // guarded by mu: ports this process already gave out
    std::scoped_lock lock(mu);
    if (auto range = port_range()) {
        for (unsigned p = range->first; p <= range->second; ++p) {
            const auto port = static_cast<std::uint16_t>(p);
            std::uint16_t got = 0;
            if (handed.contains(port) || port_open(port) || !try_bind(port, &got)) continue;
            handed.insert(port);
            return port;
        }
        throw std::runtime_error("no free port left in ASTRALA_KIT_PORTS");
    }
    for (int i = 0; i < 64; ++i) {
        std::uint16_t got = 0;
        if (!try_bind(0, &got)) continue;
        if (handed.insert(got).second) return got;
    }
    throw std::runtime_error("could not find a free port");
}

bool port_open(std::uint16_t port) {
    Fd s(tsock::socket(AF_INET, SOCK_STREAM, 0));
    if (s.get() < 0) return false;
    sockaddr_in a = loopback(port);
    return tsock::connect(s.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0;
}

std::optional<std::string> getenv_str(std::string_view name) {
    const std::string n(name);
    const char* v = std::getenv(n.c_str());
    if (v == nullptr) return std::nullopt;
    return std::string(v, std::strlen(v));
}

std::vector<std::pair<std::string, std::string>> environ_pairs() {
    std::vector<std::pair<std::string, std::string>> out;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view kv(*e, std::strlen(*e));
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        out.emplace_back(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1)));
    }
    return out;
}

std::string read_file(const stdfs::path& p) {
    std::error_code ec;
    const auto size = stdfs::file_size(p, ec);
    if (ec) throw std::runtime_error(std::format("cannot read {}: {}", p.string(), ec.message()));
    if (size > kMaxReadFile) throw std::runtime_error(std::format("{} is too large for read_file", p.string()));
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error(std::format("cannot open {}", p.string()));
    std::ostringstream ss;
    ss << in.rdbuf();
    return std::move(ss).str();
}

void write_file(const stdfs::path& p, std::string_view content) {
    if (p.has_parent_path()) stdfs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error(std::format("cannot write {}", p.string()));
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out) throw std::runtime_error(std::format("cannot write {}", p.string()));
}

bool path_exists(const stdfs::path& p) {
    std::error_code ec;
    return stdfs::exists(p, ec);
}

void sleep_s(double seconds) {
    if (seconds > 0) std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

double wall_s() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

CommandResult run_command(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& env,
                          const stdfs::path& cwd, std::string_view input, std::chrono::milliseconds timeout) {
    if (argv.empty()) throw std::runtime_error("run_command: empty argv");
    require_scratch_data(argv, env);
    proc::SpawnOptions o;
    o.argv = argv;
    o.lookup = stdfs::path(argv[0]).has_parent_path() ? proc::Lookup::absolute_only : proc::Lookup::path_lookup;
    for (const auto& [k, v] : env) o.env.set(k, v);
    o.cwd = cwd;
    proc::CaptureLimits lim;
    lim.timeout = timeout;
    lim.head_bytes = 4u * 1024u * 1024u;
    lim.tail_bytes = 1024u * 1024u;
    lim.stdin_data = std::string(input);
    auto r = proc::run_capture(std::move(o), lim);
    if (!r) throw std::runtime_error(std::format("run_command {}: {}", argv[0], r.error().message));
    CommandResult out;
    out.returncode = r->status.returncode();
    out.output = r->head + r->tail;
    out.timed_out = r->timed_out;
    return out;
}

std::vector<std::pair<std::string, std::string>> harness_env(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::vector<std::pair<std::string, std::string>> env;
    for (auto& [k, v] : environ_pairs())
        if (!k.starts_with("ASTRALA_") && !k.starts_with("ORRERY_")) env.emplace_back(std::move(k), std::move(v));
    // The server finds its program files (static/) by walking up from its executable. A build folder outside the
    // repo (the Linux Docker build) has none above it, so the repo is named as the root; a build inside the repo
    // (the usual macOS one) finds it by itself and gets no extra variable.
    if (!server_has_root()) env_set(env, "ASTRALA_ROOT", repo_root().string());
    for (const auto& [k, v] : extra) env_set(env, k, v);
    return env;
}

void env_set(std::vector<std::pair<std::string, std::string>>& env, std::string_view name, std::string_view value) {
    for (auto& [k, v] : env)
        if (k == name) {
            v = std::string(value);
            return;
        }
    env.emplace_back(std::string(name), std::string(value));
}

std::string url_quote(std::string_view s, bool plus_for_space) {
    static constexpr std::string_view hex = "0123456789ABCDEF";
    std::string out;
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(ch);
        } else if (c == ' ' && plus_for_space) {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15u]);
        }
    }
    return out;
}

std::string url_unquote(std::string_view s, bool plus_is_space) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+' && plus_is_space) {
            out.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size() && val(s[i + 1]) >= 0 && val(s[i + 2]) >= 0) {
            out.push_back(static_cast<char>(val(s[i + 1]) * 16 + val(s[i + 2])));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string random_hex(std::size_t bytes) {
    static std::mutex mu;
    static std::random_device rd;   // guarded by mu
    static constexpr std::string_view hex = "0123456789abcdef";
    std::string out;
    std::scoped_lock lock(mu);
    for (std::size_t i = 0; i < bytes; ++i) {
        const auto b = rd() & 0xffu;
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 15u]);
    }
    return out;
}

}   // namespace astrala::kit

namespace astrala::kit {
#ifndef ASTRALA_KIT_TOOLS
#define ASTRALA_KIT_TOOLS ""
#endif
#ifndef ASTRALA_KIT_FIXTURES
#define ASTRALA_KIT_FIXTURES ""
#endif
#if ASTRALA_WINDOWS
std::string tool_path(std::string_view name) { return std::format("{}/astrala-{}.exe", ASTRALA_KIT_TOOLS, name); }
#else
std::string tool_path(std::string_view name) { return std::format("{}/astrala-{}", ASTRALA_KIT_TOOLS, name); }
#endif
stdfs::path kit_fixture(std::string_view name) { return stdfs::path(ASTRALA_KIT_FIXTURES) / name; }
}   // namespace astrala::kit

namespace astrala::kit {
bool real_models_allowed() {
    auto on = [](const char* name) {
        const auto v = getenv_str(name);
        return v && !v->empty() && *v != "0";
    };
    const auto off = getenv_str("ASTRALA_TEST_OFFLINE");
    return (on("ASTRALA_KIT_REAL_MODEL") || on("ASTRALA_REAL_MODEL")) && !(off && *off == "1");
}
void require_real_model(std::string_view what) {
    if (!real_models_allowed()) skip(std::format("{} needs a real model (ASTRALA_KIT_REAL_MODEL is not set)", what));
}
}   // namespace astrala::kit

namespace astrala::kit {
SplitResult run_command_split(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& env,
                              const stdfs::path& cwd, std::string_view input, std::chrono::milliseconds timeout) {
    if (argv.empty()) throw std::runtime_error("run_command_split: empty argv");
    const auto err_file = tmp_path() / std::format("stderr-{}.txt", random_hex(6));
#if ASTRALA_WINDOWS
    // Each stream has a scratch file of its own; no shell is involved.
    require_scratch_data(argv, env);
    const auto in_file = tmp_path() / std::format("stdin-{}.txt", random_hex(6));
    const auto out_file = tmp_path() / std::format("stdout-{}.txt", random_hex(6));
    std::ofstream(in_file, std::ios::binary) << input;
    proc::SpawnOptions o;
    o.argv = argv;
    o.lookup = stdfs::path(argv[0]).is_absolute() ? proc::Lookup::absolute_only : proc::Lookup::path_lookup;
    for (const auto& [k, v] : env) o.env.set(k, v);
    o.cwd = cwd;
    o.in = proc::Stdio::file(in_file);
    o.out = proc::Stdio::file(out_file);
    o.err = proc::Stdio::file(err_file);
    SplitResult out;
    {
        auto p = proc::Process::spawn(o);
        if (!p) throw std::runtime_error(std::format("run_command_split {}: {}", argv[0], p.error().message));
        auto st = p->wait_for(timeout);
        out.timed_out = !st.has_value();
        out.returncode = (st ? *st : p->stop()).returncode();
    }
    out.out = path_exists(out_file) ? read_file(out_file) : std::string();
    out.err = path_exists(err_file) ? read_file(err_file) : std::string();
    std::error_code rm;
    stdfs::remove(in_file, rm);
    stdfs::remove(out_file, rm);
#else
    // run_capture merges the two streams, so stderr goes to a scratch file: /bin/sh only redirects and execs the
    // program; every argument stays a separate argv entry ("$0" "$@"), nothing is parsed by the shell.
    std::vector<std::string> sh{"/bin/sh", "-c", "f=\"$ASTRALA_KIT_STDERR\"; unset ASTRALA_KIT_STDERR; exec \"$0\" \"$@\" 2>\"$f\""};
    sh.insert(sh.end(), argv.begin(), argv.end());
    auto e = env;
    env_set(e, "ASTRALA_KIT_STDERR", err_file.string());
    auto r = run_command(sh, e, cwd, input, timeout);
    SplitResult out{r.returncode, std::move(r.output), path_exists(err_file) ? read_file(err_file) : std::string(), r.timed_out};
#endif
    std::error_code ec;
    stdfs::remove(err_file, ec);
    return out;
}
}   // namespace astrala::kit

namespace astrala::kit {

void require_scratch_data(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& env) {
    if (argv.empty()) return;
    const std::string bin = server_bin();
    const bool is_server = stdfs::path(argv[0]).stem() == "astrala-server" || (!bin.empty() && argv[0] == bin);
    if (!is_server) return;
    for (const auto& [k, v] : env) {
        if (k != "ASTRALA_DATA") continue;
        const auto data = stdfs::weakly_canonical(stdfs::absolute(v));
        const auto scratch = stdfs::weakly_canonical(repo_root() / ".test-data");
        const auto rel = data.lexically_relative(scratch);
        if (!v.empty() && !rel.empty() && *rel.begin() != ".." && rel != ".") return;
        throw std::runtime_error(std::format("refusing to start astrala-server: ASTRALA_DATA={} is not under {}", v, scratch.string()));
    }
    throw std::runtime_error("refusing to start astrala-server without ASTRALA_DATA (the default is the owner's real data folder)");
}

}   // namespace astrala::kit

#if ASTRALA_MACOS
#include <mach-o/dyld.h>
#endif

namespace astrala::kit {

std::string self_executable() {
#if ASTRALA_WINDOWS
    auto exe = astrala::proc::current_executable();
    if (!exe) return {};
    const auto u8 = exe->u8string();
    return std::string(u8.begin(), u8.end());
#elif ASTRALA_MACOS
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    buf.resize(std::strlen(buf.c_str()));
    return buf;
#else
    std::error_code ec;
    auto p = stdfs::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : p.string();
#endif
}

}   // namespace astrala::kit

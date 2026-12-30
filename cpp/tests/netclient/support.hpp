// Test support for netclient: a fake DNS, a raw-socket loopback HTTP server, a child-process runner.
#pragma once

#include "http/tsock.hpp"   // POSIX sockets / Winsock

#if ASTRALA_WINDOWS
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"

#if !ASTRALA_WINDOWS
extern "C" char** environ;
#endif

namespace nt {

using namespace astrala::netclient;
using namespace std::chrono_literals;

// Flags for ::send on test sockets: MSG_NOSIGNAL where SO_NOSIGPIPE does not exist (Linux); the macOS sockets carry the
// SO_NOSIGPIPE option instead.
inline constexpr int kSendFlags = tsock::kNoSignal;

inline constexpr const char* kPublicV4 = "93.184.216.34";
inline constexpr const char* kPublicV6 = "2606:2800:220:1:248:1893:25c8:1946";

inline std::filesystem::path scratch(const std::string& name) {
    auto p = std::filesystem::path(ASTRALA_REPO_ROOT) / ".test-data" / "cpp-netclient" / name;
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

// DNS table; records every lookup. A name can answer differently on later calls (rebinding).
class FakeResolver final : public Resolver {
public:
    std::map<std::string, std::vector<std::vector<std::string>>> table;   // name -> answers per call (last repeats)
    std::chrono::milliseconds delay{0};

    void set(const std::string& name, std::vector<std::string> answer) { table[name] = {std::move(answer)}; }
    std::vector<std::string> seen() {
        const std::scoped_lock l(m_);
        return seen_;
    }
    astrala::Result<std::vector<IpAddress>> resolve(std::string_view host, std::uint16_t, const ResolveContext& ctx) override {
        std::size_t n = 0;
        {
            const std::scoped_lock l(m_);
            seen_.emplace_back(host);
            n = calls_[std::string(host)]++;
        }
        if (delay.count() > 0) {
            const auto until = std::chrono::steady_clock::now() + delay;
            while (std::chrono::steady_clock::now() < until) {
                if (ctx.stop.stop_requested()) return astrala::fail("cancelled", "cancelled");
                if (std::chrono::steady_clock::now() > ctx.deadline) return astrala::fail("timeout", "timeout");
                std::this_thread::sleep_for(2ms);
            }
        }
        const auto it = table.find(std::string(host));
        if (it == table.end()) return astrala::fail("unresolved", "NXDOMAIN");
        const auto& answers = it->second[std::min(n, it->second.size() - 1)];
        std::vector<IpAddress> out;
        for (const auto& a : answers) out.push_back(*parse_ip(a));
        return out;
    }

private:
    std::mutex m_;
    std::vector<std::string> seen_;
    std::map<std::string, std::size_t> calls_;
};

// RAII file descriptor.
class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept {
        if (this != &o) {
            reset();
            fd_ = std::exchange(o.fd_, -1);
        }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }
    void reset() {
        if (fd_ >= 0) tsock::close(fd_);
        fd_ = -1;
    }
    [[nodiscard]] int get() const { return fd_; }

private:
    int fd_ = -1;
};

// One accepted connection of the raw server.
class Conn {
public:
    explicit Conn(Fd fd, std::stop_token stop) : fd_(std::move(fd)), stop_(std::move(stop)) {}
    // Reads until the end of the request head (and a Content-Length body); empty on EOF/timeout.
    std::string read_request(std::chrono::milliseconds timeout = 5000ms) {
        std::string data;
        const auto until = std::chrono::steady_clock::now() + timeout;
        std::size_t need = std::string::npos;
        while (std::chrono::steady_clock::now() < until && !stop_.stop_requested()) {
            if (need == std::string::npos) {
                const auto end = data.find("\r\n\r\n");
                if (end != std::string::npos) {
                    need = end + 4;
                    const auto cl = lower(data.substr(0, end)).find("\r\ncontent-length:");
                    if (cl != std::string::npos) need += std::stoul(data.substr(cl + 17, data.find("\r\n", cl + 2) - cl - 17));
                    else if (lower(data.substr(0, end)).find("transfer-encoding: chunked") != std::string::npos) {
                        need = std::string::npos - 1;   // read until 0-chunk
                    }
                }
            }
            if (need == std::string::npos - 1 && data.find("\r\n0\r\n\r\n") != std::string::npos) return data;
            if (need != std::string::npos && need != std::string::npos - 1 && data.size() >= need) return data;
            tsock::PollFd p{fd_.get(), POLLIN, 0};
            if (tsock::poll(&p, 1, 20) <= 0) continue;
            char buf[16384];
            const auto n = tsock::recv(fd_.get(), buf, sizeof buf, 0);
            if (n <= 0) return data;
            data.append(buf, static_cast<std::size_t>(n));
        }
        return data;
    }
    bool send(std::string_view s) {
        while (!s.empty()) {
            const auto n = tsock::send(fd_.get(), s.data(), s.size(), kSendFlags);
            if (n <= 0) return false;
            s.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }
    // Sleeps in small steps; false when the server stops or the peer went away.
    bool pause(std::chrono::milliseconds d) {
        const auto until = std::chrono::steady_clock::now() + d;
        while (std::chrono::steady_clock::now() < until) {
            if (stop_.stop_requested()) return false;
            tsock::PollFd p{fd_.get(), POLLIN, 0};
            if (tsock::poll(&p, 1, 10) > 0) {
                char c;
                if (tsock::recv(fd_.get(), &c, 1, MSG_PEEK) <= 0) return false;
            }
        }
        return true;
    }
    void close() { fd_.reset(); }
    static std::string lower(std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

private:
    Fd fd_;
    std::stop_token stop_;
};

// A loopback raw-socket HTTP server: the handler gets every connection on its own thread.
class RawServer {
public:
    using Handler = std::function<void(Conn&)>;
    RawServer(std::uint16_t port, Handler handler, bool v6 = false) : handler_(std::move(handler)) {
        listen_ = Fd(tsock::socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0));
        const int one = 1;
#if ASTRALA_WINDOWS
        tsock::setsockopt(listen_.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
        ::setsockopt(listen_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
        int rc = -1;
        if (v6) {
            sockaddr_in6 a{};
            a.sin6_family = AF_INET6;
            a.sin6_port = htons(port);
            a.sin6_addr = in6addr_loopback;
            rc = tsock::bind(listen_.get(), reinterpret_cast<sockaddr*>(&a), sizeof a);
        } else {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            rc = tsock::bind(listen_.get(), reinterpret_cast<sockaddr*>(&a), sizeof a);
        }
        if (rc != 0 || tsock::listen(listen_.get(), 64) != 0) throw std::runtime_error("bind failed on port " + std::to_string(port));
        port_ = port;
        acceptor_ = std::jthread([this](std::stop_token st) { accept_loop(st); });
    }
    ~RawServer() {
        acceptor_.request_stop();
        acceptor_.join();
        const std::scoped_lock l(m_);
        for (auto& w : workers_) w.request_stop();
        workers_.clear();   // joins
    }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] int connections() const { return connections_.load(); }

private:
    void accept_loop(std::stop_token st) {
        while (!st.stop_requested()) {
            tsock::PollFd p{listen_.get(), POLLIN, 0};
            if (tsock::poll(&p, 1, 20) <= 0) continue;
            Fd c(tsock::accept(listen_.get(), nullptr, nullptr));
            if (c.get() < 0) continue;
#if ASTRALA_MACOS
            const int one = 1;
            ::setsockopt(c.get(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            ++connections_;
            const std::scoped_lock l(m_);
            workers_.emplace_back([this, fd = std::move(c)](std::stop_token ws) mutable {
                Conn conn(std::move(fd), ws);
                handler_(conn);
            });
        }
    }
    Handler handler_;
    Fd listen_;
    std::uint16_t port_ = 0;
    std::atomic<int> connections_{0};
    std::mutex m_;
    std::vector<std::jthread> workers_;   // guarded by m_
    std::jthread acceptor_;
};

// Parses the request line and headers from a raw request.
struct SeenRequest {
    std::string method, target, raw;
    std::map<std::string, std::string> headers;   // lower-case names
    std::string body;
};
inline SeenRequest parse_request(const std::string& raw) {
    SeenRequest r;
    r.raw = raw;
    const auto end = raw.find("\r\n\r\n");
    const std::string head = raw.substr(0, end);
    r.body = end == std::string::npos ? "" : raw.substr(end + 4);
    std::size_t pos = head.find("\r\n");
    const std::string line = head.substr(0, pos);
    const auto s1 = line.find(' ');
    const auto s2 = line.find(' ', s1 + 1);
    r.method = line.substr(0, s1);
    r.target = line.substr(s1 + 1, s2 - s1 - 1);
    while (pos != std::string::npos && pos < head.size()) {
        const auto next = head.find("\r\n", pos + 2);
        const std::string h = head.substr(pos + 2, next == std::string::npos ? std::string::npos : next - pos - 2);
        const auto c = h.find(':');
        if (c != std::string::npos) {
            std::string v = h.substr(c + 1);
            while (!v.empty() && v.front() == ' ') v.erase(0, 1);
            r.headers[Conn::lower(h.substr(0, c))] = v;
        }
        pos = next;
    }
    return r;
}

// Records requests; answers by a function of the parsed request.
class Recorder {
public:
    std::function<std::string(const SeenRequest&)> respond;
    std::vector<SeenRequest> all() {
        const std::scoped_lock l(m_);
        return seen_;
    }
    void add(SeenRequest r) {
        const std::scoped_lock l(m_);
        seen_.push_back(std::move(r));
    }
    RawServer::Handler handler() {
        return [this](Conn& c) {
            while (true) {
                auto raw = c.read_request();
                if (raw.empty()) return;
                auto req = parse_request(raw);
                add(req);
                if (!c.send(respond(req))) return;
                if (req.headers.contains("connection") && req.headers["connection"] == "close") return;
            }
        };
    }

private:
    std::mutex m_;
    std::vector<SeenRequest> seen_;
};

inline std::string http_response(int status, const std::vector<std::pair<std::string, std::string>>& headers, const std::string& body,
                                 bool content_length = true) {
    std::string out = "HTTP/1.1 " + std::to_string(status) + " X\r\n";
    for (const auto& [k, v] : headers) out += k + ": " + v + "\r\n";
    if (content_length) out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "\r\n" + body;
    return out;
}

// Seam: every checked address goes to this loopback port; records the (address, port) pairs asked for.
struct Seam {
    std::uint16_t port;
    std::shared_ptr<std::vector<std::pair<std::string, std::uint16_t>>> asked = std::make_shared<std::vector<std::pair<std::string, std::uint16_t>>>();
    std::shared_ptr<std::mutex> m = std::make_shared<std::mutex>();
    TestSeam seam() const {
        TestSeam s;
        auto a = asked;
        auto mm = m;
        const auto p = port;
        s.connect_override = [a, mm, p](const IpAddress& ip, std::uint16_t port) -> std::optional<Endpoint> {
            const std::scoped_lock l(*mm);
            a->emplace_back(ip.to_string(), port);
            return Endpoint{*parse_ip("127.0.0.1"), p};
        };
        return s;
    }
};

// Children get only the descriptors the file actions set up (0, 1, 2): POSIX_SPAWN_CLOEXEC_DEFAULT on macOS, closefrom(3)
// elsewhere.
#if ASTRALA_WINDOWS
// Windows: child processes through the proc library (CreateProcessW, explicit environment, only the std handles
// inherited, no shell).
struct RunResult {
    int status = -1;
    std::string out;
};
inline astrala::proc::Environment test_child_env(const std::vector<std::string>& extra_env) {
    auto env = astrala::proc::Environment::scrubbed_parent();
    for (const auto& e : extra_env) {
        const auto eq = e.find('=');
        if (eq != std::string::npos) env.set(e.substr(0, eq), e.substr(eq + 1));
    }
    return env;
}
inline RunResult run_program(const std::vector<std::string>& argv, const std::vector<std::string>& extra_env = {}) {
    astrala::proc::SpawnOptions o;
    o.argv = argv;
    o.env = test_child_env(extra_env);
    o.err = astrala::proc::Stdio::inherit();
    auto child = astrala::proc::Process::spawn([&] {
        auto x = o;
        x.out = astrala::proc::Stdio::pipe();
        return x;
    }());
    RunResult r;
    if (!child) return r;
    auto out = child->take_stdout();
    std::array<char, 8192> buf{};
    while (true) {
        auto ready = astrala::proc::wait_readable(out.get(), std::chrono::seconds(60));
        if (!ready || !*ready) break;
        auto n = astrala::proc::read_some(out.get(), std::span<char>(buf));
        if (!n) break;
        if (!n->has_value()) continue;   // nothing yet
        if (**n == 0) break;               // end of stream
        r.out.append(buf.data(), **n);
    }
    const auto st = child->wait();
    r.status = st.exited ? st.code : -1;
    return r;
}

class Child {
public:
    explicit Child(const std::vector<std::string>& argv) {
        astrala::proc::SpawnOptions o;
        o.argv = argv;
        o.env = test_child_env({});
        o.err = astrala::proc::Stdio::inherit();
        if (auto p = astrala::proc::Process::spawn(o)) proc_.emplace(std::move(*p));
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() { kill(); }
    void kill() {
        if (proc_) (void)proc_->stop(std::chrono::milliseconds(0));
        proc_.reset();
    }
    [[nodiscard]] bool ok() const { return proc_.has_value(); }

private:
    std::optional<astrala::proc::Process> proc_;
};
#else
inline void spawn_only_std_fds(posix_spawn_file_actions_t* fa, posix_spawnattr_t* attr) {
#if ASTRALA_MACOS
    posix_spawn_file_actions_addinherit_np(fa, 2);
    posix_spawnattr_setflags(attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#else
    (void)attr;
    posix_spawn_file_actions_addclosefrom_np(fa, 3);
#endif
}

// Runs a program with an argument vector (no shell); returns exit status and stdout.
struct RunResult {
    int status = -1;
    std::string out;
};
inline RunResult run_program(const std::vector<std::string>& argv, const std::vector<std::string>& extra_env = {}) {
    int pipefd[2];
    if (::pipe(pipefd) != 0) return {};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pipefd[1], 1);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    spawn_only_std_fds(&fa, &attr);   // no other descriptor leaks into the child
    std::vector<std::string> owned(argv);
    std::vector<char*> args;
    for (auto& a : owned) args.push_back(a.data());
    args.push_back(nullptr);
    std::vector<std::string> envs;
    for (char** e = environ; *e != nullptr; ++e) envs.emplace_back(*e);
    for (const auto& e : extra_env) envs.push_back(e);
    std::vector<char*> envp;
    for (auto& e : envs) envp.push_back(e.data());
    envp.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, args[0], &fa, &attr, args.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    ::close(pipefd[1]);
    RunResult r;
    if (rc != 0) {
        ::close(pipefd[0]);
        return r;
    }
    char buf[8192];
    while (true) {
        const auto n = ::read(pipefd[0], buf, sizeof buf);
        if (n <= 0) break;
        r.out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int st = 0;
    ::waitpid(pid, &st, 0);
    r.status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return r;
}

// A child process started with an argument vector, killed (SIGKILL) on destruction.
class Child {
public:
    explicit Child(const std::vector<std::string>& argv) {
        std::vector<std::string> owned(argv);
        std::vector<char*> args;
        for (auto& a : owned) args.push_back(a.data());
        args.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        spawn_only_std_fds(&fa, &attr);
        if (posix_spawn(&pid_, args[0], &fa, &attr, args.data(), environ) != 0) pid_ = 0;
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&attr);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() { kill(); }
    void kill() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int st = 0;
            ::waitpid(pid_, &st, 0);
            pid_ = 0;
        }
    }
    [[nodiscard]] bool ok() const { return pid_ > 0; }

private:
    pid_t pid_ = 0;
};

#endif

// Waits until something accepts connections on 127.0.0.1:port.
inline bool wait_port(std::uint16_t port, std::chrono::milliseconds timeout = 10000ms) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < until) {
        Fd s(tsock::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (tsock::connect(s.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) return true;
        std::this_thread::sleep_for(50ms);
    }
    return false;
}

// The fake servers of these tests (fake_hub.cpp, tls_server.cpp), built next to the test binary.
// (Other suites include this header without them.)
#if ASTRALA_WINDOWS
// Windows: programs next to the test binary (the build paths are not Windows paths where the tests run).
inline std::string beside_test(const char* name) {
    auto exe = astrala::proc::current_executable();
    if (!exe) return name;
    const auto u8 = (exe->parent_path() / name).u8string();
    return std::string(u8.begin(), u8.end());
}
#endif
#ifdef ASTRALA_NC_FAKE_HUB
#if ASTRALA_WINDOWS
inline std::string fake_hub_program() { return beside_test("astrala-test-netclient-hub.exe"); }
inline std::string tls_server_program() {   // "" when the build has no tls library
    if (std::string_view(ASTRALA_NC_TLS_SERVER).empty()) return {};
    const std::string beside = beside_test("astrala-test-tls-server.exe");
    return std::filesystem::exists(beside) ? beside : std::string(ASTRALA_NC_TLS_SERVER);   // the build may put it elsewhere
}
#else
inline std::string fake_hub_program() { return ASTRALA_NC_FAKE_HUB; }
inline std::string tls_server_program() { return ASTRALA_NC_TLS_SERVER; }   // "" when the build has no tls library
#endif
#endif
// Goldens made once by Python's huggingface_hub (see docs/status/cleanup2.md).
inline std::string fixtures_dir() { return std::string(ASTRALA_REPO_ROOT) + "/cpp/tests/netclient/fixtures"; }
inline std::string tests_dir() { return std::string(ASTRALA_REPO_ROOT) + "/cpp/tests/netclient"; }

}   // namespace nt

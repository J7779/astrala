// UI test kit implementation. Python reference: tests/harness.py, tests/ui_common.py, tests/fake_openai_server.py.
#include "uikit.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <span>
#include <sstream>

#include "astrala/base/encoding.hpp"

extern char** environ;

namespace uikit {

namespace {

constexpr std::size_t kMaxReply = 64U * 1024U * 1024U;
constexpr std::size_t kMaxFrame = 64U * 1024U * 1024U;
constexpr std::size_t kMaxRequest = 4U * 1024U * 1024U;

// A socket / fd owned by this scope.
class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept { if (this != &o) { reset(); fd_ = std::exchange(o.fd_, -1); } return *this; }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }
    void reset() noexcept { if (fd_ >= 0) ::close(fd_); fd_ = -1; }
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

const sockaddr* as_sa(const sockaddr_in& a) { return static_cast<const sockaddr*>(static_cast<const void*>(&a)); }

bool write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string dechunk(std::string_view body) {
    std::string out;
    while (!body.empty()) {
        const auto eol = body.find("\r\n");
        if (eol == std::string_view::npos) break;
        std::size_t n = 0;
        const auto hex = body.substr(0, eol);
        const auto [p, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), n, 16);
        if (ec != std::errc() || n == 0 || n > body.size() - eol - 2) break;
        out.append(body.substr(eol + 2, n));
        body.remove_prefix(std::min(body.size(), eol + 2 + n + 2));
    }
    return out;
}

std::string env_or(const char* name, std::string_view fallback) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? std::string(v) : std::string(fallback);
}

std::string browser_path() {
    return env_or("ASTRALA_BROWSER", "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome");
}

// Duplicate fd onto a number >= 10 so posix_spawn's dup2 never maps an fd onto itself.
int high_dup(int fd) { return ::fcntl(fd, F_DUPFD_CLOEXEC, 10); }

}   // namespace

std::string js(std::string_view s) { return Json(s).dump(); }

bool environment_ready(std::string& why) {
    if (::access(browser_path().c_str(), X_OK) != 0) { why = "no browser at " + browser_path(); return false; }
    if (::access(server_binary().c_str(), X_OK) != 0) { why = "no server binary at " + server_binary(); return false; }
    return true;
}

// ------------------------------------------------------------------------------------------------ scratch data

fs::path scratch_root() { return fs::path(UI_SCRATCH); }

fs::path make_data(std::string_view name, const Json& settings, const Json& providers) {
    const fs::path d = scratch_root() / name;
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d / "models", ec);
    Json s = Json::object({{"idle_unload_seconds", 5}});
    for (const auto& [k, v] : settings.members()) s.set(k, v);
    Json prov = providers;
    if (!prov.is_object()) {
        prov = Json::object({
            {"ollama", Json::object({{"kind", "ollama"}, {"name", "Ollama"}, {"url", "http://127.0.0.1:1"},
                                     {"enabled", false}, {"api_key", ""}})},
            {"lmstudio", Json::object({{"kind", "lmstudio"}, {"name", "LM Studio"}, {"url", "http://127.0.0.1:1"},
                                       {"enabled", false}, {"api_key", ""}})},
        });
    }
    const Json cfg = Json::object({{"settings", s}, {"llama_app_imported", "test"}, {"providers", prov}});
    std::ofstream(d / "config.json") << cfg.dump();
    std::ofstream(d / "models.ini") << "[*]\nfit-target = 1024\n";
    return d;
}

Json fake_provider_config(std::uint16_t ollama_port, std::uint16_t lmstudio_port) {
    Json out = Json::object();
    if (ollama_port != 0)
        out.set("ollama", Json::object({{"kind", "ollama"}, {"name", "Ollama"},
                                        {"url", std::format("http://127.0.0.1:{}", ollama_port)}, {"enabled", true}, {"api_key", ""}}));
    if (lmstudio_port != 0)
        out.set("lmstudio", Json::object({{"kind", "lmstudio"}, {"name", "LM Studio"},
                                          {"url", std::format("http://127.0.0.1:{}", lmstudio_port)}, {"enabled", true}, {"api_key", ""}}));
    return out;
}

std::uint16_t free_port() {
    const Fd s(::socket(AF_INET, SOCK_STREAM, 0));
    if (s.get() < 0) return 0;
    const sockaddr_in a = loopback(0);
    if (::bind(s.get(), as_sa(a), sizeof a) != 0) return 0;
    sockaddr_in got{};
    socklen_t len = sizeof got;
    if (::getsockname(s.get(), static_cast<sockaddr*>(static_cast<void*>(&got)), &len) != 0) return 0;
    return ntohs(got.sin_port);
}

// ------------------------------------------------------------------------------------------------ HTTP client

Json Reply::json() const {
    auto j = Json::parse(body);
    return j ? *j : Json();
}

std::vector<std::string> Reply::headers_named(std::string_view name) const {
    std::vector<std::string> out;
    for (const auto& [k, v] : headers)
        if (k == name) out.push_back(v);
    return out;
}

Reply http(std::uint16_t port, std::string_view method, std::string_view target, std::string_view body,
           std::string_view extra_headers, std::chrono::milliseconds timeout) {
    Reply r;
    const Fd s(::socket(AF_INET, SOCK_STREAM, 0));
    if (s.get() < 0) return r;
    timeval tv{};
    tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
    ::setsockopt(s.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(s.get(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    const sockaddr_in a = loopback(port);
    if (::connect(s.get(), as_sa(a), sizeof a) != 0) return r;
    // A header given in extra_headers replaces the default of the same name (Host, Content-Type).
    const std::string given = "\r\n" + lower(extra_headers);
    std::string req = std::format("{} {} HTTP/1.1\r\n", method, target);
    if (!given.contains("\r\nhost:")) req += std::format("Host: 127.0.0.1:{}\r\n", port);
    req += "Connection: close\r\nAccept: */*\r\n";
    if (!body.empty() || method == "POST" || method == "PUT") {
        if (!given.contains("\r\ncontent-type:")) req += "Content-Type: application/json\r\n";
        req += std::format("Content-Length: {}\r\n", body.size());
    }
    req += extra_headers;
    req += "\r\n";
    req += body;
    if (!write_all(s.get(), req)) return r;
    std::string raw;
    std::array<char, 16384> buf{};
    while (raw.size() < kMaxReply) {
        const ssize_t n = ::read(s.get(), buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        raw.append(buf.data(), static_cast<std::size_t>(n));
    }
    const auto end = raw.find("\r\n\r\n");
    if (end == std::string::npos || raw.size() < 12) return r;
    std::string_view head(raw.data(), end);
    const auto sp = head.find(' ');
    if (sp == std::string_view::npos) return r;
    std::from_chars(head.data() + sp + 1, head.data() + std::min(head.size(), sp + 4), r.status);
    bool chunked = false;
    std::size_t pos = head.find("\r\n");
    while (pos != std::string_view::npos && pos < head.size()) {
        const auto next = head.find("\r\n", pos + 2);
        const auto line = head.substr(pos + 2, (next == std::string_view::npos ? head.size() : next) - pos - 2);
        if (const auto c = line.find(':'); c != std::string_view::npos) {
            std::string v(line.substr(c + 1));
            while (!v.empty() && v.front() == ' ') v.erase(0, 1);
            r.headers.emplace_back(lower(line.substr(0, c)), v);
            if (lower(line.substr(0, c)) == "transfer-encoding" && lower(v).find("chunked") != std::string::npos) chunked = true;
        }
        pos = next;
    }
    const std::string_view rest(raw.data() + end + 4, raw.size() - end - 4);
    r.body = chunked ? dechunk(rest) : std::string(rest);
    return r;
}

Reply Client::send(std::string_view method, std::string_view target, std::string_view body, std::string_view extra) {
    std::string head(extra);
    if (!cookies_.empty()) {
        std::string c;
        for (const auto& [k, v] : cookies_) c += (c.empty() ? "" : "; ") + k + "=" + v;
        head += "Cookie: " + c + "\r\n";
    }
    Reply r = http(port_, method, target, body, head);
    for (const auto& sc : r.headers_named("set-cookie")) {
        const auto eq = sc.find('=');
        const auto semi = sc.find(';');
        if (eq == std::string::npos || (semi != std::string::npos && semi < eq)) continue;
        std::string value = sc.substr(eq + 1, (semi == std::string::npos ? sc.size() : semi) - eq - 1);
        if (value.empty() || lower(sc).find("max-age=0") != std::string::npos) cookies_.erase(sc.substr(0, eq));
        else cookies_[sc.substr(0, eq)] = value;
    }
    return r;
}
Reply Client::get(std::string_view target, std::string_view extra) { return send("GET", target, {}, extra); }
Reply Client::post(std::string_view target, const Json& body, std::string_view extra) { return send("POST", target, body.dump(), extra); }
Reply Client::put(std::string_view target, const Json& body, std::string_view extra) { return send("PUT", target, body.dump(), extra); }

// ------------------------------------------------------------------------------------------------ child processes

bool Child::start(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& log,
                  const std::vector<int>& extra_fds) {
    const Fd devnull(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    const Fd out(::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600));
    if (devnull.get() < 0 || out.get() < 0) return false;
    std::vector<Fd> highs;
    for (const int fd : extra_fds) highs.emplace_back(high_dup(fd));
    const Fd in_hi(high_dup(devnull.get()));
    const Fd out_hi(high_dup(out.get()));
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawn_file_actions_adddup2(&fa, in_hi.get(), 0);
    posix_spawn_file_actions_adddup2(&fa, out_hi.get(), 1);
    posix_spawn_file_actions_adddup2(&fa, out_hi.get(), 2);
    for (std::size_t i = 0; i < highs.size(); ++i)
        posix_spawn_file_actions_adddup2(&fa, highs[i].get(), static_cast<int>(3 + i));
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
#else
    // glibc: close every descriptor above the ones set up here in the child
    posix_spawn_file_actions_addclosefrom_np(&fa, static_cast<int>(3 + highs.size()));
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
#endif
    posix_spawnattr_setpgroup(&at, 0);
    sigset_t all;
    sigfillset(&all);
    posix_spawnattr_setsigdefault(&at, &all);
    std::vector<std::string> a = argv, e = env;
    std::vector<char*> av, ev;
    for (auto& s : a) av.push_back(s.data());
    av.push_back(nullptr);
    for (auto& s : e) ev.push_back(s.data());
    ev.push_back(nullptr);
    const int rc = ::posix_spawn(&pid_, a[0].c_str(), &fa, &at, av.data(), ev.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (rc != 0) { pid_ = -1; return false; }
    return true;
}

int Child::wait_exit(std::chrono::milliseconds timeout) {
    if (pid_ <= 0) return -1;
    const auto until = std::chrono::steady_clock::now() + patient(timeout);
    while (std::chrono::steady_clock::now() < until) {
        int status = 0;
        const pid_t r = ::waitpid(pid_, &status, WNOHANG);
        if (r == pid_) {
            pid_ = -1;
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
        std::this_thread::sleep_for(20ms);
    }
    return -1;
}

void Child::stop() {
    if (pid_ <= 0) return;
    const pid_t pid = pid_;
    ::kill(-pid, SIGTERM);
    ::kill(pid, SIGTERM);
    if (wait_exit(5s) < 0 && pid_ > 0) {
        ::kill(-pid, SIGKILL);
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        pid_ = -1;
    }
    ::kill(-pid, SIGKILL);   // stragglers of the group (browser helpers)
}

std::vector<std::string> base_env(const fs::path& data) {
    std::vector<std::string> env;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view kv(*e);
        if (kv.starts_with("ASTRALA_") || kv.starts_with("ORRERY_") || kv.starts_with("HOME=") || kv.starts_with("TMPDIR="))
            continue;
        env.emplace_back(kv);
    }
    std::error_code ec;
    fs::create_directories(data / "home", ec);
    fs::create_directories(data / "tmp", ec);
    fs::create_directories(data / "models", ec);
    env.push_back("HOME=" + (data / "home").string());
    env.push_back("TMPDIR=" + (data / "tmp").string() + "/");
    env.push_back("ASTRALA_DATA=" + data.string());
    env.push_back("ASTRALA_MODELS=" + (data / "models").string());
    env.push_back("ASTRALA_TEST_OFFLINE=1");
    env.push_back("ASTRALA_TEST_AVAILABLE_GB=16");   // only stand-in engines run (proc/memguard.cpp)
    return env;
}

std::string server_binary() { return env_or("ASTRALA_SERVER_BIN", UI_SERVER_BIN); }

Server::Server(fs::path data, std::vector<std::string> args, std::vector<std::string> env, std::uint16_t port)
    : data_(std::move(data)), args_(std::move(args)), env_(std::move(env)), port_(port != 0 ? port : free_port()) {}

namespace {

// AccountMode::advanced: the row PUT /api/appx/prefs {"advanced": true} would store, for the accounts that exist and,
// through a trigger, for each one created while the server runs. Written to the database rather than over HTTP because
// tests create accounts by many routes (admin API, invites, the sign-up form) and only some of them ever sign in with
// a client of this kit; signing in here would also add sessions and audit entries that tests count. An account that
// already has preferences keeps them, so a test may restart a server on the same folder.
bool store_advanced_mode(const fs::path& data) {
    sqlite3* db = nullptr;
    bool ok = sqlite3_open_v2((data / "astrala.db").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_busy_timeout(db, 5000);
        ok = sqlite3_exec(db,
                          "BEGIN IMMEDIATE;"
                          "INSERT OR IGNORE INTO appx_prefs (user_id, data, updated) SELECT id, '{\"advanced\": true}', 0 FROM users;"
                          "CREATE TRIGGER IF NOT EXISTS uikit_advanced_mode AFTER INSERT ON users BEGIN"
                          " INSERT OR IGNORE INTO appx_prefs (user_id, data, updated) VALUES (NEW.id, '{\"advanced\": true}', 0); END;"
                          "COMMIT;",
                          nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    if (!ok) std::fputs(std::format("  uikit: could not store Advanced mode: {}\n", sqlite3_errmsg(db)).c_str(), stderr);
    sqlite3_close(db);
    return ok;
}

}   // namespace

bool Server::start(std::chrono::seconds wait) {
    std::vector<std::string> argv{server_binary(), "--no-load", "--port", std::to_string(port_), "--root", UI_REPO};
    argv.insert(argv.end(), args_.begin(), args_.end());
    std::vector<std::string> env = base_env(data_);
    env.insert(env.end(), env_.begin(), env_.end());
    if (!child_.start(argv, env, data_ / "server.log")) return false;
    const auto until = std::chrono::steady_clock::now() + patient(wait);
    while (std::chrono::steady_clock::now() < until) {
        if (http(port_, "GET", "/healthz", {}, {}, 2s).status == 200)
            return accounts_ == AccountMode::fresh || store_advanced_mode(data_);
        if (child_.wait_exit(0ms) >= 0) return false;
        std::this_thread::sleep_for(100ms);
    }
    return false;
}

int run_server_once(const std::vector<std::string>& args, const std::vector<std::string>& env, std::string& out) {
    const fs::path log = scratch_root() / "run_once.log";
    std::error_code ec;
    fs::remove(log, ec);
    std::vector<std::string> argv{server_binary(), "--root", UI_REPO};
    argv.insert(argv.end(), args.begin(), args.end());
    Child c;
    if (!c.start(argv, env, log)) return -1;
    const int rc = c.wait_exit(60s);
    std::ifstream f(log);
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    if (rc != 0) std::fputs(std::format("  the server command ended with {}: {}\n", rc, out.substr(0, 1500)).c_str(), stderr);
    return rc;
}

// ------------------------------------------------------------------------------------------------ fake backend

FakeBackend::FakeBackend(std::string kind, std::uint16_t port, bool effort_model) : kind_(std::move(kind)) {
    if (effort_model) models_.emplace_back("fake-effort");
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    const int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    const sockaddr_in a = loopback(port);
    if (::bind(fd_, as_sa(a), sizeof a) != 0 || ::listen(fd_, 64) != 0) {
        ::close(fd_);
        fd_ = -1;
        return;
    }
    loop_ = std::jthread([this](std::stop_token st) { serve(st); });
}

FakeBackend::~FakeBackend() {
    loop_.request_stop();
    if (loop_.joinable()) loop_.join();
    {
        const std::lock_guard lock(mu_);
        workers_.clear();   // joins
    }
    if (fd_ >= 0) ::close(fd_);
}

std::vector<Json> FakeBackend::thinks() {
    const std::lock_guard lock(think_mu_);
    return thinks_;
}

void FakeBackend::serve(std::stop_token st) {
    while (!st.stop_requested()) {
        pollfd p{fd_, POLLIN, 0};
        if (::poll(&p, 1, 100) <= 0) continue;
        const int c = ::accept(fd_, nullptr, nullptr);
        if (c < 0) continue;
        const std::lock_guard lock(mu_);
        workers_.emplace_back([this, c] { handle(c); ::close(c); });
    }
}

void FakeBackend::handle(int fd) {
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string raw;
    std::array<char, 8192> buf{};
    std::size_t head_end = std::string::npos, want = 0;
    while (raw.size() < kMaxRequest) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n <= 0) break;
        raw.append(buf.data(), static_cast<std::size_t>(n));
        if (head_end == std::string::npos && (head_end = raw.find("\r\n\r\n")) != std::string::npos) {
            const std::string h = lower(std::string_view(raw).substr(0, head_end));
            if (const auto p = h.find("content-length:"); p != std::string::npos) {
                std::size_t v = 0;
                auto q = p + 15;
                while (q < h.size() && h[q] == ' ') ++q;
                std::from_chars(h.data() + q, h.data() + h.size(), v);
                want = v;
            }
        }
        if (head_end != std::string::npos && raw.size() >= head_end + 4 + want) break;
    }
    if (head_end == std::string::npos) return;
    const auto sp1 = raw.find(' ');
    const auto sp2 = raw.find(' ', sp1 + 1);
    const std::string method = raw.substr(0, sp1);
    std::string path = raw.substr(sp1 + 1, sp2 - sp1 - 1);
    if (const auto q = path.find('?'); q != std::string::npos) path.resize(q);
    const Json body = Json::parse(std::string_view(raw).substr(head_end + 4)).value_or(Json::object());
    auto reply = [fd](const Json& obj, int code = 200) {
        const std::string b = obj.dump();
        write_all(fd, std::format("HTTP/1.1 {} X\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                  code, b.size(), b));
    };
    auto chunk = [fd](std::string_view piece) {
        write_all(fd, std::format("{:x}\r\n{}\r\n", piece.size(), piece));
        std::this_thread::sleep_for(5ms);
    };
    if (method == "GET") {
        if (kind_ == "ollama" && path == "/api/version") return reply(Json::object({{"version", "0.0-fake"}}));
        if (kind_ == "ollama" && (path == "/api/tags" || path == "/api/ps")) {
            Json arr = Json::array();
            if (path == "/api/tags")
                for (const std::string_view m : models_)
                    arr.push_back(Json::object({{"name", m}, {"size", 1234567890}, {"details", Json::object({
                        {"family", m.find("embed") != std::string_view::npos ? "bert" : "fake"}, {"families", Json(Json::Array{Json("fake")})},
                        {"parameter_size", "2B"}, {"quantization_level", "Q4_K_M"}, {"format", "gguf"}})}}));
            return reply(Json::object({{"models", arr}}));
        }
        if (kind_ == "lmstudio" && path == "/api/v0/models") {
            Json arr = Json::array();
            for (const std::string_view m : models_) {
                const bool embed = m.find("embed") != std::string_view::npos;
                arr.push_back(Json::object({{"id", m}, {"type", embed ? "embeddings" : "llm"}, {"state", "not-loaded"},
                                            {"max_context_length", 8192}, {"quantization", "4bit"}, {"loaded_context_length", nullptr},
                                            {"capabilities", embed ? Json::array() : Json(Json::Array{Json("tool_use")})},
                                            {"compatibility_type", "mlx"}}));
            }
            return reply(Json::object({{"data", arr}}));
        }
        if (path == "/v1/models") {
            Json arr = Json::array();
            for (const std::string_view m : models_) arr.push_back(Json::object({{"id", m}, {"object", "model"}}));
            return reply(Json::object({{"object", "list"}, {"data", arr}}));
        }
        return reply(Json::object({{"error", "not found"}}), 404);
    }
    const std::string model(body["model"].is_string() ? body["model"].str() : body["name"].str());
    if (kind_ == "ollama" && path == "/api/show") {
        Json caps = Json::array();
        if (model == "fake-native" || model == "fake-effort") for (auto c : {"completion", "tools", "thinking"}) caps.push_back(c);
        else if (model == "fake-tags") for (auto c : {"completion", "tools"}) caps.push_back(c);
        else if (model == "fake-embed") caps.push_back("embedding");
        else caps.push_back("completion");
        return reply(Json::object({{"model_info", Json::object({{"general.architecture", "fake"}, {"fake.context_length", 4096}})},
                                   {"capabilities", caps}, {"parameters", "num_ctx 2048"},
                                   {"template", model == "fake-effort"
                                                    ? "{{ if .Tools }}tools{{ end }}{{ if .Think }}{{ .ThinkLevel }}{{ end }}{{ .Prompt }}"
                                                    : "{{ if .Tools }}tools{{ end }}{{ if .Think }}think{{ end }}{{ .Prompt }}"}}));
    }
    if (kind_ == "ollama" && path == "/api/generate") return reply(Json::object({{"done", true}, {"unloaded", body["keep_alive"] == Json(0)}}));
    if (path == "/v1/embeddings") {
        Json texts = body["input"];
        if (texts.is_string()) texts = Json(Json::Array{texts});
        Json data = Json::array();
        std::int64_t i = 0;
        for (const auto& t : texts.items()) {
            const double first = static_cast<double>(t.str().size() % 7 + 1);
            data.push_back(Json::object({{"index", i}, {"embedding", Json(Json::Array{Json(first), Json(1.0), Json(static_cast<double>(i + 1))})}}));
            ++i;
        }
        return reply(Json::object({{"data", data}}));
    }
    // tests/fake_openai_server.py _ollama_chat / _chat: thinking, one tool call for the first tool after a user turn,
    // "Tool said: ..." after a tool result, "slowly" repeats, fake-tags uses <think>/<tool_call> tags in content.
    const auto& messages = body["messages"].items();
    const Json last = messages.empty() ? Json::object() : messages.back();
    const auto& tools = body["tools"].items();
    const std::string tool_name = tools.empty() ? std::string() : tools[0].at_path({"function", "name"}).str();
    const std::string last_content = last["content"].is_string() ? last["content"].str() : last["content"].dump();
    const bool want_tool = !tools.empty() && last["role"].str() == "user";
    const bool slow = last_content.find("slowly") != std::string::npos;
    const std::string answer = last["role"].str() == "tool" ? "Tool said: " + last_content.substr(0, 40)
                                                            : std::format("Hello from {} on {}.", model, kind_);
    auto words = [](std::string_view text) {
        std::vector<std::string> out;
        while (!text.empty()) {
            const auto sp = text.find(' ');
            out.push_back(std::string(text.substr(0, sp)) + " ");
            text = sp == std::string_view::npos ? std::string_view() : text.substr(sp + 1);
        }
        return out;
    };
    if (kind_ == "ollama" && path == "/api/chat") {
        {
            const std::lock_guard lock(think_mu_);
            thinks_.push_back(body["think"]);
        }
        if (body["think"].truthy() && model != "fake-native" && model != "fake-effort") return reply(Json::object({{"error", model + " does not support thinking"}}), 400);
        write_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        auto msg = [&](Json m) {
            m.set("role", "assistant");
            if (!m.contains("content")) m.set("content", "");
            chunk(Json::object({{"model", model}, {"message", m}, {"done", false}}).dump() + "\n");
        };
        if (body["think"].truthy())
            for (const char* piece : {"Native ", "reasoning ", "text."}) msg(Json::object({{"thinking", piece}}));
        if (want_tool) {
            msg(Json::object({{"tool_calls", Json(Json::Array{Json::object({{"function", Json::object({{"name", tool_name},
                                                                                                         {"arguments", Json::object({{"path", "."}})}})}})})}}));
        } else {
            for (int n = 0; n < (slow ? 40 : 1); ++n)
                for (const auto& w : words(answer)) msg(Json::object({{"content", w}}));
        }
        chunk(Json::object({{"model", model}, {"message", Json::object({{"role", "assistant"}, {"content", ""}})}, {"done", true},
                            {"done_reason", "stop"}, {"prompt_eval_count", 11}, {"eval_count", 7},
                            {"eval_duration", 70000000}, {"prompt_eval_duration", 10000000}}).dump() + "\n");
        write_all(fd, "0\r\n\r\n");
        return;
    }
    if (path == "/v1/chat/completions") {
        write_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        auto delta = [&](const Json& d, const Json& finish) {
            chunk("data: " + Json::object({{"id", "x"}, {"object", "chat.completion.chunk"}, {"model", model},
                                           {"choices", Json(Json::Array{Json::object({{"index", 0}, {"delta", d}, {"finish_reason", finish}})})}}).dump() + "\n\n");
        };
        const char* rkey = kind_ == "ollama" ? "reasoning" : "reasoning_content";
        if (model == "fake-tags") {
            std::string text = "<think>Tag style reasoning here.</think>";
            text += want_tool ? "Let me check.<tool_call>{\"name\": \"" + tool_name + "\", \"arguments\": {\"path\": \".\"}}</tool_call>" : answer;
            for (std::size_t i = 0; i < text.size(); i += 7) delta(Json::object({{"content", text.substr(i, 7)}}), Json());
            delta(Json::object(), "stop");
        } else {
            std::vector<std::string> pieces;
            if (slow) for (int i = 1; i < 26; ++i) pieces.push_back(std::format("Step {}: weighing the options. ", i));
            else pieces = {"Native ", "reasoning ", "text."};
            for (const auto& p : pieces) {
                delta(Json::object({{rkey, p}}), Json());
                if (slow) std::this_thread::sleep_for(80ms);
            }
            if (want_tool) {
                delta(Json::object({{"tool_calls", Json(Json::Array{Json::object({{"index", 0}, {"id", "call_fake1"}, {"type", "function"},
                    {"function", Json::object({{"name", tool_name}, {"arguments", ""}})}})})}}), Json());
                for (const char* piece : {"{\"pa", "th\": ", "\".\"}"})
                    delta(Json::object({{"tool_calls", Json(Json::Array{Json::object({{"index", 0}, {"function", Json::object({{"arguments", piece}})}})})}}), Json());
                delta(Json::object(), "tool_calls");
            } else {
                for (const auto& w : words(answer)) delta(Json::object({{"content", w}}), Json());
                delta(Json::object(), "stop");
            }
        }
        if (body.contains("stream_options"))
            chunk("data: " + Json::object({{"id", "x"}, {"object", "chat.completion.chunk"}, {"model", model}, {"choices", Json::array()},
                                           {"usage", Json::object({{"prompt_tokens", 11}, {"completion_tokens", 7}, {"total_tokens", 18}})}}).dump() + "\n\n");
        chunk("data: [DONE]\n\n");
        write_all(fd, "0\r\n\r\n");
        return;
    }
    reply(Json::object({{"error", "not found"}}), 404);
}

// ------------------------------------------------------------------------------------------------ browser

Browser::Browser() {
    std::error_code ec;
    static std::atomic<int> serial{0};
    home_ = scratch_root() / std::format("browser-{}-{}", ::getpid(), serial.fetch_add(1));
    fs::remove_all(home_, ec);
    fs::create_directories(home_ / "profile", ec);
    fs::create_directories(home_ / "home", ec);
    fs::create_directories(home_ / "tmp", ec);
    std::array<int, 2> in{-1, -1}, out{-1, -1};   // in: we write -> chrome fd 3; out: chrome fd 4 -> we read
    if (::pipe(in.data()) != 0 || ::pipe(out.data()) != 0) { error_ = "pipe failed"; return; }
    for (int fd : {in[0], in[1], out[0], out[1]}) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    std::vector<std::string> env;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view kv(*e);
        if (kv.starts_with("HOME=") || kv.starts_with("TMPDIR=")) continue;
        env.emplace_back(kv);
    }
    env.push_back("HOME=" + (home_ / "home").string());
    env.push_back("TMPDIR=" + (home_ / "tmp").string() + "/");
    const std::vector<std::string> argv{browser_path(), "--headless", "--remote-debugging-pipe",
        "--user-data-dir=" + (home_ / "profile").string(), "--no-first-run", "--no-default-browser-check",
        "--disable-background-networking", "--disable-sync", "--disable-extensions", "--disable-component-update",
        "--disable-crash-reporter", "--use-mock-keychain", "--password-store=basic", "--mute-audio",
        "--hide-scrollbars", "about:blank"};
    const bool started = child_.start(argv, env, home_ / "chrome.log", {in[0], out[1]});
    ::close(in[0]);
    ::close(out[1]);
    to_chrome_ = in[1];
    from_chrome_ = out[0];
    if (!started) { error_ = "could not start " + browser_path(); return; }
    reader_ = std::jthread([this](std::stop_token) { reader(); });
    const Json v = command("Browser.getVersion", Json::object(), true, 30s);
    ok_ = v.contains("product");
    if (!ok_) error_ = "the browser did not answer Browser.getVersion";
}

Browser::~Browser() {
    close_page();
    if (ok_) (void)command("Browser.close", Json::object(), true, 2s);
    if (to_chrome_ >= 0) ::close(to_chrome_);
    to_chrome_ = -1;
    child_.stop();
    {
        const std::lock_guard lock(mu_);
        closed_ = true;
    }
    cv_.notify_all();
    if (reader_.joinable()) reader_.join();
    if (from_chrome_ >= 0) ::close(from_chrome_);
    std::error_code ec;
    fs::remove_all(home_, ec);
}

bool Browser::send_raw(const std::string& frame) {
    if (to_chrome_ < 0) return false;
    std::string f = frame;
    f.push_back('\0');
    return write_all(to_chrome_, f);
}

void Browser::reader() {
    std::string buf;
    std::array<char, 65536> chunk{};
    for (;;) {
        {
            const std::lock_guard lock(mu_);
            if (closed_) return;
        }
        pollfd p{from_chrome_, POLLIN, 0};
        const int pr = ::poll(&p, 1, 200);
        if (pr == 0) continue;
        if (pr < 0 && errno == EINTR) continue;
        const ssize_t n = pr > 0 ? ::read(from_chrome_, chunk.data(), chunk.size()) : -1;
        if (n <= 0) {
            const std::lock_guard lock(mu_);
            closed_ = true;
            cv_.notify_all();
            return;
        }
        buf.append(chunk.data(), static_cast<std::size_t>(n));
        if (buf.size() > kMaxFrame) buf.clear();
        std::size_t z;
        while ((z = buf.find('\0')) != std::string::npos) {
            auto parsed = Json::parse(std::string_view(buf).substr(0, z));
            buf.erase(0, z + 1);
            if (!parsed) continue;
            const Json& m = *parsed;
            const std::lock_guard lock(mu_);
            if (m.contains("id")) {
                replies_[m["id"].int_or(-1)] = m;
                cv_.notify_all();
                continue;
            }
            if (m["sessionId"].str() != session_ || session_.empty()) continue;
            const std::string& method = m["method"].str();
            const Json& prm = m["params"];
            if (method == "Runtime.consoleAPICalled" && prm["type"].str() == "error") {
                std::string text;
                for (const auto& a : prm["args"].items()) {
                    if (!text.empty()) text += ' ';
                    text += a["value"].is_string() ? a["value"].str() : a.contains("value") ? a["value"].dump() : a["description"].str();
                }
                errors_.push_back(text);
            } else if (method == "Runtime.exceptionThrown") {
                const Json& d = prm["exceptionDetails"];
                errors_.push_back("pageerror: " + (d.at_path({"exception", "description"}).is_string()
                                                       ? d.at_path({"exception", "description"}).str() : d["text"].str()));
            } else if (method == "Log.entryAdded" && prm.at_path({"entry", "level"}).str() == "error") {
                errors_.push_back(prm.at_path({"entry", "text"}).str() + " " + prm.at_path({"entry", "url"}).str());
            } else if (method == "Network.requestWillBeSent") {
                requests_.emplace_back(prm.at_path({"request", "url"}).str(), prm.at_path({"request", "headers"}));
            } else if (method == "Page.javascriptDialogOpening") {
                // Playwright dismisses dialogs nobody handles; the reply is not awaited (this is the reader thread).
                {
                    Json msg = Json::object({{"id", next_id_.fetch_add(1)}, {"method", "Page.handleJavaScriptDialog"},
                                             {"params", Json::object({{"accept", false}})}, {"sessionId", session_}});
                    (void)send_raw(msg.dump());
                }
            }
        }
    }
}

Json Browser::command(std::string_view method, Json params, bool browser_level, std::chrono::milliseconds timeout) {
    const std::int64_t id = next_id_.fetch_add(1);
    Json msg = Json::object({{"id", id}, {"method", method}, {"params", std::move(params)}});
    {
        const std::lock_guard lock(mu_);
        if (!browser_level && !session_.empty()) msg.set("sessionId", session_);
    }
    if (!send_raw(msg.dump())) return Json();
    std::unique_lock lock(mu_);
    if (!cv_.wait_for(lock, patient(timeout), [&] { return closed_ || replies_.contains(id); })) return Json();
    auto it = replies_.find(id);
    if (it == replies_.end()) return Json();
    Json r = std::move(it->second);
    replies_.erase(it);
    if (r.contains("error")) return Json::object({{"__error", r["error"]}});
    return r["result"];
}

bool Browser::new_page(const PageOptions& o) {
    close_page();
    opts_ = o;
    const Json t = command("Target.createTarget", Json::object({{"url", "about:blank"}}), true);
    target_ = t["targetId"].str();
    if (target_.empty()) return false;
    const Json s = command("Target.attachToTarget", Json::object({{"targetId", target_}, {"flatten", true}}), true);
    {
        const std::lock_guard lock(mu_);
        session_ = s["sessionId"].str();
        errors_.clear();
    }
    if (s["sessionId"].str().empty()) return false;
    (void)command("Page.enable");
    (void)command("Runtime.enable");
    (void)command("Log.enable");
    (void)command("Emulation.setDeviceMetricsOverride",
                  Json::object({{"width", o.width}, {"height", o.height}, {"deviceScaleFactor", 1}, {"mobile", false}}));
    (void)command("Emulation.setEmulatedMedia",
                  Json::object({{"features", Json(Json::Array{Json::object({{"name", "prefers-color-scheme"}, {"value", o.scheme}})})}}));
    if (o.nosplash_script)
        (void)command("Page.addScriptToEvaluateOnNewDocument",
                      Json::object({{"source", "try { sessionStorage.setItem('astrala.splash', '1'); } catch (e) {}"}}));
    return true;
}

void Browser::close_page() {
    if (target_.empty()) return;
    (void)command("Target.closeTarget", Json::object({{"targetId", target_}}), true, 5s);
    target_.clear();
    const std::lock_guard lock(mu_);
    session_.clear();
}

bool Browser::goto_url(std::string_view url, std::chrono::milliseconds timeout) {
    // Mark the current document so a cross-document navigation (result carries a loaderId) is seen to replace it;
    // redirects (e.g. to /login) are followed like Playwright's goto.
    (void)eval("window.__uikitOld = true");
    const Json r = command("Page.navigate", Json::object({{"url", url}}), false, timeout);
    if (!r.is_object() || r.contains("__error") || !r["errorText"].str().empty()) return false;
    if (r["loaderId"].str().empty()) return wait_js("document.readyState === 'complete'", timeout);
    return wait_js("document.readyState === 'complete' && !window.__uikitOld", timeout);
}

void Browser::reload() {
    (void)command("Page.reload");
    wait_ms(300);
    (void)wait_js("document.readyState === 'complete'", 30s);
}

Json Browser::eval(std::string_view expression, std::chrono::milliseconds timeout) {
    const Json r = command("Runtime.evaluate", Json::object({{"expression", expression}, {"returnByValue", true}, {"awaitPromise", true},
                                                             {"userGesture", true}}), false, timeout);
    if (r.contains("exceptionDetails")) return Json();
    return r.at_path({"result", "value"});
}

bool Browser::wait_js(std::string_view expression, std::chrono::milliseconds timeout) {
    const auto until = std::chrono::steady_clock::now() + patient(timeout);
    const std::string wrapped = std::format("(async () => {{ try {{ return !!(await ({})); }} catch (e) {{ return false; }} }})()", expression);
    do {
        if (eval(wrapped, 10s).bool_or(false)) return true;
        std::this_thread::sleep_for(100ms);
    } while (std::chrono::steady_clock::now() < until);
    return false;
}

namespace {
constexpr std::string_view kVis =
    "((e) => !!e && e.isConnected && e.getClientRects().length > 0 && getComputedStyle(e).visibility !== 'hidden')";
std::string first_visible(std::string_view css, std::string_view has_text) {
    return std::format("[...document.querySelectorAll({})].find((e) => {}(e) && (e.innerText || e.textContent || '').includes({}))",
                       js(css), kVis, js(has_text));
}
}   // namespace

bool Browser::wait_visible(std::string_view css, std::chrono::milliseconds timeout) {
    return wait_js(first_visible(css, ""), timeout);
}
bool Browser::wait_detached(std::string_view css, std::chrono::milliseconds timeout) {
    return wait_js(std::format("!document.querySelector({})", js(css)), timeout);
}
bool Browser::wait_text(std::string_view text, std::chrono::milliseconds timeout) {
    return wait_js(std::format("document.body && document.body.innerText.includes({})", js(text)), timeout);
}
bool Browser::visible(std::string_view css) {
    return eval(std::format("{}(document.querySelector({}))", kVis, js(css))).bool_or(false);
}
int Browser::count(std::string_view css) {
    return static_cast<int>(eval(std::format("document.querySelectorAll({}).length", js(css))).int_or(0));
}
std::string Browser::inner_text(std::string_view css) {
    return std::string(eval(std::format("(document.querySelector({}) || {{}}).innerText || ''", js(css))).string_or(""));
}
std::string Browser::title() { return std::string(eval("document.title").string_or("")); }
std::string Browser::url() { return std::string(eval("location.href").string_or("")); }

bool Browser::click(std::string_view css, std::string_view has_text, std::chrono::milliseconds timeout) {
    return click_js(first_visible(css, has_text), timeout);
}

bool Browser::click_js(std::string_view find, std::chrono::milliseconds timeout) {
    if (!wait_js(std::format("{}(({})) ", kVis, find), timeout)) return false;
    // Playwright actionability: retry until the element itself receives the pointer at its centre and has stopped moving
    // (a style sheet that arrives late moves it away from under the pointer).
    const auto until = std::chrono::steady_clock::now() + patient(timeout);
    Json box, before;
    for (;;) {
    box = eval(std::format("(() => {{ const e = {}; e.scrollIntoView({{block: 'center', inline: 'center'}}); "
                                      "const r = e.getBoundingClientRect(); const cx = r.left + r.width / 2, cy = r.top + r.height / 2; "
                                      "const h = document.elementFromPoint(cx, cy); return {{x: cx, y: cy, hit: !!h && (h === e || e.contains(h)), "
                                      "what: h ? h.outerHTML.slice(0, 160) : ''}}; }})()", find));
    if (!box.is_object()) return false;
    if (box["hit"].bool_or(false)) {
        if (before.is_object() && before["x"] == box["x"] && before["y"] == box["y"]) break;
        if (std::chrono::steady_clock::now() >= until) break;   // it never rests (an endless animation)
        before = box;
        std::this_thread::sleep_for(40ms);
        continue;
    }
    if (std::chrono::steady_clock::now() >= until) {
        std::fputs(std::format("  click: element covered by {}\n", box["what"].str()).c_str(), stderr);
        return false;
    }
    std::this_thread::sleep_for(100ms);
    }
    const double x = box["x"].double_or(0), y = box["y"].double_or(0);
    (void)command("Input.dispatchMouseEvent", Json::object({{"type", "mouseMoved"}, {"x", x}, {"y", y}}));
    (void)command("Input.dispatchMouseEvent", Json::object({{"type", "mousePressed"}, {"x", x}, {"y", y}, {"button", "left"}, {"clickCount", 1}}));
    (void)command("Input.dispatchMouseEvent", Json::object({{"type", "mouseReleased"}, {"x", x}, {"y", y}, {"button", "left"}, {"clickCount", 1}}));
    return true;
}

std::string Browser::role_js(std::string_view role, std::string_view name, bool exact, std::string_view scope, bool all) {
    return std::format(
        "(() => {{ const role = {0}, want = {1}.toLowerCase(), exact = {2}, scopeSel = {3};"
        " const roots = scopeSel ? [...document.querySelectorAll(scopeSel)] : [document];"
        " const sels = {{button: 'button,[role=button],input[type=submit],input[type=button]', tab: '[role=tab]',"
        "  radio: '[role=radio],input[type=radio]', dialog: '[role=dialog],[role=alertdialog],dialog', link: 'a[href],[role=link]',"
        "  heading: 'h1,h2,h3,h4,h5,h6,[role=heading]', checkbox: '[role=checkbox],input[type=checkbox],[role=switch]', textbox: 'input:not([type]),input[type=text],input[type=email],input[type=password],textarea,[role=textbox]'}};"
        " const norm = (s) => (s || '').replace(/\\s+/g, ' ').trim();"
        " const nameOf = (e) => {{ if (e.getAttribute('aria-label')) return norm(e.getAttribute('aria-label'));"
        "  const lb = e.getAttribute('aria-labelledby'); if (lb) return norm(lb.split(/\\s+/).map((id) => (document.getElementById(id) || {{}}).textContent || '').join(' '));"
        "  if (e.labels && e.labels.length) return norm([...e.labels].map((l) => l.textContent).join(' '));"
        "  if (e.tagName === 'INPUT' && (e.type === 'submit' || e.type === 'button')) return norm(e.value);"
        "  const c = e.cloneNode(true); c.querySelectorAll('[aria-hidden=true]').forEach((x) => x.remove());"
        "  return norm(c.textContent) || norm(e.getAttribute('title')); }};"
        " const vis = {4}; const found = [];"
        " for (const r of roots) for (const e of r.querySelectorAll(sels[role] || role)) {{"
        "  if (!vis(e)) continue; const n = nameOf(e).toLowerCase();"
        "  if (exact ? n === want : n.includes(want)) {{ if (!{5}) return e; found.push(e); }} }}"
        " return {5} ? found.length : null; }})()",
        js(role), js(name), exact ? "true" : "false", js(scope), kVis, all ? "true" : "false");
}

bool Browser::click_role(std::string_view role, std::string_view name, bool exact, std::string_view scope,
                         std::chrono::milliseconds timeout) {
    return click_js(role_js(role, name, exact, scope), timeout);
}

bool Browser::wait_role(std::string_view role, std::string_view name, bool exact, std::string_view scope,
                        std::chrono::milliseconds timeout) {
    return wait_js(role_js(role, name, exact, scope), timeout);
}

int Browser::count_role(std::string_view role, std::string_view name, bool exact, std::string_view scope) {
    return static_cast<int>(eval(role_js(role, name, exact, scope, true)).int_or(0));
}

int Browser::count_text(std::string_view scope, std::string_view text) {
    return static_cast<int>(eval(std::format(
        "[...document.querySelectorAll({0} + ' *')].filter((e) => [...e.childNodes].some((n) => n.nodeType === 3 && "
        "n.textContent.toLowerCase().includes({1}.toLowerCase()))).length", js(scope), js(text))).int_or(0));
}

void Browser::enable_network() { (void)command("Network.enable"); }

std::vector<std::pair<std::string, Json>> Browser::requests() {
    const std::lock_guard lock(mu_);
    return requests_;
}

bool Browser::fill(std::string_view css, std::string_view text, std::chrono::milliseconds timeout) {
    const std::string find = first_visible(css, "");
    if (!wait_js(find, timeout)) return false;
    (void)eval(std::format("(() => {{ const e = {}; e.focus(); if (e.select) e.select(); "
                           "else document.execCommand('selectAll'); }})()", find));
    if (text.empty()) {
        (void)command("Input.dispatchKeyEvent", Json::object({{"type", "keyDown"}, {"key", "Delete"}, {"code", "Delete"}, {"windowsVirtualKeyCode", 46}}));
        (void)command("Input.dispatchKeyEvent", Json::object({{"type", "keyUp"}, {"key", "Delete"}, {"code", "Delete"}, {"windowsVirtualKeyCode", 46}}));
    } else {
        (void)command("Input.insertText", Json::object({{"text", text}}));
    }
    return true;
}

void Browser::press(std::string_view combo) {
    int modifiers = 0;
    std::string_view key = combo;
    while (key.size() > 1) {
        const auto plus = key.find('+');
        if (plus == std::string_view::npos || plus + 1 >= key.size()) break;
        const auto m = key.substr(0, plus);
        if (m == "Alt") modifiers |= 1;
        else if (m == "Control") modifiers |= 2;
        else if (m == "Meta") modifiers |= 4;
        else if (m == "Shift") modifiers |= 8;
        key.remove_prefix(plus + 1);
    }
    struct Named { std::string_view key, code; int vk; std::string_view text; };
    static constexpr std::array<Named, 7> named{{{"Shift", "ShiftLeft", 16, ""}, {"Enter", "Enter", 13, "\r"}, {"Escape", "Escape", 27, ""}, {"Tab", "Tab", 9, ""},
                                                 {"Backspace", "Backspace", 8, ""}, {"ArrowDown", "ArrowDown", 40, ""}, {"ArrowUp", "ArrowUp", 38, ""}}};
    Json down = Json::object({{"type", "keyDown"}, {"modifiers", modifiers}, {"key", key}});
    bool found = false;
    for (const auto& n : named) {
        if (n.key != key) continue;
        found = true;
        down.set("code", n.code);
        down.set("windowsVirtualKeyCode", n.vk);
        if (!n.text.empty() && (modifiers & 6) == 0) down.set("text", n.text);
    }
    if (!found && key.size() == 1) {
        const char c = key[0];
        const int vk = c == ',' ? 188 : c == '.' ? 190 : c == '/' ? 191 : std::toupper(static_cast<unsigned char>(c));
        down.set("windowsVirtualKeyCode", vk);
        if ((modifiers & 6) == 0) down.set("text", key);
    }
    (void)command("Input.dispatchKeyEvent", down);
    Json up = down;
    up.set("type", "keyUp");
    up.erase("text");
    (void)command("Input.dispatchKeyEvent", up);
}

bool Browser::screenshot(const fs::path& file) {
    const Json r = command("Page.captureScreenshot", Json::object({{"format", "png"}}));
    auto bytes = astrala::encoding::base64_decode(r["data"].str());
    if (!bytes) return false;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << *bytes;
    return true;
}

std::vector<std::string> Browser::errors() {
    const std::lock_guard lock(mu_);
    return errors_;
}
void Browser::clear_errors() {
    const std::lock_guard lock(mu_);
    errors_.clear();
}

}   // namespace uikit

namespace uikit {

bool Browser::fill_js(std::string_view find, std::string_view text, std::chrono::milliseconds timeout) {
    if (!wait_js(std::format("((e) => !!e && e.getClientRects().length > 0)({})", find), timeout)) return false;
    (void)eval(std::format("(() => {{ const e = {}; e.focus(); if (e.select) e.select(); "
                           "else document.execCommand('selectAll'); }})()", find));
    if (text.empty()) {
        (void)command("Input.dispatchKeyEvent", Json::object({{"type", "keyDown"}, {"key", "Delete"}, {"code", "Delete"}, {"windowsVirtualKeyCode", 46}}));
        (void)command("Input.dispatchKeyEvent", Json::object({{"type", "keyUp"}, {"key", "Delete"}, {"code", "Delete"}, {"windowsVirtualKeyCode", 46}}));
    } else {
        (void)command("Input.insertText", Json::object({{"text", text}}));
    }
    return true;
}

bool Browser::fill_label(std::string_view name, std::string_view text, bool exact, std::string_view scope) {
    const std::string find = std::format("((s) => {{ const want = {0}.toLowerCase(); const roots = s ? [...document.querySelectorAll(s)] : [document];"
        " const norm = (x) => (x || '').replace(/\\s+/g, ' ').trim().toLowerCase();"
        " for (const r of roots) for (const e of r.querySelectorAll('input,textarea,select,[contenteditable=true]')) {{"
        "  if (!e.getClientRects().length) continue;"
        "  let n = e.getAttribute('aria-label') || '';"
        "  if (!n && e.labels && e.labels.length) n = [...e.labels].map((l) => l.textContent).join(' ');"
        "  if (!n && e.getAttribute('aria-labelledby')) n = e.getAttribute('aria-labelledby').split(/\\s+/).map((id) => (document.getElementById(id) || {{}}).textContent || '').join(' ');"
        "  if (!n) n = e.getAttribute('placeholder') || '';"
        "  n = norm(n); if ({1} ? n === want : n.includes(want)) return e; }}"
        " return null; }})({2})", js(name), exact ? "true" : "false", js(scope));
    return fill_js(find, text);
}

bool Browser::tag(std::string_view css, std::string_view has_text, std::string_view name, std::chrono::milliseconds timeout) {
    return wait_js(std::format("(() => {{ const e = [...document.querySelectorAll({})].find((x) => (x.innerText || x.textContent || '').includes({}));"
                               " if (!e) return false; document.querySelectorAll('[data-uitest=' + {} + ']').forEach((o) => o.removeAttribute('data-uitest'));"
                               " e.setAttribute('data-uitest', {}); return true; }})()", js(css), js(has_text), js(name), js(name)), timeout);
}

bool Browser::select_option(std::string_view css, std::string_view value) {
    return eval(std::format("(() => {{ const e = document.querySelector({}); if (!e) return false; e.value = {};"
                            " e.dispatchEvent(new Event('input', {{bubbles: true}})); e.dispatchEvent(new Event('change', {{bubbles: true}}));"
                            " return e.value === {}; }})()", js(css), js(value), js(value))).bool_or(false);
}

}   // namespace uikit

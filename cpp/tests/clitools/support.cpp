// Test support for NP-06 (see support.hpp). The fake Ollama ports the "ollama" kind of tests/fake_openai_server.py.
#include "support.hpp"

#include "astrala/proc/guardian.hpp"   // current_executable (Windows program paths)

#include "http/testenv.hpp"   // test_pid
#include "http/tsock.hpp"     // POSIX sockets / Winsock

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <sstream>
#if ASTRALA_WINDOWS
#include <io.h>
#include <sys/stat.h>
#endif

#include "astrala/netclient/client.hpp"
#include "astrala/tls/tls.hpp"
#include "astrala/clitools/cli.hpp"
#include "astrala/clitools/mcp_stdio.hpp"

#include "astrala/base/fs.hpp"

namespace tt {

void set_test_mode(const std::filesystem::path& p, std::filesystem::perms perms) {
#if ASTRALA_WINDOWS
    (void)astrala::fs::set_mode(p, static_cast<mode_t>(static_cast<unsigned>(perms) & 0777u));
#else
    std::filesystem::permissions(p, perms);
#endif
}

namespace fs = std::filesystem;
namespace nc = astrala::netclient;

#if ASTRALA_WINDOWS
// Windows: the programs next to the test binary (the build paths are not Windows paths where the tests run).
namespace {
std::string beside_test(const char* name) {
    auto exe = astrala::proc::current_executable();
    if (!exe) return name;
    const auto u8 = (exe->parent_path() / name).u8string();
    return std::string(u8.begin(), u8.end());
}
}   // namespace
std::string cli_bin() { return beside_test("astrala.exe"); }
std::string bridge_bin() { return beside_test("astrala-mcp-stdio.exe"); }
std::string server_bin() {
    const std::string beside = beside_test("astrala-server.exe");
    return fs::exists(beside) ? beside : std::string(ASTRALA_CLITOOLS_SERVER);   // the build may put it elsewhere
}
#else
std::string cli_bin() { return ASTRALA_CLITOOLS_CLI; }
std::string bridge_bin() { return ASTRALA_CLITOOLS_BRIDGE; }
std::string server_bin() { return ASTRALA_CLITOOLS_SERVER; }
#endif
fs::path scratch_root() { return fs::path(ASTRALA_CLITOOLS_SCRATCH); }

fs::path scratch(std::string_view name) {
    const fs::path p = scratch_root() / std::string(name);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

void write_file(const fs::path& p, std::string_view text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string RawRequest::header(std::string_view name) const {
    for (const auto& [n, v] : headers)
        if (n == name) return v;
    return {};
}

bool RawConn::pause(std::chrono::milliseconds d) const {
    const auto end = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < end) {
        if (stopping()) return false;
        std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(10ms, d));
    }
    return !stopping();
}

std::string reply(int status, std::string_view body, std::string_view content_type, std::string_view extra_headers) {
    return std::format("HTTP/1.1 {} X\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n{}\r\n{}", status, content_type,
                       body.size(), extra_headers, body);
}

std::string chunk(std::string_view data) { return std::format("{:x}\r\n{}\r\n", data.size(), data); }

// ------------------------------------------------------------------ raw server

namespace {

// A byte source/sink for one connection (plain socket or TLS stream).
class Wire {
public:
    Wire() = default;
    Wire(const Wire&) = delete;
    Wire& operator=(const Wire&) = delete;
    virtual ~Wire() = default;
    virtual long read(char* p, std::size_t n) = 0;   // <= 0: closed / error
    virtual bool write(std::string_view s) = 0;
    virtual void close() = 0;
};

class FdWire final : public Wire {
public:
    explicit FdWire(int fd) : fd_(fd) {
#if ASTRALA_MACOS
        int one = 1;
        setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#elif !ASTRALA_WINDOWS
        // No per-socket option here and write_fd uses write(): the fakes run with SIGPIPE ignored, as both programs
        // under test do in their main().
        static const bool ignored = [] {
            std::signal(SIGPIPE, SIG_IGN);
            return true;
        }();
        (void)ignored;
#endif
    }
    ~FdWire() override { close(); }
    long read(char* p, std::size_t n) override {
        tsock::PollFd pfd{fd_, POLLIN, 0};
        if (tsock::poll(&pfd, 1, 10'000) <= 0) return -1;
        return static_cast<long>(tsock::read(fd_, p, n));
    }
    bool write(std::string_view s) override {
        while (!s.empty()) {
            const auto w = tsock::send(fd_, s.data(), s.size(), tsock::kNoSignal);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false;
            s.remove_prefix(static_cast<std::size_t>(w));
        }
        return true;
    }
    void close() override {
        if (fd_ >= 0) {
            tsock::shutdown(fd_, tsock::shut_rdwr);
            tsock::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_;
};

class StreamWire final : public Wire {
public:
    explicit StreamWire(std::unique_ptr<astrala::ByteStream> s) : s_(std::move(s)) { s_->set_timeouts(10s, 10s); }
    ~StreamWire() override { close(); }
    long read(char* p, std::size_t n) override {
        auto r = s_->read(std::span<std::byte>(reinterpret_cast<std::byte*>(p), n));   // test code: C buffer boundary
        return r ? static_cast<long>(*r) : -1;
    }
    bool write(std::string_view s) override {
        return s_->write(std::span<const std::byte>(reinterpret_cast<const std::byte*>(s.data()), s.size())).has_value();
    }
    void close() override { s_->close(); }

private:
    std::unique_ptr<astrala::ByteStream> s_;
};

}   // namespace

struct RawServer::Impl {
    RawHandler handler;
    std::atomic<bool> stopping{false};
    int listen_fd = -1;
    std::unique_ptr<astrala::tls::Listener> tls;
    mutable std::mutex mu;
    std::vector<RawRequest> seen;              // guarded by mu
    std::vector<std::jthread> conns;           // guarded by mu
    std::jthread acceptor;

    class Conn final : public RawConn {
    public:
        Conn(Wire& w, const Impl& s) : w_(w), s_(s) {}
        bool write(std::string_view b) override { return w_.write(b); }
        [[nodiscard]] bool stopping() const override { return s_.stopping.load(); }

    private:
        Wire& w_;
        const Impl& s_;
    };

    void serve(Wire& wire) {
        Wire* w = &wire;
        std::string buf;
        std::array<char, 16 * 1024> tmp{};
        std::size_t head_end = std::string::npos;
        while (head_end == std::string::npos && buf.size() < 256 * 1024) {
            const long n = w->read(tmp.data(), tmp.size());
            if (n <= 0) return;
            buf.append(tmp.data(), static_cast<std::size_t>(n));
            head_end = buf.find("\r\n\r\n");
        }
        if (head_end == std::string::npos) return;
        RawRequest req;
        std::istringstream lines(buf.substr(0, head_end));
        std::string line;
        std::getline(lines, line);
        if (line.ends_with('\r')) line.pop_back();
        {
            std::istringstream rl(line);
            rl >> req.method >> req.target;
        }
        req.path = req.target.substr(0, req.target.find('?'));
        std::size_t length = 0;
        while (std::getline(lines, line)) {
            if (line.ends_with('\r')) line.pop_back();
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string name = line.substr(0, colon);
            for (auto& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            std::string value = line.substr(colon + 1);
            while (!value.empty() && value.front() == ' ') value.erase(0, 1);
            if (name == "content-length") length = static_cast<std::size_t>(std::stoull(value));
            req.headers.emplace_back(std::move(name), std::move(value));
        }
        req.body = buf.substr(head_end + 4);
        while (req.body.size() < length && req.body.size() < 64 * 1024 * 1024) {
            const long n = w->read(tmp.data(), tmp.size());
            if (n <= 0) break;
            req.body.append(tmp.data(), static_cast<std::size_t>(n));
        }
        {
            std::lock_guard lock(mu);
            seen.push_back(req);
        }
        Conn c(*w, *this);
        handler(req, c);
        w->close();
    }

    void spawn(std::unique_ptr<Wire> w) {
        std::lock_guard lock(mu);
        if (stopping.load()) return;
        conns.emplace_back([this, wire = std::shared_ptr<Wire>(std::move(w))] { serve(*wire); });
    }
};

RawServer::RawServer(std::uint16_t port, RawHandler handler, fs::path cert, fs::path key) : impl_(std::make_shared<Impl>()) {
    impl_->handler = std::move(handler);
    if (!cert.empty()) {
        auto id = astrala::tls::Identity::from_files(cert, key);
        if (!id) {
            std::fprintf(stderr, "  identity: %s\n", id.error().message.c_str());
            return;
        }
        auto impl = impl_;
        auto l = astrala::tls::Listener::start(*id, {.host = "127.0.0.1", .port = port},
                                               [impl](std::unique_ptr<astrala::ByteStream> s, astrala::tls::Peer) {
                                                   impl->spawn(std::make_unique<StreamWire>(std::move(s)));
                                               });
        if (!l) {
            std::fprintf(stderr, "  tls listener: %s\n", l.error().message.c_str());
            return;
        }
        impl_->tls = std::move(*l);
        ok_ = true;
        return;
    }
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int one = 1;
#if ASTRALA_WINDOWS   // not inherited (WSA_FLAG_NO_HANDLE_INHERIT); exclusive, as SO_REUSEADDR would allow port theft
    tsock::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tsock::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || tsock::listen(fd, 64) != 0) {   // C socket API
        std::fprintf(stderr, "  bind %u: %s\n", static_cast<unsigned>(port), std::strerror(errno));
        tsock::close(fd);
        return;
    }
    impl_->listen_fd = fd;
    auto impl = impl_;
    impl_->acceptor = std::jthread([impl](std::stop_token st) {
        while (!st.stop_requested()) {
            tsock::PollFd pfd{impl->listen_fd, POLLIN, 0};
            if (tsock::poll(&pfd, 1, 50) <= 0) continue;
            const int c = tsock::accept(impl->listen_fd, nullptr, nullptr);
            if (c < 0) continue;
#if !ASTRALA_WINDOWS
            fcntl(c, F_SETFD, FD_CLOEXEC);
#endif
            impl->spawn(std::make_unique<FdWire>(c));
        }
    });
    ok_ = true;
}

RawServer::~RawServer() { stop(); }

void RawServer::stop() {
    if (!impl_) return;
    impl_->stopping.store(true);
    if (impl_->tls) impl_->tls->stop();
    if (impl_->acceptor.joinable()) {
        impl_->acceptor.request_stop();
        impl_->acceptor.join();
    }
    if (impl_->listen_fd >= 0) {
        tsock::close(impl_->listen_fd);
        impl_->listen_fd = -1;
    }
    std::vector<std::jthread> conns;
    {
        std::lock_guard lock(impl_->mu);
        conns.swap(impl_->conns);
    }
    conns.clear();   // joins
}

std::vector<RawRequest> RawServer::requests() const {
    std::lock_guard lock(impl_->mu);
    return impl_->seen;
}

// ------------------------------------------------------------------ fake Ollama

FakeOllama::FakeOllama(std::uint16_t port) : server_(port, [this](const RawRequest& r, RawConn& c) { handle(r, c); }) {}

void FakeOllama::handle(const RawRequest& r, RawConn& c) {
    const std::vector<std::string> models{"fake-native", "fake-tags", "fake-embed"};
    auto json = [&](const Json& j, int status = 200) { (void)c.write(reply(status, j.dump())); };
    if (r.method == "GET" && r.path == "/api/version") return json(Json::object({{"version", "0.0-fake"}}));
    if (r.method == "GET" && r.path == "/api/tags") {
        Json list = Json::array();
        for (const auto& m : models)
            list.push_back(Json::object({{"name", m}, {"size", 1234567890},
                                         {"details", Json::object({{"family", m.find("embed") != std::string::npos ? "bert" : "fake"},
                                                                   {"families", Json::array()},
                                                                   {"parameter_size", "2B"},
                                                                   {"quantization_level", "Q4_K_M"},
                                                                   {"format", "gguf"}})}}));
        return json(Json::object({{"models", list}}));
    }
    if (r.method == "GET" && r.path == "/api/ps") return json(Json::object({{"models", Json::array()}}));
    if (r.method == "GET" && r.path == "/v1/models") {
        Json list = Json::array();
        for (const auto& m : models) list.push_back(Json::object({{"id", m}, {"object", "model"}}));
        return json(Json::object({{"object", "list"}, {"data", list}}));
    }
    const Json body = Json::parse(r.body.empty() ? std::string_view("{}") : std::string_view(r.body)).value_or(Json::object());
    if (r.path == "/api/show") {
        const std::string name(body["model"].string_or(body["name"].string_or("")));
        Json caps = Json::array();
        if (name == "fake-native") caps = Json(Json::Array{"completion", "tools", "thinking"});
        else if (name == "fake-tags") caps = Json(Json::Array{"completion", "tools"});
        else if (name == "fake-embed") caps = Json(Json::Array{"embedding"});
        else caps = Json(Json::Array{"completion"});
        return json(Json::object({{"model_info", Json::object({{"general.architecture", "fake"}, {"fake.context_length", 4096}})},
                                  {"capabilities", caps},
                                  {"parameters", "num_ctx 2048"},
                                  {"template", "{{ .Prompt }}"}}));
    }
    if (r.path == "/api/generate") return json(Json::object({{"done", true}}));
    if (r.path != "/api/chat") return json(Json::object({{"error", "not found"}}), 404);

    const std::string model(body["model"].string_or(""));
    const auto& msgs = body["messages"].items();
    const Json last = msgs.empty() ? Json::object() : msgs.back();
    const auto& tools = body["tools"].items();
    if (!c.write("HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n")) return;
    auto send = [&](const Json& obj) {
        if (!c.write(chunk(obj.dump() + "\n"))) return false;
        return c.pause(std::chrono::milliseconds(token_delay_ms.load()));
    };
    auto msg = [&](const Json& m, bool done = false) {
        return Json::object({{"model", model}, {"message", m}, {"done", done}});
    };
    if (body["think"].truthy()) {
        for (const char* piece : {"Native ", "reasoning ", "text."})
            if (!send(msg(Json::object({{"role", "assistant"}, {"content", ""}, {"thinking", piece}})))) return;
    }
    if (!tools.empty() && last["role"].string_or("") == "user") {
        const std::string name(tools.front().at_path({"function", "name"}).string_or(""));
        if (!send(msg(Json::object({{"role", "assistant"}, {"content", ""},
                                    {"tool_calls", Json(Json::Array{Json::object({{"function", Json::object({{"name", name},
                                                                                                         {"arguments", Json::object({{"path", "."}})}})}})})}}))))
            return;
    } else {
        const std::string answer = last["role"].string_or("") == "tool"
                                       ? "Tool said: " + std::string(astrala::clitools::first_code_points(astrala::clitools::py_str(last["content"]), 40))
                                       : "Hello from " + model + " on ollama.";
        std::string_view rest = answer;
        while (!rest.empty()) {
            const auto sp = rest.find(' ');
            const std::string piece = std::string(rest.substr(0, sp)) + " ";
            if (!send(msg(Json::object({{"role", "assistant"}, {"content", piece}})))) return;
            if (sp == std::string_view::npos) break;
            rest.remove_prefix(sp + 1);
        }
    }
    Json done = msg(Json::object({{"role", "assistant"}, {"content", ""}}), true);
    done.set("done_reason", "stop");
    done.set("prompt_eval_count", 11);
    done.set("eval_count", 7);
    done.set("eval_duration", 70'000'000);
    done.set("prompt_eval_duration", 10'000'000);
    (void)c.write(chunk(done.dump() + "\n"));
    (void)c.write(chunk(""));
}

// ------------------------------------------------------------------ programs

namespace {
std::atomic<int> g_counter{0};
}

Ran run_program(const std::string& exe, const std::vector<std::string>& args, const EnvList& env, std::string_view in,
                std::chrono::milliseconds timeout) {
    const int n = g_counter.fetch_add(1);
    const fs::path dir = scratch_root() / "runs";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path fin = dir / std::format("{}.{}.in", test_pid(), n), fout = dir / std::format("{}.{}.out", test_pid(), n),
                   ferr = dir / std::format("{}.{}.err", test_pid(), n);
    write_file(fin, in);
    astrala::proc::SpawnOptions o;
    o.argv.push_back(exe);
    for (const auto& a : args) o.argv.push_back(a);
    for (const auto& [k, v] : env) o.env.set(k, v);
    o.in = astrala::proc::Stdio::file(fin);
    o.out = astrala::proc::Stdio::file(fout);
    o.err = astrala::proc::Stdio::file(ferr);
    Ran r;
    auto p = astrala::proc::Process::spawn(o);
    if (!p) {
        r.err = "spawn failed: " + p.error().message;
        return r;
    }
    auto st = p->wait_for(timeout);
    if (!st) {
        (void)p->stop(1s);
        r.code = -999;
    } else {
        r.code = st->returncode();
    }
    r.out = read_file(fout);
    r.err += read_file(ferr);
    fs::remove(fin, ec);
    fs::remove(fout, ec);
    fs::remove(ferr, ec);
    return r;
}

EnvList cli_env(const fs::path& home, const EnvList& extra) {
#if ASTRALA_WINDOWS
    const char* sysroot = std::getenv("SystemRoot");
    const std::string root = sysroot != nullptr ? sysroot : "C:\\Windows";
    EnvList e{{"PATH", root + "\\System32;" + root}, {"SystemRoot", root}, {"USERPROFILE", home.string()}, {"HOME", home.string()}};
#else
    EnvList e{{"PATH", "/usr/bin:/bin"}, {"HOME", home.string()}};
#endif
    std::error_code ec;
    fs::create_directories(home, ec);
    for (const auto& kv : extra) e.push_back(kv);
    return e;
}

namespace {
template <class F>
Ran inprocess(std::string_view in, F&& body) {
    const int n = g_counter.fetch_add(1);
    const fs::path dir = scratch_root() / "inproc";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path fin = dir / std::format("{}.in", n), fout = dir / std::format("{}.out", n), ferr = dir / std::format("{}.err", n);
    write_file(fin, in);
#if ASTRALA_WINDOWS
    const int i = ::_wopen(fin.c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    const int o = ::_wopen(fout.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    const int e = ::_wopen(ferr.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    Ran r;
    r.code = body(astrala::clitools::Io{i, o, e});
    ::_close(i);
    ::_close(o);
    ::_close(e);
#else
    const int i = ::open(fin.c_str(), O_RDONLY | O_CLOEXEC);
    const int o = ::open(fout.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    const int e = ::open(ferr.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    Ran r;
    r.code = body(astrala::clitools::Io{i, o, e});
    ::close(i);
    ::close(o);
    ::close(e);
#endif
    r.out = read_file(fout);
    r.err = read_file(ferr);
    return r;
}
}   // namespace

Ran run_cli_inprocess(const std::vector<std::string>& args, const astrala::clitools::Env& env, std::string_view in,
                      const astrala::clitools::Seams& seams) {
    return inprocess(in, [&](const astrala::clitools::Io& io) { return astrala::clitools::cli::run(args, env, io, {}, seams); });
}

Ran run_bridge_inprocess(const std::vector<std::string>& args, const astrala::clitools::Env& env, std::string_view in,
                         const astrala::clitools::Seams& seams) {
    return inprocess(in, [&](const astrala::clitools::Io& io) { return astrala::clitools::mcp_stdio::run(args, env, io, seams); });
}

// ------------------------------------------------------------------ HTTP client for tests

Json Got::json() const { return Json::parse(body).value_or(Json()); }

std::optional<Got> http(std::uint16_t port, std::string_view method, std::string_view path, std::string_view body,
                        const EnvList& headers) {
    static const nc::Client client(nc::Policy::local_owner());
    nc::Request req;
    req.method = std::string(method);
    req.url = std::format("http://127.0.0.1:{}{}", port, path);
    for (const auto& [k, v] : headers) req.headers.push_back({k, v});
    if (!body.empty()) {
        req.body = std::string(body);
        bool has_ct = false;
        for (const auto& [k, v] : headers) has_ct = has_ct || k == "Content-Type";
        if (!has_ct) req.headers.push_back({"Content-Type", "application/json"});
    }
    nc::Limits lim;
    lim.follow_redirects = false;
    lim.max_body = 64 * 1024 * 1024;
    lim.total_timeout = 60s;
    auto r = client.fetch(req, lim);
    if (!r) return std::nullopt;
    Got g{r->status, r->body, {}};
    for (const auto& h : r->headers) g.headers.emplace_back(h.name, h.value);
    return g;
}

// ------------------------------------------------------------------ the real server

namespace {
// True when static/index.html is in the server executable's folder or one above it (how the server finds its root).
bool server_has_root() {
    std::error_code ec;
    for (fs::path dir = fs::absolute(server_bin(), ec).parent_path(); !dir.empty(); dir = dir.parent_path()) {
        if (fs::is_regular_file(dir / "static" / "index.html", ec)) return true;
        if (dir == dir.root_path()) break;
    }
    return false;
}

EnvList server_env(const fs::path& root, const fs::path& data) {
    EnvList env{{"PATH", "/usr/bin:/bin"},
                {"HOME", (root / "home").string()},
                {"ASTRALA_DATA", data.string()},
                {"HF_HOME", (root / "hf").string()},
                {"TMPDIR", (root / "tmp").string()}};
    // A build folder outside the repo (the Linux Docker build) has no static/ above the server: name the repo as root.
    if (!server_has_root()) env.emplace_back("ASTRALA_ROOT", fs::path(ASTRALA_CLITOOLS_REPO).lexically_normal().string());
    return env;
}
}   // namespace

ServerProc::ServerProc(Options o) : o_(std::move(o)) {
    root_ = scratch(o_.name);
    data_ = root_ / "data";
    std::error_code ec;
    for (const char* d : {"data", "home", "hf", "tmp"}) fs::create_directories(root_ / d, ec);
    const Json cfg = Json::object(
        {{"settings", Json::object({{"idle_unload_seconds", 5}, {"default_model", "ollama::fake-native"}, {"disabled_tools", Json(Json::Array{"read_file"})}})},
         {"llama_app_imported", true},
         {"providers", Json::object({{"ollama", Json::object({{"kind", "ollama"}, {"name", "Ollama"},
                                                              {"url", std::format("http://127.0.0.1:{}", kOllamaPort)},
                                                              {"enabled", true}, {"api_key", ""}})}})}});
    write_file(data_ / "config.json", cfg.dump());
    write_file(data_ / "models.ini", "[*]\nfit-target = 1024\n");
    std::vector<std::string> args{"--no-load", "--port", std::to_string(o_.port)};
    EnvList env = server_env(root_, data_);
    if (o_.server_mode) {
        const fs::path toml = data_ / "astrala.toml";
        write_file(toml, std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n[scheduler]\nrequests_per_minute = 0\n"
                                     "per_user_concurrent = 4\nmax_concurrent_per_model = 4\n",
                                     o_.port));
        EnvList admin_env = env;
        admin_env.emplace_back("ASTRALA_ADMIN_PASSWORD", o_.admin_password);
        const Ran made = run_program(server_bin(), {"--config", toml.string(), "--create-admin", "admin@example.com"}, admin_env, {}, 120s);
        if (made.code != 0) {
            std::fprintf(stderr, "  create-admin failed (%d): %s %s\n", made.code, made.out.c_str(), made.err.c_str());
            return;
        }
        args = {"--no-load", "--port", std::to_string(o_.port), "--config", toml.string()};
    }
    astrala::proc::SpawnOptions so;
    so.argv.push_back(server_bin());
    for (const auto& a : args) so.argv.push_back(a);
    for (const auto& [k, v] : env) so.env.set(k, v);
    so.out = astrala::proc::Stdio::file(root_ / "server.log", true);
    so.err = astrala::proc::Stdio::to_stdout();
    auto p = astrala::proc::Process::spawn(so);
    if (!p) {
        std::fprintf(stderr, "  server spawn: %s\n", p.error().message.c_str());
        return;
    }
    proc_.emplace(std::move(*p));
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!proc_->running()) break;
        if (auto g = http(o_.port, "GET", "/healthz"); g && g->status == 200) {
            ok_ = true;
            return;
        }
        std::this_thread::sleep_for(200ms);
    }
    std::fprintf(stderr, "  server did not start:\n%s\n", log().c_str());
}

ServerProc::~ServerProc() {
    if (proc_) (void)proc_->stop(5s);
}

std::string ServerProc::base() const { return std::format("http://127.0.0.1:{}", o_.port); }

std::string ServerProc::log() const {
    const std::string l = read_file(root_ / "server.log");
    return l.size() > 4000 ? l.substr(l.size() - 4000) : l;
}

Session::Session(std::uint16_t port, std::string email, std::string password) : port_(port) {
    auto g = http(port_, "POST", "/auth/login", Json::object({{"email", email}, {"password", password}}).dump());
    if (!g || g->status != 200) {
        std::fprintf(stderr, "  login %s: %d %s\n", email.c_str(), g ? g->status : 0, g ? g->body.substr(0, 300).c_str() : "");
        return;
    }
    for (const auto& [k, v] : g->headers) {
        if (k != "set-cookie") continue;
        // one or several cookies joined; keep name=value pairs
        std::string_view rest = v;
        const auto semi = rest.find(';');
        const std::string pair(rest.substr(0, semi));
        if (pair.find('=') != std::string::npos) cookie_ += (cookie_.empty() ? "" : "; ") + pair;
    }
    auto me = http(port_, "GET", "/api/me", {}, {{"Cookie", cookie_}});
    if (!me || me->status != 200) return;
    csrf_ = std::string(me->json()["csrf"].string_or(""));
    ok_ = !csrf_.empty();
}

std::optional<Got> Session::r(std::string_view method, std::string_view path, const Json& body) {
    return http(port_, method, path, body.is_null() ? std::string() : body.dump(), {{"Cookie", cookie_}, {"X-CSRF-Token", csrf_}});
}

// ------------------------------------------------------------------ TLS

bool make_certs(const fs::path& dir, std::string_view dns_name) {
    write_file(dir / "ca.cnf", std::format("[req]\ndistinguished_name=dn\n[dn]\n[ca]\nbasicConstraints=critical,CA:TRUE\n"
                                           "keyUsage=critical,keyCertSign,cRLSign\n[leaf]\nbasicConstraints=critical,CA:FALSE\n"
                                           "keyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n"
                                           "subjectAltName=DNS:{}\n",
                                           dns_name));
    const std::string d = dir.string();
#if ASTRALA_WINDOWS
    const std::string ssl = beside_test("openssl.exe");   // the MSYS2 CLANG64 openssl.exe, copied next to the tests
    const EnvList env{};
#else
    const std::string ssl = "/usr/bin/openssl";
    const EnvList env{{"PATH", "/usr/bin:/bin"}};
#endif
    auto ok = [&](const std::vector<std::string>& a) { return run_program(ssl, a, env).code == 0; };
    return ok({"req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", d + "/ca.key", "-out", d + "/ca.pem", "-days", "2",
               "-subj", "/CN=Astrala NP06 Test CA", "-config", d + "/ca.cnf", "-extensions", "ca"}) &&
           ok({"req", "-newkey", "rsa:2048", "-nodes", "-keyout", d + "/leaf.key", "-out", d + "/leaf.csr", "-subj",
               "/CN=" + std::string(dns_name), "-config", d + "/ca.cnf"}) &&
           ok({"x509", "-req", "-in", d + "/leaf.csr", "-CA", d + "/ca.pem", "-CAkey", d + "/ca.key", "-CAserial", d + "/ca.srl", "-CAcreateserial", "-out",
               d + "/leaf.pem", "-days", "2", "-extfile", d + "/ca.cnf", "-extensions", "leaf"});
}

astrala::clitools::Seams tls_seams(std::uint16_t port, const fs::path& ca) {
    astrala::clitools::Seams s;
    const auto lo = nc::parse_ip("127.0.0.1");
    s.net.connect_override = [lo, port](const nc::IpAddress&, std::uint16_t) -> std::optional<nc::Endpoint> {
        return nc::Endpoint{*lo, port};
    };
    s.net.ca_file = ca.string();
    return s;
}

}   // namespace tt

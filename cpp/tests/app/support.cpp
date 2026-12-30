#include "support.hpp"

#include "http/tsock.hpp"   // POSIX sockets / Winsock

#if ASTRALA_WINDOWS
#include <process.h>   // _getpid
#else
#include <unistd.h>
#endif

#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>

#include "astrala/app/services.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include <cerrno>

#include "internal.hpp"
#include "first_cleanup.hpp"
#include "test.hpp"

namespace astrala::testing {

namespace stdfs = std::filesystem;

std::string scratch_base() { return ASTRALA_APP_SCRATCH; }
std::string repo_root() { return stdfs::weakly_canonical(ASTRALA_APP_ROOT).string(); }

std::string HttpReply::header(std::string_view name) const {
    const std::string lower = text::to_lower_ascii(name);
    for (const auto& [k, v] : headers) {
        if (k == lower) return v;
    }
    return {};
}

Json HttpReply::json() const {
    auto parsed = Json::parse(body);
    return parsed ? std::move(*parsed) : Json();
}

std::string HttpReply::jstr(std::string_view key) const {
    const Json j = json();
    const Json* v = j.find(key);
    return v != nullptr && v->is_string() ? v->str() : std::string();
}

namespace {

std::string dechunk(std::string_view in) {
    std::string out;
    while (!in.empty()) {
        const auto eol = in.find("\r\n");
        if (eol == std::string_view::npos) break;
        const auto size = text::parse_int<std::size_t>(text::trim(in.substr(0, in.find_first_of(";\r"))), 16);
        if (!size || *size == 0) break;
        in.remove_prefix(eol + 2);
        out.append(in.substr(0, *size));
        in.remove_prefix(std::min(in.size(), *size + 2));
    }
    return out;
}

}   // namespace

HttpReply http_request(std::uint16_t port, std::string_view method, std::string_view target, std::string_view body,
                       std::string_view head_extra, bool add_host) {
    HttpReply reply;
    struct Sock {   // the socket, closed with the call that matches it (closesocket on Windows)
        int fd;
        ~Sock() {
            if (fd >= 0) tsock::close(fd);
        }
        [[nodiscard]] int get() const { return fd; }
        [[nodiscard]] bool valid() const { return fd >= 0; }
    } s{tsock::socket(AF_INET, SOCK_STREAM, 0)};
    if (!s.valid()) return reply;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
    sockaddr_storage storage{};
    std::memcpy(&storage, &to, sizeof to);
    if (tsock::connect(s.get(), static_cast<const sockaddr*>(static_cast<const void*>(&storage)), sizeof to) != 0) return reply;
#if ASTRALA_WINDOWS
    const DWORD tv = 20000;   // Winsock: milliseconds
#else
    timeval tv{20, 0};
#endif
    tsock::setsockopt(s.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    // The server may answer (e.g. 413) and close while we are still sending: no SIGPIPE, and an EPIPE/ECONNRESET
    // while sending just means "stop sending and read the response that is already there".
#if ASTRALA_MACOS
    int one = 1;
    ::setsockopt(s.get(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    constexpr int kSendFlags = tsock::kNoSignal;   // MSG_NOSIGNAL on Linux; 0 on macOS (SO_NOSIGPIPE) and Windows
    std::string req = std::format("{} {} HTTP/1.1\r\n", method, target);
    if (add_host) req += std::format("Host: 127.0.0.1:{}\r\n", port);
    req += "Connection: close\r\n";
    req += head_extra;
    if ((!body.empty() || method == "POST" || method == "PUT") && head_extra.find("Content-Length") == std::string_view::npos &&
        head_extra.find("Transfer-Encoding") == std::string_view::npos) {
        req += std::format("Content-Length: {}\r\n", body.size());
        if (head_extra.find("Content-Type") == std::string_view::npos) req += "Content-Type: application/json\r\n";
    }
    req += "\r\n";
    req += body;
    for (std::size_t sent = 0; sent < req.size();) {
        const auto n = tsock::send(s.get(), req.data() + sent, req.size() - sent, kSendFlags);   // never SIGPIPE (see above)
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;   // EPIPE / ECONNRESET: the server answered early (413); read what it sent
        sent += static_cast<std::size_t>(n);
    }
    std::string raw;
    char buf[16384];
    while (true) {
        const auto n = tsock::recv(s.get(), buf, sizeof buf, 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    const auto end = raw.find("\r\n\r\n");
    if (end == std::string::npos) return reply;
    const auto lines = text::split(std::string_view(raw).substr(0, end), "\r\n");
    if (lines.empty()) return reply;
    const auto parts = text::split(lines[0], " ");
    if (parts.size() >= 2) reply.status = text::parse_int<int>(parts[1]).value_or(0);
    bool chunked = false;
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const auto colon = lines[i].find(':');
        if (colon == std::string_view::npos) continue;
        std::string name = text::to_lower_ascii(lines[i].substr(0, colon));
        std::string value(text::trim(lines[i].substr(colon + 1)));
        if (name == "transfer-encoding" && text::to_lower_ascii(value) == "chunked") chunked = true;
        reply.headers.emplace_back(std::move(name), std::move(value));
    }
    const std::string_view rest = std::string_view(raw).substr(end + 4);
    reply.body = chunked ? dechunk(rest) : std::string(rest);
    return reply;
}

std::mutex& disabled_mutex() {
    static std::mutex m;
    return m;
}
std::vector<std::string>& disabled_ids() {
    static std::vector<std::string> ids;   // guarded by disabled_mutex()
    return ids;
}

namespace {

class FakeAuth final : public app::AuthService {
public:
    explicit FakeAuth(std::optional<app::Principal> p) : principal_(std::move(p)) {}
    Result<std::optional<app::Principal>> authenticate(const app::Context&) override { return principal_; }
    // Item 32: the stand-in store: an id listed in g_disabled_ids is a disabled account.
    Result<std::optional<app::Principal>> refresh(const app::Principal& p) override {
        std::lock_guard lock(disabled_mutex());
        if (std::ranges::find(disabled_ids(), p.id) != disabled_ids().end()) return std::optional<app::Principal>();
        return std::optional<app::Principal>(p);
    }
    bool credential_checks_out(const app::Context&) override { return principal_.has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override {
        return Json::object({{"id", p.id}, {"role", std::string(app::role_name(p.role))}});
    }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view) const override { return fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}

private:
    std::optional<app::Principal> principal_;
};

std::atomic<int> g_counter{0};

}   // namespace

TestApp::TestApp(TestAppOptions options) {
    folder_ = std::format("{}/{}-{}-{}", options.scratch.empty() ? scratch_base() : options.scratch, options.name,
#if ASTRALA_WINDOWS
                          ::_getpid(),
#else
                          ::getpid(),
#endif
                          g_counter.fetch_add(1));
    std::error_code ec;
    stdfs::remove_all(folder_, ec);
    stdfs::create_directories(folder_, ec);
    Json cfg = options.config;
    if (!cfg.contains("mode")) cfg.set("mode", options.mode);
    if (options.mode == "server" && !cfg.contains("server"))
        cfg.set("server", Json::object({{"allow_insecure_http", true}}));
    auto config = app::config_from_json(std::move(cfg), "");
    if (!config) {
        error_ = config.error().message;
        return;
    }
    app::Paths paths = app::resolve_paths(repo_root());
    paths.data = folder_ + "/data";
    paths.workspace = folder_ + "/workspace";
    paths.models = folder_ + "/models";
    for (auto* p : {&paths.chats_legacy, &paths.uploads, &paths.agents, &paths.runtime, &paths.logs, &paths.lora, &paths.kb_files,
                    &paths.icons, &paths.backups}) {
        *p = paths.data + p->substr(p->rfind('/'));
    }
    paths.db_path = paths.data + "/astrala.db";
    paths.legacy_db_path = paths.data + "/orrery.db";
    paths.presets_path = paths.data + "/models.ini";
    paths.config_path = paths.data + "/config.json";
    paths.hf_hub = paths.data + "/models/hub";   // never the real data folder's model cache
    app::ServerArgs args;
    args.host = "127.0.0.1";
    args.port = 0;
    args.token = options.token;
    std::vector<const app::Feature*> features = options.features;
    // The stand-in auth is provided by a tiny feature that runs first.
    // The real sign-in package ("auth") brings its own AuthService: no stand-in then, unless a principal is forced.
    const bool real_auth = std::ranges::any_of(options.features, [](const app::Feature* f) { return f && f->name == "auth"; });
    if (options.principal || (options.mode == "server" && !real_auth)) {
        auto fake = std::make_shared<FakeAuth>(options.principal);
        auth_feature_ = std::make_unique<app::Feature>();
        auth_feature_->name = "test_auth";
        auth_feature_->order = -1;
        auth_feature_->install = [fake](app::Routes&, app::Services& svc) { return svc.provide<app::AuthService>(fake); };
        features.push_back(auth_feature_.get());
    }
    auto created = app::Application::create(std::move(*config), paths, args, features);
    if (!created) {
        error_ = created.error().message;
        return;
    }
    app_ = std::move(*created);
    if (options.listen) {
        if (auto st = app_->listen(); !st) {
            error_ = st.error().message;
            app_.reset();
            return;
        }
    }
    app_->startup();
    wait_first_cleanup(*app_);
}

TestApp::~TestApp() {
    // An audit write that failed must never pass silently in a test.
    if (app_) {
        if (auto* impl = dynamic_cast<app::ServicesImpl*>(&app_->services()); impl != nullptr && impl->audit_failures() != 0)
            ::astrala::test::report("audit", std::format("{} audit write(s) failed (see 'audit write ... failed' above)",
                                                         impl->audit_failures()), std::source_location::current());
    }
    if (app_) app_->shutdown();
    app_.reset();
}

HttpReply TestApp::get(std::string_view target, std::string_view head_extra) { return http_request(port(), "GET", target, {}, head_extra); }
HttpReply TestApp::post(std::string_view target, std::string_view body, std::string_view head_extra) {
    return http_request(port(), "POST", target, body, head_extra);
}
HttpReply TestApp::put(std::string_view target, std::string_view body, std::string_view head_extra) {
    return http_request(port(), "PUT", target, body, head_extra);
}
HttpReply TestApp::del(std::string_view target, std::string_view head_extra) { return http_request(port(), "DELETE", target, {}, head_extra); }

}   // namespace astrala::testing

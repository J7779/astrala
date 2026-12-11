// Port of tests/integration/test_lanserve.py (slice I3).
//
// Agents on the local network, end to end on a local-mode instance with the fake model backend: publish an agent,
// turn the LAN listener on (127.0.0.1 and, when this machine has one, a real LAN address), use the hosted page and
// the web-key API through it, check that nothing else is served there and that the main listener is unaffected,
// turn it off (the port closes), and start it from the environment / at boot.
//
// astrala.lanserve's BODY_LIMIT / DEFAULT_PORT / lan_addresses() are restated below (the C++ server's values are
// feat_publish/lanserve.hpp kBodyLimit / kDefaultPort, the same numbers); lan_addresses() reads getifaddrs.
#if !ASTRALA_WINDOWS
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <memory>
#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <poll.h>
#endif
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "kit/kit.hpp"
#include "http/tsock.hpp"

using namespace astrala::kit;

namespace {

constexpr std::size_t BODY_LIMIT = 512 * 1024;   // core.BODY_LIMIT
constexpr int DEFAULT_PORT = 8790;               // core.DEFAULT_PORT

struct LanAddr {
    std::string ip, iface;
    bool priv = false;
};

// core.lan_addresses(): IPv4 addresses other than loopback, link-local, unspecified and multicast.
std::vector<LanAddr> lan_addresses() {
    std::vector<LanAddr> out;
#if ASTRALA_WINDOWS
    return out;   // getifaddrs is POSIX: test_real_lan_address is skipped on Windows
#else
    std::set<std::string> seen;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* p = list; p != nullptr; p = p->ifa_next) {
        if (p->ifa_addr == nullptr || p->ifa_addr->sa_family != AF_INET) continue;
        const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ifa_addr);
        const std::uint32_t a = ntohl(sin->sin_addr.s_addr);
        const unsigned b0 = a >> 24, b1 = (a >> 16) & 0xFF;
        if (b0 == 127 || (b0 == 169 && b1 == 254) || a == 0 || (b0 >= 224 && b0 <= 239)) continue;
        char buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf);
        if (!seen.insert(buf).second) continue;
        const bool priv = b0 == 10 || (b0 == 172 && b1 >= 16 && b1 <= 31) || (b0 == 192 && b1 == 168) ||
                          (b0 == 198 && (b1 == 18 || b1 == 19)) || (b0 == 192 && b1 == 0 && ((a >> 8) & 0xFF) == 0);
        out.push_back({buf, p->ifa_name != nullptr ? p->ifa_name : "", priv});
    }
    freeifaddrs(list);
    std::ranges::sort(out, [](const LanAddr& x, const LanAddr& y) {
        return std::make_tuple(!x.priv, !x.iface.starts_with("en"), x.iface, x.ip) <
               std::make_tuple(!y.priv, !y.iface.starts_with("en"), y.iface, y.ip);
    });
    return out;
#endif
}

// socket.create_connection((host, port), timeout=1) fails.
bool closed(const std::string& host, std::uint16_t port) {
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return true;
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &sa.sin_addr);
#if ASTRALA_WINDOWS
    (void)tsock::set_nonblocking(fd);
    constexpr int kPending = EAGAIN;   // a non-blocking Winsock connect in progress (WSAEWOULDBLOCK)
#else
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    constexpr int kPending = EINPROGRESS;
#endif
    bool ok = false;
    if (tsock::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0) {
        ok = true;
    } else if (errno == kPending) {
        tsock::PollFd pf{fd, POLLOUT, 0};
        if (tsock::poll(&pf, 1, 1000) == 1) {
            int err = 0;
            tsock::socklen_type len = sizeof err;
            tsock::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
            ok = err == 0;
        }
    }
    tsock::close(fd);
    return !ok;
}

std::string html_unescape(std::string s) {
    static const std::vector<std::pair<std::string, std::string>> E{
        {"&quot;", "\""}, {"&#34;", "\""}, {"&#x27;", "'"}, {"&#39;", "'"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&amp;", "&"}};
    for (const auto& [from, to] : E) {
        for (std::size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
    }
    return s;
}

struct SiteFx {
    std::unique_ptr<FakeHttpServer> backend;
    stdfs::path data;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> c;
    Json agent;
    std::string secret;
    ~SiteFx() {
        if (srv) srv->stop();
        if (backend) backend->shutdown();
    }
};

SiteFx& site() {
    return fixture<SiteFx>("site", [] {
        auto s = std::make_shared<SiteFx>();
        const auto port = free_port();
        s->backend = fake::start("ollama", port);
        s->data = make_data("lanserve-int", {.providers = fake_provider_config({{"ollama", port}}), .lfm = false});
        s->srv = std::make_unique<Server>(s->data);
        s->srv->start();
        s->c = std::make_unique<Http>(s->srv->base(), HttpOptions{.timeout = 60});
        Http& c = *s->c;
        s->agent = c.post("/api/agents", {.json = J(R"({"name": "Shop Helper", "model": "ollama::fake-native", "tools_enabled": false,
                                                         "instructions": "Be brief."})")}).json();
        const std::string id = s->agent["id"].str();
        ASSERT_MSG(c.post("/api/publish/" + id + "/publish", {.json = J(R"({"note": "v1"})")}).status_code == 200, "publish");
        auto made = c.post("/api/publish/" + id + "/keys", {.json = J(R"({"name": "lan", "allowed_origins": ["http://kiosk.example"]})")});
        ASSERT_MSG(made.status_code == 201, made.text);
        auto page = c.post("/api/publish/" + id + "/keys", {.json = J(R"({"name": "page", "kind": "page"})")});
        ASSERT_MSG(page.status_code == 201, page.text);
        s->secret = made.json()["secret"].str();
        return s;
    });
}

Json enable(Http& c, Json body) {
    body.set("enabled", true);
    auto r = c.put("/api/lanserve", {.json = body});
    ASSERT_MSG(r.status_code == 200, r.text);
    Json st = r.json();
    CHECK(st["running"].truthy() && st["enabled"].truthy() && !st["error"].truthy());
    return st;
}

std::uint16_t port_of(const std::string& base) {
    return static_cast<std::uint16_t>(std::stoi(base.substr(base.rfind(':') + 1)));
}

void check_surface(const std::string& base, const std::string& host_header, const std::string& secret) {
    HttpOptions ho{.timeout = 60};
    if (!host_header.empty()) ho.headers = {{"host", host_header}};
    Http lan(base, ho);
    const Json hi = J(R"({"message": "hi", "stream": false})");
    CHECK_EQ(lan.get("/healthz").json(), J(R"({"ok": true})"));
    auto page = lan.get("/a/shop-helper", {.headers = {{"accept", "text/html"}}});
    CHECK(page.status_code == 200 && page.text.contains("Shop Helper") && page.headers.value("content-security-policy").contains("nonce-"));
    for (const char* asset : {"/static/js/pub-chat.js", "/static/js/md.js", "/static/js/core.js", "/static/css/tokens.css",
                              "/static/css/publish.css", "/static/widget.js", "/static/vendor/fonts/roboto-flex.woff2"}) {
        ASSERT_MSG(lan.get(asset).status_code == 200, asset);
    }
    // the hosted page's own flow: bootstrap token -> session token -> streamed reply
    std::smatch m;
    REQUIRE(std::regex_search(page.text, m, std::regex(R"re(data-config="([^"]+)")re")));
    const Json cfg = J(html_unescape(m[1].str()));
    const std::string origin = host_header.empty() ? base : "http://" + host_header;
    auto sess = lan.post("/api/pub/session", {.json = Json::object(),
                                              .headers = {{"authorization", "Bearer " + cfg["boot"].str()}, {"origin", origin}}});
    ASSERT_MSG(sess.status_code == 200, sess.text);
    const std::string ws = sess.json()["token"].str();
    auto r = lan.post("/api/pub/chat", {.json = hi, .headers = {{"authorization", "Bearer " + ws}, {"origin", origin}}});
    ASSERT_MSG(r.status_code == 200 && r.json()["reply"] == Json("Hello from fake-native on ollama."), r.text);
    // web key: native and OpenAI-compatible
    const Header K{"authorization", "Bearer " + secret};
    r = lan.post("/api/pub/chat", {.json = J(R"({"message": "hi", "stream": false, "user": "lan-1"})"), .headers = {K}});
    CHECK(r.status_code == 200 && r.json()["reply"].str().contains("fake-native"));
    auto o = lan.post("/v1/chat/completions", {.json = J(R"({"model": "shop-helper", "messages": [{"role": "user", "content": "hi"}]})"),
                                               .headers = {K}});
    ASSERT_MSG(o.status_code == 200 && o.json()["choices"][0]["message"]["content"].str().contains("fake-native"), o.text);
    // CORS exactly as the key's allowed origins say
    auto ok = lan.post("/api/pub/chat", {.json = hi, .headers = {K, {"origin", "http://kiosk.example"}}});
    auto bad = lan.post("/api/pub/chat", {.json = hi, .headers = {K, {"origin", "http://evil.example"}}});
    CHECK(ok.status_code == 200 && ok.headers.value("access-control-allow-origin") == "http://kiosk.example");
    CHECK_EQ(bad.status_code, 403);
    // nothing else exists here
    for (const std::string path : {"/", "/api/status", "/api/chats", "/api/settings", "/api/lanserve", "/v1/models",
                                   "/static/js/app.js", "/static/index.html", "/api/agents", "/api/publish/x",
                                   "/ollama/api/tags", "/auth/login"}) {
        ASSERT_MSG(lan.get(path).status_code == 404, path);
        ASSERT_MSG(lan.get(path, {.headers = {K}}).status_code == 404, path);
    }
    CHECK_EQ(lan.post("/api/chats", {.json = Json::object()}).status_code, 404);
    CHECK_EQ(lan.put("/api/lanserve", {.json = J(R"({"enabled": false})")}).status_code, 404);
    // never the local owner: no key = refused (on loopback the owner needs none)
    CHECK_EQ(lan.post("/v1/chat/completions", {.json = J(R"({"model": "ollama::fake-native", "messages": [{"role": "user", "content": "x"}]})")}).status_code,
             401);
    CHECK_EQ(lan.post("/api/pub/chat", {.json = J(R"({"message": "hi"})")}).status_code, 401);
    // DNS rebinding: a foreign name is refused
    CHECK_EQ(lan.get("/a/shop-helper", {.headers = {{"host", std::format("evil.example:{}", port_of(base))}}}).status_code, 403);
    // request size: capped before the app reads it
    auto big = lan.post("/api/pub/chat", {.content = std::string(BODY_LIMIT + 10, 'x'),
                                          .headers = {K, {"content-type", "application/json"}}});
    CHECK_EQ(big.status_code, 413);
}

}   // namespace

TEST(test_loopback_owner_works_without_a_key_on_the_main_listener) {
    Http& c = *site().c;
    auto r = c.post("/v1/chat/completions", {.json = J(R"({"model": "ollama::fake-native", "messages": [{"role": "user", "content": "x"}]})")});
    ASSERT_MSG(r.status_code == 200, "baseline: the owner needs no key on loopback");
}

TEST(test_settings_status_before_enabling) {
    const Json st = site().c->get("/api/lanserve").json();
    CHECK(st["available"].truthy() && !st["running"].truthy() && st["port"] == Json(DEFAULT_PORT) && st["interface"] == Json("all"));
    CHECK(ids(st["agents"], "slug") == std::vector<std::string>{"shop-helper"} && st["agents"][0]["page_enabled"].truthy());
    bool any = false;
    for (const auto& rule : st["allow_list"].items()) any = any || rule.str().contains("/api/pub/");
    CHECK(any);
}

TEST(test_validation) {
    auto& s = site();
    Http& c = *s.c;
    auto put = [&](const Json& b, std::vector<Header> h = {}) { return c.put("/api/lanserve", {.json = b, .headers = std::move(h)}).status_code; };
    CHECK_EQ(put(J(R"({"port": 80})")), 400);
    CHECK_EQ(put(J(R"({"port": "x"})")), 400);
    CHECK_EQ(put(obj({{"port", s.srv->port()}})), 400);
    CHECK_EQ(put(J(R"({"interface": "8.8.8.8"})")), 400);
    CHECK_EQ(put(J(R"({"interface": "not-an-ip"})")), 400);
    CHECK_EQ(put(J(R"({"extra_hosts": ["ok.lan", "bad name"]})")), 400);
    Json eleven = Json::array();
    for (int i = 0; i < 11; ++i) eleven.push_back("a.lan");
    CHECK_EQ(put(obj({{"extra_hosts", eleven}})), 400);
    // a cross-site page cannot switch it on
    CHECK_EQ(put(J(R"({"enabled": true})"), {{"origin", "http://evil.example"}}), 403);
}

TEST(test_busy_port_gives_a_clear_error) {
    const int blocker = tsock::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(blocker >= 0);
    struct Close {
        int fd;
        ~Close() { tsock::close(fd); }
    } closer{blocker};
#if ASTRALA_WINDOWS
    int one = 1;   // as a bound POSIX port: nobody else may bind it
    (void)tsock::setsockopt(blocker, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#endif
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(tsock::bind(blocker, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0);
    REQUIRE(tsock::listen(blocker, 1) == 0);
    tsock::socklen_type len = sizeof sa;
    tsock::getsockname(blocker, reinterpret_cast<sockaddr*>(&sa), &len);
    const int port = ntohs(sa.sin_port);
    auto r = site().c->put("/api/lanserve", {.json = obj({{"enabled", true}, {"port", port}, {"interface", "127.0.0.1"}})});
    CHECK(r.status_code == 409 && r.json()["detail"].str().contains("already in use"));
    const Json st = site().c->get("/api/lanserve").json();
    CHECK(!st["running"].truthy() && !st["enabled"].truthy() && st["error"].str().contains("already in use"));
}

TEST(test_loopback_listener_serves_only_the_published_surface) {
    auto& s = site();
    Http& c = *s.c;
    const auto lport = free_port();
    const Json st = enable(c, obj({{"port", lport}, {"interface", "127.0.0.1"}, {"extra_hosts", arr({"kiosk.lan"})}}));
    CHECK_EQ(st["urls"][0], Json(std::format("http://127.0.0.1:{}", lport)));
    CHECK_EQ(st["agents"][0]["links"][0]["page"], Json(std::format("http://127.0.0.1:{}/a/shop-helper", lport)));
    check_surface(std::format("http://127.0.0.1:{}", lport), "", s.secret);
    check_surface(std::format("http://127.0.0.1:{}", lport), std::format("kiosk.lan:{}", lport), s.secret);   // a name the owner added
    // the main listener is unaffected
    CHECK(c.get("/api/status").status_code == 200 && c.get("/").status_code == 200);
    // off: the port closes
    auto r = c.put("/api/lanserve", {.json = J(R"({"enabled": false})")});
    CHECK(r.status_code == 200 && !r.json()["running"].truthy());
    CHECK(wait_for([&] { return closed("127.0.0.1", lport); }, 10));
    CHECK_EQ(c.get("/api/status").status_code, 200);
}

TEST(test_real_lan_address) {
#if ASTRALA_WINDOWS
    skip("the test's own LAN address listing (getifaddrs) is POSIX only");
#endif
    std::vector<LanAddr> addrs;
    for (auto& a : lan_addresses()) {
        if (a.priv) addrs.push_back(a);
    }
    if (addrs.empty()) skip("this machine has no private LAN IPv4 address");
    auto& s = site();
    const std::string ip = addrs[0].ip;
    Http& c = *s.c;
    const auto lport = free_port();
    Json st = enable(c, obj({{"port", lport}, {"interface", ip}}));
    CHECK(contains(st["urls"], Json(std::format("http://{}:{}", ip, lport))));
    check_surface(std::format("http://{}:{}", ip, lport), "", s.secret);
    ASSERT_MSG(closed("127.0.0.1", lport), "bound to the one address only");
    st = enable(c, obj({{"port", lport}, {"interface", "all"}}));
    check_surface(std::format("http://{}:{}", ip, lport), "", s.secret);
    CHECK_EQ(c.put("/api/lanserve", {.json = J(R"({"enabled": false})")}).json()["running"], Json(false));
    CHECK(wait_for([&] { return closed(ip, lport); }, 10));
}

TEST(test_enabled_setting_survives_a_restart_and_env_starts_it_headless) {
    auto& s = site();
    Http& c = *s.c;
    const auto lport = free_port();
    (void)enable(c, obj({{"port", lport}, {"interface", "127.0.0.1"}}));
    Server& srv = *s.srv;
    srv.stop();
    ASSERT_MSG(wait_for([&] { return closed("127.0.0.1", lport); }, 10), "stops with Astrala");
    srv.start();
    ASSERT_MSG(wait_for([&] { return !closed("127.0.0.1", lport); }, 10), "starts at boot when enabled");
    CHECK_EQ(http_get(std::format("http://127.0.0.1:{}/a/shop-helper", lport)).status_code, 200);
    CHECK_EQ(c.put("/api/lanserve", {.json = J(R"({"enabled": false})")}).status_code, 200);
    CHECK(wait_for([&] { return closed("127.0.0.1", lport); }, 10));
    // headless: ASTRALA_AGENTS_LAN on a second instance of the same data (main port differs)
    srv.stop();
    const auto eport = free_port();
    {
        Server other(s.data, {.env = {{"ASTRALA_AGENTS_LAN", std::to_string(eport)}, {"ASTRALA_AGENTS_LAN_HOST", "127.0.0.1"}}});
        other.start();
        CHECK(wait_for([&] { return !closed("127.0.0.1", eport); }, 10));
        const Json st = http_get(other.base() + "/api/lanserve").json();
        CHECK(st["running"].truthy() && st["from_env"].truthy() && st["port"] == Json(eport));
        CHECK_EQ(http_request("PUT", other.base() + "/api/lanserve", {.json = J(R"({"enabled": false})")}).status_code, 409);
        CHECK_EQ(http_get(std::format("http://127.0.0.1:{}/api/status", eport)).status_code, 404);
        other.stop();
    }
    CHECK(wait_for([&] { return closed("127.0.0.1", eport); }, 10));
    srv.start();
}

KIT_MAIN

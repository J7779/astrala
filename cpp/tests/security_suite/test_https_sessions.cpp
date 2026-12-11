// Port of tests/security/test_https_sessions.py (slice X1). HTTPS only and short sessions in server mode, against
// real servers on scratch data.
//
// - Behind a TLS proxy, a browser request the proxy reports as plain http is never served: page loads are redirected
//   to https, everything else is refused, and no cookie is set or honoured.
// - The forwarded-protocol header counts only from a trusted proxy.
// - The page is told the idle timeout; background polling (X-Astrala-Idle) is accepted and answered.
#include <algorithm>
#include <cctype>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

const std::vector<Header> HTTP{
    {"X-Forwarded-Proto", "http"}, {"X-Forwarded-Host", "ai.example.com"}, {"X-Forwarded-For", "203.0.113.9"}};
const std::vector<Header> HTTPS{
    {"X-Forwarded-Proto", "https"}, {"X-Forwarded-Host", "ai.example.com"}, {"X-Forwarded-For", "203.0.113.9"}};

std::vector<Header> with(std::vector<Header> base, std::initializer_list<Header> extra) {
    for (const auto& h : extra) base.push_back(h);
    return base;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// [a.strip().lower() for a in c.split(";")]
std::vector<std::string> attrs_of(std::string_view c) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const auto end = c.find(';', start);
        std::string part(c.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        const auto b = part.find_first_not_of(" \t\r\n");
        const auto e = part.find_last_not_of(" \t\r\n");
        out.push_back(lower(b == std::string::npos ? std::string() : part.substr(b, e - b + 1)));
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return out;
}

bool has(const std::vector<std::string>& v, std::string_view x) { return std::ranges::find(v, x) != v.end(); }

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

// A server-mode Astrala that believes a TLS proxy on loopback (this test plays the proxy). Its cookies are Secure
// and __Host- prefixed, which a plain-http test client would not send back, so the session cookie is carried by hand.
struct Proxied {
    std::unique_ptr<ServerMode> sm;
    std::unique_ptr<Http> http;
    std::vector<std::string> login_cookies;
    std::string cookie;

    Proxied() {
        sm = std::make_unique<ServerMode>("https-proxied");
        std::string toml = read_file(sm->toml);
        const auto at = toml.find("[server]\n");
        if (at == std::string::npos) throw std::runtime_error("no [server] section in astrala.toml");
        toml.replace(at, 9, "[server]\ntrusted_proxies = [\"127.0.0.1\"]\npublic_url = \"https://ai.example.com\"\n");
        write_file(sm->toml, toml + "[auth]\nsession_idle_minutes = 20\n");
        auto env = sm->env();
        env_set(env, "ASTRALA_ADMIN_PASSWORD", ADMIN_PW);
        const auto made = run_command(server_cmd({"--config", sm->toml.string(), "--create-admin", "admin@example.com"}),
                                      env, repo_root());
        if (made.returncode != 0) throw std::runtime_error(made.output);
        sm->server.start();
        http = std::make_unique<Http>(sm->base(), HttpOptions{.timeout = 30});
        const auto r = http->post("/auth/login",
                                  {.json = obj({{"email", "admin@example.com"}, {"password", std::string(ADMIN_PW)}}),
                                   .headers = with(HTTPS, {{"Origin", "https://ai.example.com"}})});
        if (r.status_code != 200) throw std::runtime_error(r.text);
        login_cookies = r.headers.get_all("set-cookie");
        std::vector<std::string> session;
        for (const auto& c : login_cookies)
            if (c.starts_with("__Host-astrala_session=")) session.push_back(c);
        if (session.empty()) throw std::runtime_error("no __Host-astrala_session cookie at login");
        cookie = session[0].substr(0, session[0].find(';'));
        http->cookies().clear();
    }

    Response get(std::string_view path, std::vector<Header> headers = {}, bool with_cookie = true) {
        if (with_cookie) headers.push_back({"Cookie", cookie});
        return http->get(path, {.headers = std::move(headers), .follow_redirects = false});
    }

    ~Proxied() {
        http.reset();
        sm->server.stop();
    }
};

Proxied& proxied() {
    if (server_bin().empty()) skip("no server binary");
    return fixture<Proxied>("proxied", [] { return std::make_shared<Proxied>(); });
}

ServerMode& direct() {
    if (server_bin().empty()) skip("no server binary");
    return fixture<ServerMode>("direct", [] {
        auto s = std::make_shared<ServerMode>("https-direct");
        s->start();
        return s;
    });
}

}   // namespace

TEST(test_plain_http_page_loads_are_redirected_to_https) {
    auto& p = proxied();
    for (const auto& [path, want] : std::vector<std::pair<std::string, std::string>>{
             {"/", "https://ai.example.com/"},
             {"/login?next=%2F", "https://ai.example.com/login?next=%2F"},
             {"/api/me", "https://ai.example.com/api/me"}}) {
        const auto r = p.get(path, HTTP, false);
        ASSERT_MSG(r.status_code == 308 && r.location() == want, std::format("{} {} {}", path, r.status_code, r.location()));
        CHECK(!r.headers.contains("set-cookie") && r.text.empty());
    }
}

TEST(test_plain_http_never_reaches_the_app_even_with_a_valid_session) {
    auto& p = proxied();
    const auto ok = p.get("/api/me", HTTPS);
    CHECK(ok.status_code == 200 && ok.json()["email"] == Json("admin@example.com"));
    auto r = p.get("/api/me", HTTP);
    CHECK(r.status_code == 308 && r.text.find("admin@example.com") == std::string::npos);
    const std::string csrf = ok.json()["csrf"].str();
    for (const auto& [method, path] : std::vector<std::pair<std::string, std::string>>{
             {"POST", "/auth/login"}, {"POST", "/api/admin/users"}, {"PUT", "/api/settings"}, {"DELETE", "/api/me/totp"}}) {
        r = p.http->request(method, path,
                            {.json = obj({{"email", "admin@example.com"}, {"password", std::string(ADMIN_PW)}}),
                             .headers = with(HTTP, {{"Cookie", p.cookie},
                                                    {"X-CSRF-Token", csrf},
                                                    {"Origin", "https://ai.example.com"}})});
        ASSERT_MSG(r.status_code == 403 && r.text.find("HTTPS is required") != std::string::npos,
                   std::format("{} {} {} {}", method, path, r.status_code, r.text.substr(0, 80)));
        CHECK(!r.headers.contains("set-cookie"));
    }
}

TEST(test_https_through_the_proxy_gets_secure_host_cookies_and_hsts) {
    auto& p = proxied();
    const auto r = p.get("/login", HTTPS, false);
    CHECK(r.status_code == 200 && r.headers.value("strict-transport-security").find("max-age=") != std::string::npos);
    auto cookies = r.headers.get_all("set-cookie");
    cookies.insert(cookies.end(), p.login_cookies.begin(), p.login_cookies.end());
    CHECK(cookies.size() >= 2);
    for (const auto& c : cookies) {
        const auto attrs = attrs_of(c);
        ASSERT_MSG(c.starts_with("__Host-") && has(attrs, "secure") && has(attrs, "httponly"), c);
    }
    std::string session;
    for (const auto& c : p.login_cookies)
        if (c.starts_with("__Host-astrala_session=")) {
            session = c;
            break;
        }
    CHECK(lower(session).find("max-age=43200") != std::string::npos);   // 12 hours, the absolute lifetime
}

TEST(test_health_checks_without_the_header_still_work) { CHECK_EQ(proxied().get("/healthz", {}, false).status_code, 200); }

// No trusted proxy configured: a client, even one on this machine, cannot make the server believe anything about
// the scheme or about its own address.
TEST(test_the_forwarded_header_is_ignored_from_an_untrusted_peer) {
    auto& d = direct();
    auto r = d.admin->http().get("/api/me", {.headers = HTTP, .follow_redirects = false});
    CHECK_EQ(r.status_code, 200);
    r = d.anon->http().get("/login", {.headers = {{"X-Forwarded-Proto", "https"}}});
    CHECK(!r.headers.contains("strict-transport-security"));   // a spoofed https claim earns nothing
    CHECK(std::ranges::all_of(r.headers.get_all("set-cookie"), [](const std::string& c) {
        return !has(attrs_of(c), "secure") && !c.starts_with("__Host-");
    }));
}

// Every attempt counts against the real peer address whatever X-Forwarded-For says.
TEST(test_a_local_client_cannot_dodge_the_sign_in_throttle_with_forged_addresses) {
    auto& d = direct();
    std::vector<int> codes;
    for (int i = 0; i < 40; ++i) {
        const auto r = d.anon->http().post(
            "/auth/login", {.json = obj({{"email", std::format("nobody{}@example.com", i)}, {"password", "wrong-password-1"}}),
                            .headers = {{"X-Forwarded-For", std::format("198.51.100.{}", i + 1)}}});
        codes.push_back(r.status_code);
    }
    std::string all;
    for (int c : codes) all += std::to_string(c) + " ";
    ASSERT_MSG(std::ranges::find(codes, 429) != codes.end(), all);
}

TEST(test_the_page_learns_the_idle_timeout_and_polling_is_answered) {
    auto& p = proxied();
    const auto page = p.get("/", HTTPS);
    CHECK(page.status_code == 200 &&
          replace_all(replace_all(page.text, "\":", "\": "), ":  ", ": ").find("\"session_idle_minutes\": 20") !=
              std::string::npos);
    CHECK_EQ(p.get("/api/me", with(HTTPS, {{"X-Astrala-Idle", "600"}})).status_code, 200);
    for (const std::string junk : {"-5", "1e9", "9999999999999999999999999999999999999999", "abc", ""})
        CHECK_EQ(p.get("/api/me", with(HTTPS, {{"X-Astrala-Idle", junk}})).status_code, 200);
}

KIT_MAIN

// Port of tests/unit/test_security_headers.py (astrala/security.py, astrala/web.py) onto astrala::app::security.
// See cpp/tests/PORTED_UNIT_UI.md. The template tests (test_templates_*, test_html_response_sets_csp_nonce_and_no_store)
// are covered by templates_match_jinja_fixtures in units_test.cpp and the pipeline tests; they are not repeated here.
#include <regex>

#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;

namespace {

Json J(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

Config cfg_of(std::string_view json = "{}") {
    auto c = config_from_json(J(json), "");
    if (!c) std::fprintf(stderr, "  config: %s\n", c.error().message.c_str());
    return c ? *c : Config{};
}

constexpr std::string_view kServer = R"({"mode": "server", "server": {"host": "0.0.0.0", "public_url": "https://ai.example.com"}})";
constexpr std::string_view kProxied = R"({"mode": "server", "server": {"host": "0.0.0.0", "public_url": "https://ai.example.com",
                                          "trusted_proxies": ["10.0.0.0/8", "127.0.0.1", "fd00::/8"]}})";

using SH = std::pair<std::string, std::string>;
using Hdrs = std::vector<std::pair<std::string, std::string>>;

http::Request req(std::string_view method = "GET", const Hdrs& headers = {}, std::string_view client = "203.0.113.5",
                  std::string_view scheme = "http") {
    http::RequestHead head;
    head.method = std::string(method);
    head.target = "/";
    head.raw_path = "/";
    for (const auto& [k, v] : headers) head.headers.add(k, v);
    http::Request r(std::move(head), "/", {}, std::string(client), client.empty() ? 0 : 50000, 0);
    r.set_listener("test", scheme == "https");
    return r;
}

std::string hdr(const http::Response& r, std::string_view name) { return std::string(r.headers().get_or(name, "")); }
bool has(const http::Response& r, std::string_view name) { return r.headers().contains(name); }

}   // namespace

// ------------------------------------------------------------------------ CSP

TEST(security_ported_nonce_is_fresh_and_urlsafe) {
    const std::string a = security::new_nonce(), b = security::new_nonce();
    CHECK(a != b);
    CHECK(std::regex_match(a, std::regex("[A-Za-z0-9_-]{22}")));
}

TEST(security_ported_csp_is_strict) {
    const std::string nonce = security::new_nonce();
    auto policy = security::csp(nonce);
    REQUIRE(policy.has_value());
    std::map<std::string, std::string> parts;
    std::string_view rest = *policy;
    while (!rest.empty()) {
        const auto semi = rest.find("; ");
        const std::string_view part = rest.substr(0, semi);
        const auto sp = part.find(' ');
        parts[std::string(part.substr(0, sp))] = std::string(part.substr(sp + 1));
        rest = semi == std::string_view::npos ? std::string_view() : rest.substr(semi + 2);
    }
    const std::map<std::string, std::string> want{
        {"default-src", "'self'"}, {"script-src", "'self' 'nonce-" + nonce + "'"}, {"style-src", "'self' 'unsafe-inline'"},
        {"img-src", "'self' data: blob:"}, {"font-src", "'self'"}, {"media-src", "'self' blob:"}, {"frame-src", "'self'"},
        {"connect-src", "'self'"}, {"object-src", "'none'"}, {"base-uri", "'none'"}, {"form-action", "'self'"},
        {"frame-ancestors", "'none'"}};
    CHECK(parts == want);
    CHECK(policy->find("unsafe-eval") == std::string::npos && parts["script-src"].find("unsafe-inline") == std::string::npos &&
          policy->find('*') == std::string::npos);
}

TEST(security_ported_csp_options_and_injection) {
    const std::string nonce = security::new_nonce();
    const std::vector<std::string> extra{"https://api.example.com", "wss://live.example.com:8443"};
    auto policy = security::csp(nonce, "'self' https://portal.example.com", extra);
    REQUIRE(policy.has_value());
    CHECK(policy->find("frame-ancestors 'self' https://portal.example.com") != std::string::npos);
    CHECK(policy->find("connect-src 'self' https://api.example.com wss://live.example.com:8443;") != std::string::npos);
    const std::string sixteen_x_quote = std::string(16, 'x') + "'";
    std::string spaced;
    for (int i = 0; i < 8; ++i) spaced += "a b";
    for (const std::string& bad_nonce : {std::string(), std::string("short"), std::string("abc; script-src *"), sixteen_x_quote, spaced})
        CHECK(!security::csp(bad_nonce).has_value());
    for (const std::string bad : {"https://a.example; script-src *", "'unsafe-inline'", "a b", "x\ny", ""}) {
        const std::vector<std::string> one{bad};
        CHECK(!security::csp(nonce, "'none'", one).has_value());
    }
    for (const std::string bad : {"'none'; script-src *", "x\r\ny", "", "'unsafe-inline'"}) CHECK(!security::csp(nonce, bad).has_value());
}

// -------------------------------------------------------------------- headers

TEST(security_ported_apply_headers_defaults) {
    http::Response r = http::Response::text("x");
    security::apply_headers(r, false);
    CHECK_EQ(hdr(r, "x-content-type-options"), std::string("nosniff"));
    CHECK_EQ(hdr(r, "referrer-policy"), std::string("same-origin"));
    CHECK_EQ(hdr(r, "cross-origin-opener-policy"), std::string("same-origin"));
    CHECK_EQ(hdr(r, "x-frame-options"), std::string("DENY"));
    for (const char* feature : {"camera", "geolocation", "payment", "usb"})
        CHECK(hdr(r, "permissions-policy").find(std::string(feature) + "=()") != std::string::npos);
    CHECK(hdr(r, "permissions-policy").find("microphone=(self)") != std::string::npos);
    CHECK(!has(r, "content-security-policy"));
    CHECK(!has(r, "strict-transport-security"));
}

TEST(security_ported_apply_headers_with_nonce_https_and_framing) {
    const std::string nonce = security::new_nonce();
    http::Response r = http::Response::text("x");
    security::apply_headers(r, true, "'none'", nonce);
    CHECK(hdr(r, "content-security-policy").find("'nonce-" + nonce + "'") != std::string::npos);
    CHECK(hdr(r, "strict-transport-security").starts_with("max-age=31536000"));
    http::Response framed = http::Response::text("x");
    security::apply_headers(framed, false, "'self'", nonce);
    CHECK(!has(framed, "x-frame-options"));
    CHECK(hdr(framed, "content-security-policy").find("frame-ancestors 'self'") != std::string::npos);
}

// --------------------------------------------------------------- proxy headers

TEST(security_ported_client_ip_ignores_forwarded_headers_from_strangers) {
    const Config server = cfg_of(kServer);
    CHECK_EQ(security::client_ip(req("GET", {{"X-Forwarded-For", "1.2.3.4"}}, "203.0.113.5"), server), std::string("203.0.113.5"));
    const Config proxied = cfg_of(kProxied);
    CHECK_EQ(security::client_ip(req("GET", {{"X-Forwarded-For", "1.2.3.4"}}, "203.0.113.5"), proxied), std::string("203.0.113.5"));
    CHECK_EQ(security::client_ip(req("GET", {}, ""), proxied), std::string(""));
}

TEST(security_ported_client_ip_rightmost_untrusted) {
    const Config cfg = cfg_of(kProxied);
    auto ip = [&](const Hdrs& h, std::string_view client) { return security::client_ip(req("GET", h, client), cfg); };
    CHECK_EQ(ip({{"X-Forwarded-For", "198.51.100.7"}}, "10.1.2.3"), std::string("198.51.100.7"));
    CHECK_EQ(ip({{"X-Forwarded-For", "127.0.0.1, 8.8.8.8, 198.51.100.7"}}, "10.1.2.3"), std::string("198.51.100.7"));
    CHECK_EQ(ip({{"X-Forwarded-For", "6.6.6.6, 198.51.100.7, 10.9.9.9"}}, "127.0.0.1"), std::string("198.51.100.7"));
    CHECK_EQ(ip({{"X-Forwarded-For", "6.6.6.6"}, {"X-Forwarded-For", "198.51.100.8"}}, "10.1.2.3"), std::string("198.51.100.8"));
    CHECK_EQ(ip({{"X-Forwarded-For", "10.3.3.3, 10.4.4.4"}}, "10.1.2.3"), std::string("10.3.3.3"));
    CHECK_EQ(ip({}, "10.1.2.3"), std::string("10.1.2.3"));
    CHECK_EQ(ip({{"X-Forwarded-For", "198.51.100.7:4711"}}, "10.1.2.3"), std::string("198.51.100.7"));
    CHECK_EQ(ip({{"X-Forwarded-For", "[2001:db8::7]:4711"}}, "fd00::1"), std::string("2001:db8::7"));
    CHECK_EQ(ip({{"X-Forwarded-For", "198.51.100.7"}}, "::ffff:10.1.2.3"), std::string("198.51.100.7"));
    CHECK_EQ(ip({{"X-Forwarded-For", "198.51.100.7, <script>"}}, "10.1.2.3"), std::string("10.1.2.3"));
    CHECK_EQ(ip({{"X-Forwarded-For", "evil, 10.4.4.4"}}, "10.1.2.3"), std::string("10.4.4.4"));
}

TEST(security_ported_scheme_and_host_only_from_trusted_proxy) {
    const Config cfg = cfg_of(kProxied);
    const Hdrs fwd{{"Host", "internal:8080"}, {"X-Forwarded-Proto", "https"}, {"X-Forwarded-Host", "ai.example.com"}};
    CHECK(security::request_scheme_host(req("GET", fwd, "10.1.2.3"), cfg) == SH("https", "ai.example.com"));
    CHECK(security::is_https(req("GET", fwd, "10.1.2.3"), cfg));
    CHECK(security::request_scheme_host(req("GET", fwd, "203.0.113.5"), cfg) == SH("http", "internal:8080"));
    CHECK(!security::is_https(req("GET", fwd, "203.0.113.5"), cfg));
    CHECK_EQ(security::request_scheme_host(req("GET", {{"Host", "h"}, {"X-Forwarded-Proto", "https, http"}}, "10.1.2.3"), cfg).first,
             std::string("http"));
    CHECK_EQ(security::request_scheme_host(req("GET", {{"Host", "h"}, {"X-Forwarded-Proto", "javascript"}}, "10.1.2.3"), cfg).first,
             std::string("http"));
    CHECK(security::request_scheme_host(req("GET", {{"Host", "LocalHost:8080"}}, "203.0.113.5", "https"), cfg_of()) ==
          SH("https", "localhost:8080"));
}

// ----------------------------------------------------------------------- origin

TEST(security_ported_origin_safe_methods_and_missing_origin) {
    const Config cfg = cfg_of(kServer);
    for (const char* m : {"GET", "HEAD", "OPTIONS"})
        CHECK(security::origin_allowed(req(m, {{"Host", "ai.example.com"}, {"Origin", "https://evil.test"}}), cfg));
    CHECK(security::origin_allowed(req("POST", {{"Host", "ai.example.com"}}), cfg));
    CHECK(!security::origin_allowed(req("POST", {{"Host", "ai.example.com"}, {"Sec-Fetch-Site", "cross-site"}}), cfg));
    CHECK(security::origin_allowed(req("POST", {{"Host", "ai.example.com"}, {"Sec-Fetch-Site", "same-origin"}}), cfg));
}

TEST(security_ported_origin_matching) {
    const Config cfg = cfg_of(kServer);
    const std::vector<std::tuple<const char*, const char*, bool>> cases{
        {"https://ai.example.com", "ai.example.com", true},
        {"https://ai.example.com", "internal:8080", true},
        {"https://AI.Example.com:443", "ai.example.com", true},
        {"http://localhost:8080", "localhost:8080", true},
        {"http://127.0.0.1:8080", "127.0.0.1:8080", true},
        {"http://[::1]:8080", "[::1]:8080", true},
        {"http://localhost:8080", "localhost:9090", false},
        {"http://localhost", "localhost:8080", false},
        {"https://evil.test", "ai.example.com", false},
        {"https://ai.example.com.evil.test", "ai.example.com", false},
        {"https://evil.test/ai.example.com", "ai.example.com", false},
        {"https://ai.example.com@evil.test", "ai.example.com", false},
        {"https://sub.ai.example.com", "ai.example.com", false},
        {"null", "ai.example.com", false},
        {"", "ai.example.com", false},
        {"file://", "ai.example.com", false},
        {"chrome-extension://abcdef", "ai.example.com", false},
        {"https://ai.example.com:8443", "ai.example.com", false},
    };
    for (const auto& [origin, host, ok] : cases)
        for (const char* m : {"POST", "PUT", "DELETE", "PATCH"}) {
            const bool got = security::origin_allowed(req(m, {{"Host", host}, {"Origin", origin}}), cfg);
            if (got != ok) std::fprintf(stderr, "  origin %s host %s %s: got %d\n", origin, host, m, got ? 1 : 0);
            CHECK(got == ok);
        }
}

TEST(security_ported_origin_local_mode) {
    const Config cfg = cfg_of();
    CHECK(security::origin_allowed(req("POST", {{"Host", "127.0.0.1:8080"}, {"Origin", "http://127.0.0.1:8080"}}), cfg));
    CHECK(!security::origin_allowed(req("POST", {{"Host", "127.0.0.1:8080"}, {"Origin", "http://localhost:8080"}}), cfg));
    CHECK(!security::origin_allowed(req("POST", {{"Host", "127.0.0.1:8080"}, {"Origin", "https://evil.test"}}), cfg));
}

// ------------------------------------------------------------------------- host

TEST(security_ported_host_local_mode_is_loopback_only) {
    const std::vector<std::pair<const char*, bool>> cases{
        {"localhost", true}, {"localhost:8080", true}, {"127.0.0.1:8080", true}, {"[::1]:8080", true}, {"LOCALHOST:8080", true},
        {"evil.test", false}, {"evil.test:8080", false}, {"192.168.1.20:8080", false}, {"localhost.evil.test", false},
        {"127.0.0.1.evil.test", false}, {"", false}, {"localhost:80:80", false}, {"localhost:abc", false},
        {"local host", false}, {"[::1", false}, {"0.0.0.0:8080", false},
    };
    const Config cfg = cfg_of();
    for (const auto& [host, ok] : cases) {
        const Hdrs h = *host != '\0' ? Hdrs{{"Host", host}} : Hdrs{};
        const bool got = security::host_allowed(req("GET", h), cfg);
        if (got != ok) std::fprintf(stderr, "  host '%s': got %d\n", host, got ? 1 : 0);
        CHECK(got == ok);
    }
}

TEST(security_ported_host_server_mode) {
    const Config cfg = cfg_of(kServer);
    auto allowed = [](std::string_view host, const Config& c, std::string_view client = "203.0.113.5") {
        return security::host_allowed(req("GET", {{"Host", std::string(host)}}, client), c);
    };
    CHECK(allowed("ai.example.com", cfg) && allowed("AI.example.com:443", cfg) && allowed("localhost:8080", cfg));
    CHECK(!allowed("evil.test", cfg) && !allowed("ai.example.com.evil.test", cfg) && !allowed("192.168.1.20:8080", cfg));
    const Config bound = cfg_of(R"({"mode": "server", "server": {"host": "192.168.1.20", "public_url": "https://ai.example.com"}})");
    CHECK(allowed("192.168.1.20:8080", bound) && !allowed("192.168.1.21:8080", bound));
    const Config lan = cfg_of(R"({"mode": "server", "server": {"host": "0.0.0.0"}})");
    CHECK(allowed("192.168.1.20:8080", lan) && allowed("[fd00::5]:8080", lan) && allowed("localhost", lan));
    CHECK(!allowed("box.lan:8080", lan) && !allowed("evil.test", lan));
    const Config proxied = cfg_of(kProxied);
    const Hdrs fwd{{"Host", "internal:8080"}, {"X-Forwarded-Host", "ai.example.com"}};
    CHECK(security::host_allowed(req("GET", fwd, "10.1.2.3"), proxied));
    CHECK(!security::host_allowed(req("GET", fwd, "203.0.113.5"), proxied));
    CHECK(!security::host_allowed(req("GET", {{"Host", "ai.example.com"}, {"X-Forwarded-Host", "evil.test"}}, "10.1.2.3"), proxied));
}

// Hostile client data for everything this package parses: cookie values, CSRF tokens, form and JSON bodies of the
// sign-in routes, `next` URLs, the idle header and credential headers. Truncation at every offset, oversized values,
// NULs, invalid UTF-8, and a fixed-seed mutation loop (run under ASan+UBSan in the sanitizer configuration).
#include <algorithm>
#include <cstdint>
#include <random>
#include <set>
#include <string>

#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;

namespace {
const std::set<int> kStatuses = {200, 303, 400, 401, 403, 404, 405, 409, 413, 415, 429};

struct Hostile {
    Site site;
    App app{site};
    Json alice = site.add_user("alice@example.com");
    std::string good_form_token;
    std::string session_raw;
    std::string csrf;
    Hostile() {
        Client c(app);
        auto page = c.get("/login");
        good_form_token = c.jar["astrala_form"];
        auto r = c.login("alice@example.com");
        session_raw = c.jar["astrala_session"];
        csrf = r.json()["csrf"].str();
    }
    Response send(const std::string& method, const std::string& path, std::string body, std::string ctype,
                  std::vector<std::pair<std::string, std::string>> headers) {
        Request r;
        r.method = method;
        const auto q = path.find('?');
        r.path = path.substr(0, q);
        if (q != std::string::npos) r.query = path.substr(q + 1);
        r.body = std::move(body);
        if (!ctype.empty()) r.headers.emplace_back("Content-Type", ctype);
        for (auto& h : headers) r.headers.push_back(std::move(h));
        return app.raw(std::move(r));
    }
};

std::string mutate(std::mt19937_64& rng, std::string s) {
    static const std::vector<std::string> inserts = {"\0", "\xff", "\xc3", "\xed\xa0\x80", "%", "%0", "%00", "%ff", "+", "&", "=",
                                                     "\"", "\\", "{", "}", "[", "]", ",", ":", "\n", "\r\n", ";", " ", "\x7f",
                                                     "\xef\xbb\xbf", "\xe2\x80\xa8", "//", "/../", "1e999", "-0", "null", "\\u0000",
                                                     "\\ud800", std::string(300, 'a')};
    const int ops = 1 + static_cast<int>(rng() % 4);
    for (int k = 0; k < ops; ++k) {
        const std::size_t pos = s.empty() ? 0 : static_cast<std::size_t>(rng() % (s.size() + 1));
        switch (rng() % 5) {
            case 0:
                s.insert(pos, inserts[rng() % inserts.size()]);
                break;
            case 1:
                if (!s.empty()) s.erase(pos == s.size() ? pos - 1 : pos, 1 + rng() % 4);
                break;
            case 2:
                if (!s.empty()) s[pos == s.size() ? pos - 1 : pos] = static_cast<char>(rng() % 256);
                break;
            case 3:
                s.resize(pos);
                break;
            default:
                s += s.substr(0, std::min<std::size_t>(s.size(), 64));
                break;
        }
    }
    return s;
}
}   // namespace

TEST(hostile_cookie_values) {
    Hostile h;
    std::vector<std::string> values = {"", "x", std::string(201, 'a'), std::string(5000, 'a'), std::string("\0", 1), "\xff\xfe",
                                       h.session_raw + std::string("\0", 1), "%" + h.session_raw, h.session_raw.substr(1),
                                       h.session_raw + "\\", "\"" + h.session_raw, h.session_raw + "x"};
    for (std::size_t i = 0; i < h.session_raw.size(); ++i) values.push_back(h.session_raw.substr(0, i));
    // Starlette's cookie parser strips spaces and surrounding quotes: these are the real token (as in Python).
    for (const std::string& v : {"\"" + h.session_raw + "\"", h.session_raw + " ", " " + h.session_raw, h.session_raw + ";"}) {
        CHECK_EQ(h.send("GET", "/api/me", {}, {}, {{"Cookie", "astrala_session=" + v}}).status, 200);
    }
    for (const std::string& v : values) {
        for (std::string_view name : {"astrala_session", "__Host-astrala_session", "ASTRALA_SESSION"}) {
            auto r = h.send("GET", "/api/me", {}, {}, {{"Cookie", std::string(name) + "=" + v}});
            CHECK_EQ(r.status, 401);
        }
    }
    // the real one in an oversized header is refused too (credential_checks_out) but must not crash authenticate
    auto ok = h.send("GET", "/api/me", {}, {}, {{"Cookie", "a=" + std::string(9000, 'b') + "; astrala_session=" + h.session_raw}});
    CHECK(ok.status == 200 || ok.status == 401);
    // two copies: the last one wins (Starlette); a planted first copy cannot shadow it
    CHECK_EQ(h.send("GET", "/api/me", {}, {}, {{"Cookie", "astrala_session=planted; astrala_session=" + h.session_raw}}).status, 200);
}

TEST(hostile_credential_headers) {
    Hostile h;
    std::vector<std::pair<std::string, std::string>> cases = {
        {"Authorization", "Bearer"}, {"Authorization", "Bearer "}, {"Authorization", "Bearer ak_"}, {"Authorization", "bearer ak_x"},
        {"Authorization", "Basic YWxpY2U6eA=="}, {"Authorization", "Bearer ak_" + std::string(5000, 'x')},
        {"Authorization", std::string("Bearer ak_\0x", 12)}, {"Authorization", "Bearer \xff\xfe"}, {"X-API-Key", "ak_"},
        {"X-API-Key", std::string(800, 'k')}, {"X-API-Key", "wk_x"}, {"X-Astrala-Key", "ws_x"}, {"Authorization", "Bearer wk_x"}};
    for (const auto& [name, value] : cases) {
        auto r = h.send("GET", "/api/me", {}, {}, {{name, value}});
        CHECK_EQ(r.status, 401);
        FakeContext ctx(Request{.method = "GET", .path = "/api/me", .query = {}, .headers = {{name, value}}, .body = {}}, h.app.services);
        CHECK(!h.site.core->credential_checks_out(ctx));
    }
    for (std::string idle : std::vector<std::string>{std::string("\0", 1), std::string(10000, '9'), "\xff", "-1", "1e3", "0x40", "\xd9\xa6\xd9\xa0"}) {
        auto r = h.send("GET", "/api/me", {}, {}, {{"Cookie", "astrala_session=" + h.session_raw}, {"X-Astrala-Idle", idle}});
        CHECK_EQ(r.status, 200);
    }
}

TEST(hostile_csrf_tokens) {
    Hostile h;
    const auto cookie = std::pair<std::string, std::string>{"Cookie", "astrala_session=" + h.session_raw};
    std::vector<std::string> tokens = {"", " ", h.csrf + " ", " " + h.csrf, h.csrf + std::string("\0", 1), std::string(5000, 'a'),
                                       "\xff", h.session_raw};
    for (std::size_t i = 0; i < h.csrf.size(); ++i) tokens.push_back(h.csrf.substr(0, i));
    for (std::size_t i = 0; i < h.csrf.size(); ++i) {
        std::string flipped = h.csrf;
        flipped[i] = flipped[i] == 'A' ? 'B' : 'A';
        tokens.push_back(flipped);
    }
    for (const std::string& t : tokens) {
        auto r = h.send("PUT", "/api/me/settings", "{}", "application/json", {cookie, {"X-CSRF-Token", t}});
        CHECK_EQ(r.status, 403);
    }
    CHECK_EQ(h.send("PUT", "/api/me/settings", "{}", "application/json", {cookie, {"X-CSRF-Token", h.csrf}}).status, 200);
}

TEST(hostile_sign_in_bodies_truncated_at_every_offset) {
    Hostile h;
    const std::string json = R"({"email": "alice@example.com", "password": "a perfectly fine passphrase", "next": "/chat/\u00fc?x=1", "totp": "123456"})";
    const std::string form = "email=alice%40example.com&password=a+perfectly+fine+passphrase&next=%2Fchat&form_token=" + h.good_form_token;
    const auto cookie = std::pair<std::string, std::string>{"Cookie", "astrala_form=" + h.good_form_token};
    for (std::size_t i = 0; i <= json.size(); ++i) {
        auto r = h.send("POST", "/auth/login", json.substr(0, i), "application/json", {});
        CHECK(kStatuses.contains(r.status));
        if (i < json.size()) CHECK(r.status != 200);
    }
    for (std::size_t i = 0; i <= form.size(); ++i) {
        auto r = h.send("POST", "/auth/login", form.substr(0, i), "application/x-www-form-urlencoded", {cookie});
        CHECK(kStatuses.contains(r.status));
        if (r.status == 303) CHECK(r.header("location").value_or("").starts_with("/"));
    }
}

TEST(hostile_sign_in_bodies) {
    Hostile h;
    const auto fc = std::pair<std::string, std::string>{"Cookie", "astrala_form=" + h.good_form_token};
    struct Case {
        std::string body, ctype;
        int status;
    };
    const std::vector<Case> cases = {
        {"[]", "application/json", 400}, {"\"x\"", "application/json", 400}, {"1", "application/json", 400},
        {"null", "application/json", 400}, {"{", "application/json", 400}, {std::string("{\"email\":\"a\0\"}", 13), "application/json", 400},
        {"\xef\xbb\xbf{}", "application/json", 400}, {"{\"email\": NaN}", "application/json", 400},
        {"{\"email\":\"\\ud800@example.com\",\"password\":\"x\"}", "application/json", 401},
        {"{\"email\":\"alice@example.com\",\"email\":\"bob@example.com\",\"password\":\"x\"}", "application/json", 401},
        {std::string(70000, ' '), "application/json", 413}, {"{\"a\":\"" + std::string(70000, 'x') + "\"}", "application/json", 413},
        {"   ", "application/json", 401}, {"{}", "Application/JSON; charset=utf-8", 401}, {"{}", "application/json-patch", 415},
        {"email=a&password=b", "application/x-www-form-urlencoded; charset=latin1", 403}, {"\xff=1", "application/x-www-form-urlencoded", 400},
        {"email=%ff&password=x&form_token=" + h.good_form_token, "application/x-www-form-urlencoded", 401},
        {"email=%&password=%%&form_token=" + h.good_form_token, "application/x-www-form-urlencoded", 401},
        {std::string(41, '&') + "x=1", "application/x-www-form-urlencoded", 400},   // parse_qs counts separators
        {std::string(39, '&') + "x=1", "application/x-www-form-urlencoded", 403},
        {[] { std::string s; for (int i = 0; i < 41; ++i) s += std::format("f{}=1&", i); return s; }(), "application/x-www-form-urlencoded", 400},
        {"form_token=" + h.good_form_token + "&form_token=wrong&email=alice%40example.com&password=x", "application/x-www-form-urlencoded", 403},
        {"email=alice%40example.com&password=a+perfectly+fine+passphrase&next=%2F%2Fevil.test&form_token=" + h.good_form_token,
         "application/x-www-form-urlencoded", 303},
        {"x", "multipart/form-data; boundary=x", 415}, {"x", "text/plain", 415},
    };
    for (const Case& c : cases) {
        auto r = h.send("POST", "/auth/login", c.body, c.ctype, {fc});
        CHECK_EQ(r.status, c.status);
        if (r.status == 303) CHECK_EQ(r.header("location").value_or(""), std::string("/"));
        if (r.content_type.starts_with("application/json") && r.status != 200) CHECK(r.json().contains("code"));
    }
    // a 401 page never echoes markup from the address it was sent
    auto r = h.send("POST", "/auth/login", "email=%3Cimg+src%3Dx%3E&password=x&form_token=" + h.good_form_token,
                    "application/x-www-form-urlencoded", {fc});
    CHECK_EQ(r.status, 401);
    CHECK(r.body.find("<img src=x>") == std::string::npos && r.body.find("&lt;img src=x&gt;") != std::string::npos);
    // declared length over the limit is refused before reading
    auto big = h.send("POST", "/auth/login", "{}", "application/json", {{"Content-Length", "99999999999999999999999"}});
    CHECK_EQ(big.status, 413);
}

TEST(hostile_admin_and_settings_bodies) {
    Site site;
    (void)site.add_user("admin@example.com", "admin");
    const std::string bob = site.add_user("bob@example.com")["id"].str();
    App app(site);
    Client c(app);
    REQUIRE(c.login("admin@example.com").status == 200);
    const auto hdr = c.csrf();
    std::mt19937_64 rng(20261209);
    const std::vector<std::pair<std::string, std::string>> targets = {
        {"PUT", "/api/admin/users/" + bob}, {"POST", "/api/admin/users"}, {"PUT", "/api/me/settings"}, {"PUT", "/api/me/password"},
        {"POST", "/api/admin/users/" + bob + "/reset-password"}, {"POST", "/auth/logout-all"}};
    const std::vector<std::string> seeds = {
        R"({"name": "Bob", "role": "builder", "disabled": false, "quota_tokens_day": 1000, "quota_requests_min": null, "email_verified": true})",
        R"({"email": "new@example.com", "name": "N", "role": "user", "password": "a perfectly fine passphrase"})",
        R"({"settings": {"theme": "dark", "n": [1, 2.5, {"x": null}]}})",
        R"({"current_password": "wrong", "new_password": "an even better passphrase"})", R"({"clear_totp": true})",
        R"({"keep_current": true})"};
    int statuses_ok = 0, total = 0;
    for (int round = 0; round < 1500; ++round) {
        const std::size_t t = static_cast<std::size_t>(rng() % targets.size());
        const std::string body = mutate(rng, seeds[t]);
        auto r = c.request(targets[t].first, targets[t].second, body, rng() % 8 == 0 ? "text/plain" : "application/json", hdr);
        ++total;
        statuses_ok += (kStatuses.contains(r.status) || r.status == 201) ? 1 : 0;
        if (c.get("/api/me").status != 200) {   // keep_current false / a password change: sign in again
            REQUIRE(c.login("admin@example.com").status == 200);
        }
    }
    CHECK_EQ(statuses_ok, total);
    CHECK_EQ(static_cast<long long>(*site.core->users().count_admins()), 1);   // the last admin survived every mutated request
}

TEST(hostile_mutated_sign_in_requests) {
    Hostile h;
    std::mt19937_64 rng(42);
    const std::string seeds[] = {
        R"({"email": "alice@example.com", "password": "a perfectly fine passphrase", "next": "/chat/42", "totp": "123456"})",
        "email=alice%40example.com&password=a+perfectly+fine+passphrase&next=%2Fchat%2F42&form_token=" + h.good_form_token,
    };
    std::size_t sessions_before = static_cast<std::size_t>(h.site.count("SELECT COUNT(*) n FROM auth_sessions"));
    int signed_in = 0;
    for (int round = 0; round < 3000; ++round) {
        const bool json = rng() % 2 == 0;
        const std::string body = mutate(rng, seeds[json ? 0 : 1]);
        std::vector<std::pair<std::string, std::string>> headers = {{"Cookie", "astrala_form=" + mutate(rng, h.good_form_token)}};
        if (rng() % 4 == 0) headers.emplace_back("Cookie", "astrala_session=" + mutate(rng, h.session_raw));
        auto r = h.send("POST", "/auth/login", body, json ? "application/json" : "application/x-www-form-urlencoded", headers);
        CHECK(kStatuses.contains(r.status));
        if (r.status == 200 || r.status == 303) {
            ++signed_in;
            if (r.status == 303) CHECK(r.header("location").value_or("").starts_with("/") && !r.header("location")->starts_with("//"));
            if (r.status == 200) {
                const std::string next(r.json()["next"].str());
                CHECK_EQ(fa::safe_next(next), next);
            }
        }
        if (round % 500 == 0) h.site.clock.advance(3600);   // keep the limiter from settling every outcome
        const std::string next = mutate(rng, "/chat/42?x=//y#z");
        const std::string safe = fa::safe_next(next);
        CHECK(safe == "/" || safe == next);
        CHECK(safe.starts_with("/") && !safe.starts_with("//") && safe.find('\\') == std::string::npos);
        (void)fa::idle_header_is_passive(mutate(rng, "1805"));
        (void)fa::normalize_email(Json(mutate(rng, "alice@example.com")));
        (void)fa::clean_name(Json(mutate(rng, "Alice Example")));
        (void)fa::loggable(mutate(rng, "provider-id"));
    }
    const auto sessions_after = static_cast<std::size_t>(h.site.count("SELECT COUNT(*) n FROM auth_sessions"));
    CHECK(sessions_after <= sessions_before + static_cast<std::size_t>(signed_in));
}

TEST(hostile_login_page_queries) {
    Hostile h;
    std::mt19937_64 rng(7);
    for (int round = 0; round < 800; ++round) {
        const std::string q = mutate(rng, "next=%2Fchat%2F42&error=bad_state&notice=idle");
        auto r = h.send("GET", "/login?" + q, {}, {}, {});
        CHECK_EQ(r.status, 200);
        CHECK(r.body.find("<script>") == std::string::npos || r.body.find("<script nonce=") != std::string::npos);
        CHECK(r.body.find("javascript:") == std::string::npos);
    }
}

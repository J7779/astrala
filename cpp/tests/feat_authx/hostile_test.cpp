// Hostile input and fixed-seed mutation loops: ID tokens, JWKS and discovery documents, token answers, callback
// parameters, invitation tokens and API key strings. The provider documents are recorded once from the fake provider
// and then served, mutated, from memory (OIDC::Options::transport), so the loops run without a network.
#include <format>
#include <map>
#include <random>
#include <set>

#include "astrala/crypto/hash.hpp"
#include "rig.hpp"
#include "test.hpp"

using namespace axtest;
using astrala::Json;
namespace ax = astrala::feat_authx;

namespace {

constexpr std::uint32_t kSeed = 0x5EED18;

// The codes a sign-in may fail with (oidc.py's AuthError codes).
const std::set<std::string> kCodes{"bad_state", "bad_nonce", "bad_id_token", "bad_userinfo", "token_exchange_failed",
                                   "provider_error", "provider_unreachable", "provider_misconfigured", "email_required",
                                   "email_unverified", "domain_not_allowed", "tenant_not_allowed", "link_refused",
                                   "not_provisioned", "account_disabled", "unknown_provider", "bad_callback"};

std::string mutate(std::string s, std::mt19937& rng) {
    static const std::string specials[] = {"\0", "\xff", "\xc3", "\"", "\\", "{", "}", "[", "]", ".", "=", "-", "_", "%00",
                                           "\n", ",", ":", "null", "1e999", "-0", "\xed\xa0\x80", "\\u0000", "\\ud800"};
    const int ops = 1 + static_cast<int>(rng() % 3);
    for (int i = 0; i < ops; ++i) {
        const std::size_t at = s.empty() ? 0 : rng() % (s.size() + 1);
        switch (rng() % 8) {
            case 0:
                if (!s.empty() && at < s.size()) s[at] = static_cast<char>(s[at] ^ (1 << (rng() % 8)));
                break;
            case 1: s.insert(at, 1, static_cast<char>(rng() % 256)); break;
            case 2:
                if (at < s.size()) s.erase(at, 1 + rng() % std::min<std::size_t>(8, s.size() - at));
                break;
            case 3: s.resize(at); break;
            case 4: {
                const std::size_t len = s.empty() ? 0 : rng() % std::min<std::size_t>(64, s.size() + 1);
                const std::size_t from = s.size() > len ? rng() % (s.size() - len + 1) : 0;
                s.insert(at, s.substr(from, len));
                break;
            }
            case 5: {
                const auto& sp = specials[rng() % std::size(specials)];
                s.insert(at, sp.empty() ? std::string(1, '\0') : sp);
                break;
            }
            case 6:
                if (at < s.size()) s[at] = "AZaz09-_.=+/"[rng() % 12];
                break;
            default: s.append(std::string(rng() % 3 == 0 ? 70000 : 5, static_cast<char>('a' + rng() % 26))); break;
        }
    }
    return s;
}

std::string mutate_json(const std::string& doc, std::mt19937& rng) {
    // Half the time a structural change that still parses (key swaps, type swaps), half raw byte mutation.
    if (rng() % 2 == 0) return mutate(doc, rng);
    auto j = Json::parse(doc).value_or(Json());
    if (!j.is_object()) return doc;
    static const Json replacements[] = {Json(), Json(true), Json(0), Json(-1), Json(1e308), Json(""), Json("x"), Json::array(),
                                        Json::object(), Json("http://10.0.0.1/x"), Json("https://evil.example/jwks"),
                                        Json(std::string(5000, 'k'))};
    std::vector<std::string> keys;
    for (const auto& [k, v] : j.members()) keys.push_back(k);
    if (keys.empty()) return doc;
    const std::string& k = keys[rng() % keys.size()];
    if (rng() % 4 == 0) {
        j.erase(k);
    } else if (rng() % 3 == 0 && j[k].is_array() && j[k].size() > 0) {
        Json first = j[k][0];
        if (first.is_object()) {
            std::vector<std::string> inner;
            for (const auto& [ik, iv] : first.members()) inner.push_back(ik);
            if (!inner.empty()) first.set(inner[rng() % inner.size()], replacements[rng() % std::size(replacements)]);
        }
        Json arr = Json::array();
        arr.push_back(first);
        for (std::size_t i = 1; i < j[k].size(); ++i) arr.push_back(j[k][i]);
        j.set(k, std::move(arr));
    } else {
        j.set(k, replacements[rng() % std::size(replacements)]);
    }
    return j.dump();
}

// Serves the recorded provider answers, mutating the one named.
struct Recorded {
    std::map<std::string, std::string> bodies;   // path -> body
    std::map<std::string, int> statuses;
};

ax::Transport recording(Recorded& rec) {
    return [&rec](std::string_view method, std::string_view url, const std::vector<astrala::netclient::Header>& headers,
                  std::string_view body) -> astrala::Result<ax::HttpAnswer> {
        std::string extra;
        for (const auto& h : headers) extra += h.name + ": " + h.value + "\r\n";
        const std::string path = path_of(url);
        auto r = astrala::testing::http_request(kIdpPort, method, path, body, extra);
        if (r.status == 0) return std::unexpected(astrala::Error{"io", "no answer"});
        const std::string key = path.substr(0, path.find('?'));
        rec.bodies[key] = r.body;
        rec.statuses[key] = r.status;
        return ax::HttpAnswer{r.status, r.body};
    };
}

ax::Transport replaying(const Recorded& rec, std::string target, std::function<std::string()> make) {
    return [&rec, target = std::move(target), make = std::move(make)](
               std::string_view, std::string_view url, const std::vector<astrala::netclient::Header>&,
               std::string_view) -> astrala::Result<ax::HttpAnswer> {
        const std::string path = path_of(url);
        const std::string key = path.substr(0, path.find('?'));
        auto it = rec.bodies.find(key);
        if (it == rec.bodies.end()) return std::unexpected(astrala::Error{"io", "not recorded"});
        return ax::HttpAnswer{rec.statuses.at(key), key == target ? make() : it->second};
    };
}

struct Captured {
    Recorded rec;
    std::string nonce;
    std::string id_token;
};

// One good round trip through the recording transport.
Captured capture(const Json& auth) {
    Captured c;
    Idp::get().knobs(Json::object());
    ax::OIDC::Options o;
    o.transport = recording(c.rec);
    Rig rig(auth, std::move(o));
    auto b = rig.begin();
    if (!b) return c;
    c.nonce = query_param(b->authorize_url, "nonce");
    auto r = rig.oidc->callback("mock", b->params, b->state);
    if (!r) return c;
    c.id_token = Json::parse(c.rec.bodies["/token"]).value_or(Json())["id_token"].str();
    return c;
}

}   // namespace

TEST(hostile_jwt_mutation_loop) {
    REQUIRE(Idp::get().ok());
    const Json auth = auth_with(mock_provider());
    Captured c = capture(auth);
    REQUIRE(!c.id_token.empty());
    ax::OIDC::Options o;
    o.transport = replaying(c.rec, "", [] { return std::string(); });
    Rig rig(auth, std::move(o));
    const auto* p = rig.oidc->provider("mock").value_or(nullptr);
    REQUIRE(p != nullptr);
    auto ep = rig.oidc->endpoints(*p);
    REQUIRE(ep.has_value());
    const std::string nh = astrala::crypto::sha256_hex(c.nonce);
    auto good = rig.oidc->validate_id_token(*p, *ep, c.id_token, nh);
    REQUIRE(good.has_value());
    const std::string good_claims = good->dump();
    std::mt19937 rng(kSeed);
    int accepted = 0;
    for (int i = 0; i < 3000; ++i) {
        const std::string t = mutate(c.id_token, rng);
        auto r = rig.oidc->validate_id_token(*p, *ep, t, nh);
        if (r) {
            ++accepted;
            CHECK_EQ(r->dump(), good_claims);   // only a change that does not alter what was signed may pass
        } else {
            CHECK(r.error().code == "bad_id_token" || r.error().code == "bad_nonce" || r.error().code == "provider_unreachable");
            CHECK_EQ(r.error().message, std::string(ax::kGenericFail));
        }
    }
    CHECK(accepted < 30);
    // hand-made hostile tokens
    const std::string h = c.id_token.substr(0, c.id_token.find('.'));
    for (const std::string& t : {std::string(), std::string("."), std::string(".."), std::string("a.b.c"), std::string("...."),
                                 "eyJhbGciOiJub25lIn0." + c.id_token.substr(c.id_token.find('.') + 1),
                                 "eyJhbGciOiJIUzI1NiJ9." + c.id_token.substr(c.id_token.find('.') + 1),
                                 c.id_token.substr(0, c.id_token.rfind('.') + 1), c.id_token + ".x", std::string(200000, 'a'),
                                 h + "." + h + "." + h}) {
        auto r = rig.oidc->validate_id_token(*p, *ep, t, nh);
        CHECK(!r.has_value());
    }
}

TEST(hostile_jwks_and_discovery_mutation_loops) {
    const Json auth = auth_with(mock_provider());
    Captured c = capture(auth);
    REQUIRE(!c.id_token.empty());
    REQUIRE(c.rec.bodies.contains("/jwks") && c.rec.bodies.contains("/.well-known/openid-configuration"));
    for (const std::string& target : {"/jwks", "/.well-known/openid-configuration", "/token", "/userinfo"}) {
        std::mt19937 rng(kSeed + static_cast<std::uint32_t>(target.size()));
        const std::string original = c.rec.bodies[target];
        const int rounds = target == "/userinfo" ? 400 : 1200;
        int ok = 0;
        for (int i = 0; i < rounds; ++i) {
            const std::string body = mutate_json(original, rng);
            ax::OIDC::Options o;
            o.transport = replaying(c.rec, target, [body] { return body; });
            Rig rig(auth, std::move(o));
            auto b = rig.oidc->start("mock", "/");
            if (!b) {
                CHECK(kCodes.contains(b.error().code));
                continue;
            }
            ax::OIDC::CallbackParams params;
            params.state = b->second;
            params.code = "recorded";
            auto r = rig.oidc->callback("mock", params, b->second);
            if (r) {
                ++ok;   // the recorded token carries the first flow's nonce: only possible if the nonce check is skipped
                CHECK(false);
            } else {
                CHECK(kCodes.contains(r.error().code));
                CHECK(r.error().message.find('<') == std::string::npos);
            }
        }
        CHECK_EQ(ok, 0);
    }
}

TEST(hostile_callback_parameters) {
    Idp::get().knobs(Json::object());
    Rig rig(auth_with(mock_provider()));
    std::mt19937 rng(kSeed + 7);
    auto b = rig.begin();
    REQUIRE(b.has_value());
    for (int i = 0; i < 1500; ++i) {
        ax::OIDC::CallbackParams p = b->params;
        switch (rng() % 4) {
            case 0: p.state = mutate(p.state.value_or(""), rng); break;
            case 1: p.code = mutate(p.code.value_or(""), rng); break;
            case 2: p.error = mutate("access_denied<script>", rng); break;
            default: p.user = mutate(R"({"name": {"firstName": "A", "lastName": "B"}})", rng); break;
        }
        const std::optional<std::string_view> cookie = rng() % 5 == 0 ? std::optional<std::string_view>(*p.state)
                                                                      : std::optional<std::string_view>(b->state);
        auto r = rig.oidc->callback("mock", p, cookie);
        if (r) {
            b = rig.begin();   // a mutation that kept state and code valid signs in; start a new flow
            REQUIRE(b.has_value());
            continue;
        }
        if (!kCodes.contains(r.error().code)) std::fputs(std::format("  CODE {} {}\n", r.error().code, r.error().message).c_str(), stderr);
        CHECK(kCodes.contains(r.error().code));
        if (r.error().code == "bad_state") continue;
        b = rig.begin();   // the state row was consumed
        REQUIRE(b.has_value());
    }
    // unknown providers and hostile provider ids
    for (const std::string& id : {std::string(""), std::string("../mock"), std::string("mock\n"), std::string(300, 'm'), std::string("MOCK")}) {
        auto s = rig.oidc->start(id, "/");
        CHECK(!s.has_value());
    }
}

TEST(hostile_callback_over_http) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    std::mt19937 rng(kSeed + 11);
    Browser b(app);
    for (int i = 0; i < 300; ++i) {
        const std::string q = mutate("code=abc&state=def&error=access_denied&error_description=x", rng);
        auto r = b.get("/auth/oidc/mock/callback?" + q);
        if (r.status == 431 || r.status == 414) continue;   // the server's request-head limits
        if (!(r.status == 303 || r.status == 400 || r.status == 404 || r.status == 429))
            std::fputs(std::format("  HTTP {} {}\n", r.status, r.body.substr(0, 100)).c_str(), stderr);
        CHECK(r.status == 303 || r.status == 400 || r.status == 404 || r.status == 429);
        CHECK(r.header("location").find("evil") == std::string::npos);
        auto f = b.post_form("/auth/oidc/mock/callback", q);
        CHECK(f.status == 405 || f.status == 400 || f.status == 403 || f.status == 429);
    }
    for (const auto& line : app.log_lines()) {
        CHECK(line.find('\n') == std::string::npos);
        CHECK(line.find("<script") == std::string::npos);
    }
}

TEST(hostile_invitation_tokens) {
    App app;
    (void)app.make_user("admin@example.com", "admin");
    Browser admin(app);
    REQUIRE(admin.sign_in("admin@example.com"));
    auto inv = admin.post_json("/api/admin/invitations", Json::object({{"email", Json("n@example.com")}})).json();
    const std::string token = inv["token"].str();
    REQUIRE(!token.empty());
    std::mt19937 rng(kSeed + 13);
    Browser guest(app);
    int found = 0;
    for (int i = 0; i < 400; ++i) {
        std::string t = mutate(token, rng);
        std::string enc;
        for (const char ch : t) {
            const auto u = static_cast<unsigned char>(ch);
            enc += (std::isalnum(u) != 0 || ch == '-' || ch == '_') ? std::string(1, ch) : std::format("%{:02X}", u);
        }
        auto r = guest.get("/auth/invite/" + enc);
        if (t == token) {
            ++found;
            CHECK_EQ(r.status, 200);
            continue;
        }
        if (r.status == 431 || r.status == 414 || r.status == 400) continue;   // the server's request-head/path checks
        if (r.status != 404 && r.status != 429) std::fputs(std::format("  INV {} {}\n", r.status, r.body.substr(0, 120)).c_str(), stderr);
        CHECK(r.status == 404 || r.status == 429);
        if (i % 4 == 0) {
            auto p = guest.post_json("/auth/invite/" + enc, Json::object({{"password", Json(std::string(kPw))}}));
            CHECK(p.status == 404 || p.status == 429 || p.status == 400);
        }
    }
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users"), 2);   // admin + the local "nobody"/owner row
    CHECK_EQ(app.count("SELECT COUNT(*) FROM invitations WHERE used_at IS NULL"), 1);
    (void)found;
}

TEST(hostile_api_key_strings) {
    App app;
    (void)app.make_user("alice@example.com", "builder");
    Browser b(app);
    REQUIRE(b.sign_in("alice@example.com"));
    const std::string key = b.post_json("/api/me/keys", Json::object()).jstr("key");
    REQUIRE(key.starts_with("ak_"));
    std::mt19937 rng(kSeed + 17);
    for (int i = 0; i < 3000; ++i) {
        const std::string k = mutate(key, rng);
        auto p = app.core().principal_for_headers("Bearer " + k, std::nullopt, std::nullopt, false);
        // Python strips the header value (str.strip: ASCII whitespace incl. \v \f and \x1c-\x1f): same key
        if (std::string(astrala::feat_auth::py_strip(k)) == key) continue;
        if (p && *p) std::fputs(std::format("  KEY accepted: {} vs {}\n", k, key).c_str(), stderr);
        CHECK(!p.has_value() || !p->has_value());
        auto x = app.core().principal_for_headers(std::nullopt, k, std::nullopt, false);
        CHECK(!x.has_value() || !x->has_value());
    }
    // key names and expiry values
    for (const Json& name : {Json(std::string(10000, 'n')), Json("\xff\xfe"), Json(5), Json::array(), Json("<b>x</b>")}) {
        auto r = b.post_json("/api/me/keys", Json::object({{"name", name}}));
        CHECK(r.status == 201 || r.status == 400);
    }
    for (const Json& d : {Json(-1), Json(0), Json(1e300), Json("30"), Json(true), Json(3650000)}) {
        auto r = b.post_json("/api/me/keys", Json::object({{"expires_days", d}}));
        CHECK(r.status == 201 || r.status == 400);
    }
    for (const char* body : {"", "{", "[]", "null", "{\"name\": \"\\ud800\"}", "\xef\xbb\xbf{}"}) {
        auto r = b.post_raw("/api/me/keys", body, "application/json");
        CHECK(r.status == 201 || r.status == 400);
    }
}

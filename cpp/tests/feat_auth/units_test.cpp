// Ports tests/unit/test_sessions.py (all), test_ratelimit.py (all), test_users.py (the parts this package owns),
// test_passwords_totp.py (policy / rehash through Users), the safe_next / idle-header / notice helpers of
// test_auth_routes.py and tests/security/test_auth.py (set_aside, _loggable, public SSO codes).
#include <algorithm>
#include <set>
#include <string>

#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/password.hpp"
#include "astrala/crypto/totp.hpp"
#include "fakes.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_auth();

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;

namespace {
fa::Sessions sessions(Site& s, int idle_min = 30, int abs_h = 12, std::size_t cap = fa::kMaxSessionsPerUser) {
    s.cfg.auth.session_idle_minutes = idle_min;
    s.cfg.auth.session_absolute_hours = abs_h;
    return fa::Sessions(s.db, s.cfg.auth, s.clock.fn(), cap);
}
std::string raw_of(fa::Sessions& s, std::string_view user, std::string_view ip = {}, std::string_view ua = {}) {
    auto c = s.create(user, ip, ua);
    return c ? c->raw : std::string();
}
bool live(fa::Sessions& s, std::string_view raw, bool touch = true) {
    auto g = s.get(raw, touch);
    return g && g->has_value();
}
}   // namespace

// ------------------------------------------------------------------------------------------------ sessions
TEST(sessions_create_stores_only_the_hash) {
    Site site;
    auto s = sessions(site);
    auto c = s.create("u1", "203.0.113.9", "pytest-agent");
    REQUIRE(c.has_value());
    CHECK(c->raw.size() >= 43 && c->csrf.size() >= 43 && c->raw != c->csrf);
    auto rows = site.db.query("SELECT * FROM auth_sessions");
    REQUIRE(rows && rows->size() == 1);
    CHECK_EQ(std::string((*rows)[0].text_or("id_hash", "")), astrala::crypto::sha256_hex(c->raw));
    for (const auto& v : (*rows)[0].values()) {
        if (const std::string* t = v.as_text()) CHECK(t->find(c->raw) == std::string::npos);
    }
    CHECK_EQ(std::string((*rows)[0].text_or("ip", "")), std::string("203.0.113.9"));
    CHECK_EQ(std::string((*rows)[0].text_or("user_agent", "")), std::string("pytest-agent"));
    auto got = s.get(c->raw);
    REQUIRE(got && *got);
    CHECK_EQ(std::string((*got)->user_id), std::string("u1"));
    CHECK_EQ(std::string((*got)->csrf), c->csrf);
}

TEST(sessions_every_session_is_unique) {
    Site site;
    auto s = sessions(site);
    std::set<std::string> tokens;
    for (int i = 0; i < 20; ++i) tokens.insert(raw_of(s, "u1"));
    CHECK_EQ(tokens.size(), std::size_t{20});
}

TEST(sessions_unknown_and_malformed_tokens) {
    Site site;
    auto s = sessions(site);
    const std::string raw = raw_of(s, "u1");
    for (std::string bad : {std::string(), std::string("nope"), raw + "x", raw.substr(0, raw.size() - 1), std::string(5000, 'x'),
                            std::string("\0", 1), raw + std::string("\0", 1)}) {
        CHECK(!live(s, bad));
    }
    CHECK(!live(s, raw.substr(0, 0)));
    auto none = s.get(std::nullopt);
    CHECK(none && !*none);
    CHECK(!s.revoke(std::nullopt) && !s.revoke("nope"));
    CHECK(live(s, raw));
}

TEST(sessions_idle_expiry) {
    Site site;
    auto s = sessions(site, 30, 24);
    const std::string raw = raw_of(s, "u1");
    site.clock.advance(29 * 60);
    CHECK(live(s, raw));
    site.clock.advance(29 * 60);
    CHECK(live(s, raw));
    site.clock.advance(30 * 60 + 1);
    CHECK(!live(s, raw));
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM auth_sessions"), 0);
    site.clock.advance(-3600);
    CHECK(!live(s, raw));
}

TEST(sessions_absolute_expiry_despite_activity) {
    Site site;
    auto s = sessions(site, 60, 2);
    const std::string raw = raw_of(s, "u1");
    for (int i = 0; i < 3; ++i) {
        site.clock.advance(39 * 60);
        CHECK(live(s, raw));
    }
    site.clock.advance(4 * 60);
    CHECK(!live(s, raw));
}

TEST(sessions_last_seen_touched_at_most_once_a_minute) {
    Site site;
    auto s = sessions(site);
    const std::string raw = raw_of(s, "u1");
    const double start = (*s.get(raw))->last_seen;
    site.clock.advance(30);
    CHECK_EQ(double((*s.get(raw))->last_seen), start);
    CHECK_EQ((*site.db.one("SELECT last_seen FROM auth_sessions"))->double_or("last_seen", 0), start);
    site.clock.advance(31);
    CHECK_EQ(double((*s.get(raw))->last_seen), start + 61);
    CHECK_EQ((*site.db.one("SELECT last_seen FROM auth_sessions"))->double_or("last_seen", 0), start + 61);
}

TEST(sessions_short_idle_timeout_touches_at_a_quarter) {
    Site site;
    auto s = sessions(site, 1, 1);   // idle 60 s: activity recorded every 15 s
    const std::string raw = raw_of(s, "u1");
    const double start = (*s.get(raw))->last_seen;
    site.clock.advance(14);
    CHECK_EQ(double((*s.get(raw))->last_seen), start);
    site.clock.advance(1);
    CHECK_EQ(double((*s.get(raw))->last_seen), start + 15);
}

TEST(sessions_revoke_and_revoke_all) {
    Site site;
    auto s = sessions(site);
    const std::string a = raw_of(s, "u1"), b = raw_of(s, "u1"), c = raw_of(s, "u1"), other = raw_of(s, "u2");
    CHECK(s.revoke(a) && !live(s, a) && !s.revoke(a));
    const std::string keep = (*s.get(b))->id_hash;
    CHECK_EQ(static_cast<long long>(*s.revoke_all("u1", keep)), 1);
    CHECK(live(s, b) && !live(s, c) && live(s, other));
    CHECK_EQ(static_cast<long long>(*s.revoke_all("u1")), 1);
    CHECK(!live(s, b) && live(s, other));
}

TEST(sessions_purge_expired) {
    Site site;
    auto s = sessions(site, 10, 1);
    (void)raw_of(s, "idle");
    site.clock.advance(9 * 60);
    const std::string fresh = raw_of(s, "fresh");
    site.clock.advance(2 * 60);
    CHECK_EQ(static_cast<long long>(*s.purge_expired()), 1);
    CHECK(live(s, fresh));
    site.clock.advance(3600);
    CHECK_EQ(static_cast<long long>(*s.purge_expired()), 1);
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM auth_sessions"), 0);
}

TEST(sessions_listing_hides_secrets_and_caps_sessions) {
    Site site;
    auto s = sessions(site, 30, 12, 3);
    std::vector<std::string> tokens;
    for (int i = 0; i < 5; ++i) {
        tokens.push_back(raw_of(s, "u1", std::format("198.51.100.{}", i), "ua"));
        site.clock.advance(1);
    }
    auto listing = s.list("u1");
    REQUIRE(listing && listing->size() == 3);
    CHECK_EQ(std::string((*listing)[std::size_t{0}]["ip"].str()), std::string("198.51.100.4"));
    CHECK_EQ(std::string((*listing)[std::size_t{1}]["ip"].str()), std::string("198.51.100.3"));
    CHECK_EQ(std::string((*listing)[std::size_t{2}]["ip"].str()), std::string("198.51.100.2"));
    for (const Json& x : listing->items()) {
        std::set<std::string> keys;
        for (const auto& [k, v] : x.members()) keys.insert(k);
        CHECK(keys == std::set<std::string>({"id", "created", "last_seen", "expires", "ip", "user_agent"}));
        CHECK_EQ(x["id"].str().size(), std::size_t{16});
    }
    CHECK(!live(s, tokens[0]) && live(s, tokens[4]));
}

TEST(sessions_passive_requests_do_not_extend_the_idle_timeout) {
    Site site;
    auto s = sessions(site, 30, 24);
    const std::string raw = raw_of(s, "u1");
    for (int i = 0; i < 5; ++i) {
        site.clock.advance(5 * 60);
        CHECK(live(s, raw, false));
    }
    site.clock.advance(5 * 60 + 1);
    CHECK(!live(s, raw, false));
    const std::string raw2 = raw_of(s, "u1");
    site.clock.advance(20 * 60);
    CHECK(live(s, raw2));
    site.clock.advance(20 * 60);
    CHECK(live(s, raw2, false));
}

TEST(sessions_defaults_are_30_minutes_and_12_hours) {
    astrala::app::AuthConfig a;
    CHECK_EQ(a.session_idle_minutes, 30);
    CHECK_EQ(a.session_absolute_hours, 12);
    Site site;
    CHECK_EQ(site.core->sessions().idle_s(), 1800.0);
    CHECK_EQ(site.core->sessions().absolute_s(), 43200.0);
}

TEST(sessions_ip_and_user_agent_are_truncated_by_characters) {
    Site site;
    auto s = sessions(site);
    const std::string ua(400, 'u');
    std::string ip(70, '1');
    (void)raw_of(s, "u1", ip, ua);
    auto row = site.db.one("SELECT ip, user_agent FROM auth_sessions");
    REQUIRE(row && *row);
    CHECK_EQ((*row)->text_or("ip", "").size(), std::size_t{64});
    CHECK_EQ((*row)->text_or("user_agent", "").size(), std::size_t{300});
}

// ------------------------------------------------------------------------------------------------ idle header
TEST(idle_header_rule) {
    using fa::idle_header_is_passive;
    CHECK(idle_header_is_passive("60"));
    CHECK(idle_header_is_passive("1805"));
    CHECK(idle_header_is_passive("000000000060"));       // 12 digits
    CHECK(idle_header_is_passive("999999999999"));
    CHECK(!idle_header_is_passive("59"));
    CHECK(!idle_header_is_passive("3"));
    CHECK(!idle_header_is_passive("0"));
    CHECK(!idle_header_is_passive(""));
    CHECK(!idle_header_is_passive(std::nullopt));
    CHECK(!idle_header_is_passive("not-a-number"));
    CHECK(!idle_header_is_passive("0000000000060"));     // 13 characters
    CHECK(!idle_header_is_passive("9999999999999999999999"));
    CHECK(!idle_header_is_passive("-60"));
    CHECK(!idle_header_is_passive("+60"));
    CHECK(!idle_header_is_passive("60 "));
    CHECK(!idle_header_is_passive("6\xc2\xb2"));         // superscript two: Python isdigit() but int() fails
    CHECK(!idle_header_is_passive("\xd9\xa6\xd9\xa0"));  // Arabic-Indic 60: not ASCII
    CHECK(!idle_header_is_passive(std::string_view("60\0", 3)));
}

// ------------------------------------------------------------------------------------------------ rate limiter
TEST(ratelimit_allows_up_to_limit_then_blocks) {
    Site site;
    fa::RateLimiter rl(site.db, site.clock.fn());
    for (int i = 0; i < 3; ++i) {
        auto [ok, wait] = rl.hit("b", 3, 60);
        CHECK(ok && wait == 0.0);
        site.clock.advance(1);
    }
    auto [ok, retry] = rl.hit("b", 3, 60);
    CHECK(!ok && retry > 56.9 && retry <= 57.0);
    CHECK_EQ(static_cast<long long>(*rl.count("b", 60)), 3);
}

TEST(ratelimit_window_slides) {
    Site site;
    fa::RateLimiter rl(site.db, site.clock.fn());
    (void)rl.hit("b", 2, 10);
    site.clock.advance(6);
    (void)rl.hit("b", 2, 10);
    CHECK(!rl.hit("b", 2, 10).first);
    site.clock.advance(4.5);
    CHECK(rl.hit("b", 2, 10).first);
    CHECK(!rl.hit("b", 2, 10).first);
    site.clock.advance(10.1);
    CHECK(*rl.count("b", 10) == 0 && rl.hit("b", 2, 10).first);
}

TEST(ratelimit_buckets_are_independent_and_reset) {
    Site site;
    fa::RateLimiter rl(site.db, site.clock.fn());
    CHECK(rl.hit("a", 1, 60).first && !rl.hit("a", 1, 60).first);
    CHECK(rl.hit("b", 1, 60).first);
    CHECK(rl.reset("a").has_value());
    CHECK(*rl.count("a", 60) == 0 && *rl.count("b", 60) == 1);
    CHECK(rl.hit("a", 1, 60).first);
}

TEST(ratelimit_check_does_not_record_and_zero_limit_blocks) {
    Site site;
    fa::RateLimiter rl(site.db, site.clock.fn());
    auto c = rl.check("c", 1, 60);
    CHECK(c.first && c.second == 0.0);
    CHECK_EQ(static_cast<long long>(*rl.count("c", 60)), 0);
    (void)rl.hit("c", 1, 60);
    auto [ok, wait] = rl.check("c", 1, 60);
    CHECK(!ok && wait > 0 && wait <= 60);
    auto z = rl.hit("z", 0, 30);
    CHECK(!z.first && z.second == 30.0);
    auto neg = rl.hit("n", -5, 30);
    CHECK(!neg.first);
}

TEST(ratelimit_old_rows_are_pruned) {
    Site site;
    fa::RateLimiter rl(site.db, site.clock.fn());
    for (int i = 0; i < 5; ++i) (void)rl.hit(std::format("k{}", i), 5, 60);
    (void)rl.hit("same", 5, 60);
    site.clock.advance(61);
    (void)rl.hit("same", 5, 60);
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM rate_events WHERE bucket='same'"), 1);
    site.clock.advance(2 * 86400);
    CHECK_EQ(static_cast<long long>(*rl.prune()), 6);
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM rate_events"), 0);
}

TEST(ratelimit_automatic_global_prune) {
    Site site;
    fa::RateLimiter rl(site.db, site.clock.fn());
    (void)rl.hit("old", 5, 60);
    site.clock.advance(86400 + 400);
    (void)rl.hit("new", 5, 60);
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM rate_events WHERE bucket='old'"), 0);
}

TEST(ratelimit_shared_between_instances_and_releasable) {
    Site site;
    fa::RateLimiter a(site.db, site.clock.fn()), b(site.db, site.clock.fn());
    CHECK(a.hit("shared", 2, 60).first && b.hit("shared", 2, 60).first);
    CHECK(!a.hit("shared", 2, 60).first && !b.hit("shared", 2, 60).first);
    auto slot = a.reserve("other", 1, 60);
    REQUIRE(slot && *slot);
    CHECK(!*a.reserve("other", 1, 60));
    a.release(*slot);
    CHECK(a.reserve("other", 1, 60)->has_value());
    CHECK(!*a.reserve("zero", 0, 60));
}

TEST(rate_bucket_matches_python) {
    // service._bucket("login-ip", "203.0.113.5"): sha256 hex prefix of 32 characters.
    const std::string b = fa::rate_bucket("login-ip", "203.0.113.5");
    CHECK(b.starts_with("login-ip:") && b.size() == 9 + 32);
    CHECK_EQ(b.substr(9), astrala::crypto::sha256_hex("203.0.113.5").substr(0, 32));
}

// ------------------------------------------------------------------------------------------------ schema / owner
TEST(schema_is_idempotent_and_complete) {
    Site site;
    for (int i = 0; i < 2; ++i) CHECK(fa::ensure_schema(site.db).has_value());
    for (std::string_view t : {"users", "identities", "auth_sessions", "invitations", "api_keys", "rate_events", "oidc_states"}) {
        CHECK(*site.db.table_exists(t));
    }
    auto cols = site.db.columns("api_keys");
    REQUIRE(cols.has_value());
    for (std::string_view c : {"rpm", "tokens_day", "models", "surfaces", "requests", "tokens"}) {
        CHECK(std::ranges::find(*cols, c) != cols->end());
    }
    auto owner = site.core->users().row("owner");
    REQUIRE(owner && *owner);
    CHECK((*owner)->text_or("role", "") == "admin" && (*owner)->is_null("email") && (*owner)->is_null("password_hash"));
    CHECK(!site.core->owner_claimed());
}

// ------------------------------------------------------------------------------------------------ users
TEST(users_create_normalises_email_and_hides_secrets) {
    Site site;
    auto u = site.core->users().create(Json("  Alice@Example.COM "), {.name = "Alice", .role = Json(nullptr), .password = std::string(kPw)});
    REQUIRE(u.has_value());
    CHECK_EQ(std::string((*u)["email"].str()), std::string("alice@example.com"));
    CHECK_EQ(std::string((*u)["role"].str()), std::string("user"));
    CHECK((*u)["has_password"].bool_or(false) && !(*u)["totp_enabled"].bool_or(true) && !(*u)["email_verified"].bool_or(true));
    CHECK((*u)["id"].str().starts_with("u_") && (*u)["id"].str().size() == 22);
    const std::string text = u->dump();
    CHECK(text.find("password_hash") == std::string::npos && text.find("totp_secret") == std::string::npos);
    auto row = site.core->users().row((*u)["id"].str());
    CHECK((*row)->text_or("password_hash", "").starts_with("scrypt$n=16,r=8,p=1$"));
}

TEST(users_invalid_emails) {
    Site site;
    for (std::string bad : std::vector<std::string>{"", "plain", "a@b", "a b@example.com", "a@@example.com", "a@example..com", "a@-example.com",
                            "a@example-.com", std::string(65, 'a') + "@example.com", "a@" + std::string(64, 'b') + ".com",
                            "ä@example.com", "a@exämple.com", "a@example.c_m", std::string("a\0@example.com", 14)}) {
        auto r = site.core->users().create(Json(bad), {});
        CHECK(!r && r.error().code == "invalid_email");
    }
    for (Json bad : {Json(nullptr), Json(5), Json(Json::array()), Json(true)}) CHECK(!fa::normalize_email(bad));
    CHECK_EQ(fa::normalize_email(Json("\xE2\x84\xAA" "elvin@example.com")).value_or(""), std::string("kelvin@example.com"));   // KELVIN SIGN
    CHECK_EQ(fa::normalize_email(Json("\xC2\xA0x@example.com\xE3\x80\x80")).value_or(""), std::string("x@example.com"));      // Unicode spaces
    CHECK_EQ(fa::normalize_email(Json("a@example.com\n")).value_or(""), std::string("a@example.com"));   // strip() first, as Python
    CHECK_EQ(fa::normalize_email(Json(".@example.com")).value_or(""), std::string(".@example.com"));     // Python's _EMAIL_RE accepts it
}

TEST(users_create_validation) {
    Site site;
    auto& users = site.core->users();
    CHECK(users.create(Json("a@example.com"), {.role = Json("king")}).error().code == "invalid_role");
    CHECK(users.create(Json("a@example.com"), {.password = std::string("short")}).error().code == "weak_password");
    CHECK(users.create(Json("a@example.com"), {.password = std::string("password123")}).error().code == "weak_password");
    CHECK(users.create(Json("alice@example.com"), {.password = std::string("alice@example.com")}).error().code == "weak_password");
    REQUIRE(users.create(Json("a@example.com"), {}).has_value());
    auto dup = users.create(Json("A@EXAMPLE.com"), {});
    CHECK(!dup && dup.error().code == "email_taken" && dup.error().status == 409);
    auto nameless = users.create(Json("bob.smith@example.com"), {.name = "\x01\x02 "});
    CHECK_EQ(std::string((*nameless)["name"].str()), std::string("bob.smith"));
}

TEST(users_domain_allow_list_and_admin_emails) {
    auto cfg = server_cfg();
    cfg.auth.allowed_email_domains = {"example.com"};
    cfg.auth.admin_emails = {"boss@example.com"};
    Site site(cfg);
    auto& users = site.core->users();
    auto r = users.create(Json("x@other.org"), {});
    CHECK(!r && r.error().code == "domain_not_allowed" && r.error().status == 403);
    auto boss = users.create(Json("boss@example.com"), {});
    if (!boss) std::fprintf(stderr, "create: %s %s\n", boss.error().code.c_str(), boss.error().message.c_str());
    CHECK_EQ(std::string((*boss)["role"].str()), std::string("user"));   // not verified
    CHECK(users.remove((*users.by_email(Json("boss@example.com")))["id"].str()).has_value());
    auto boss2 = users.create(Json("boss@example.com"), {.email_verified = true});
    if (!boss2) std::fprintf(stderr, "create2: %s %s\n", boss2.error().code.c_str(), boss2.error().message.c_str());
    CHECK(boss2 && (*boss2)["role"].str() == "admin");
}

TEST(users_list_paging_and_search) {
    Site site;
    for (int i = 0; i < 5; ++i) {
        (void)site.add_user(std::format("user{}@example.com", i), "user", std::nullopt);
        site.clock.advance(1);
    }
    (void)site.core->users().update((*site.core->users().by_email(Json("user2@example.com")))["id"].str(), Json::object({{"name", Json("Zoë 50%_x")}}));
    auto& users = site.core->users();
    auto page = users.list("", 2, 0);
    CHECK_EQ((*page)["total"].int_or(0), 5);
    CHECK_EQ((*page)["users"].size(), std::size_t{2});
    CHECK_EQ(std::string((*page)["users"][std::size_t{0}]["email"].str()), std::string("user4@example.com"));
    CHECK_EQ((*users.list("", 1000, -5))["limit"].int_or(0), 200);
    CHECK_EQ((*users.list("", 0, 0))["limit"].int_or(0), 1);
    CHECK_EQ((*users.list("USER3", 50, 0))["total"].int_or(0), 1);
    CHECK_EQ((*users.list("50%", 50, 0))["total"].int_or(0), 1);   // % and _ are literal
    CHECK_EQ((*users.list("%", 50, 0))["total"].int_or(0), 1);
    CHECK_EQ((*users.list("_", 50, 0))["total"].int_or(0), 1);
    CHECK_EQ((*users.list("zoë", 50, 0))["total"].int_or(0), 1);
    CHECK_EQ((*users.list("nobody", 50, 0))["total"].int_or(0), 0);
}

TEST(users_update_fields_and_validation) {
    Site site;
    (void)site.add_user("admin@example.com", "admin");
    const std::string id = site.add_user("bob@example.com")["id"].str();
    auto& users = site.core->users();
    auto u = users.update(id, Json::object({{"name", Json("Robert")}, {"role", Json("builder")}, {"quota_tokens_day", Json(1000)},
                                            {"quota_requests_min", Json(nullptr)}, {"email_verified", Json(false)}}));
    REQUIRE(u.has_value());
    CHECK((*u)["name"].str() == "Robert" && (*u)["role"].str() == "builder" && (*u)["quota_tokens_day"].int_or(0) == 1000);
    for (Json bad : {Json::object({{"disabled", Json("yes")}}), Json::object({{"email_verified", Json(1)}}),
                     Json::object({{"quota_tokens_day", Json(-1)}}), Json::object({{"quota_tokens_day", Json(true)}}),
                     Json::object({{"quota_requests_min", Json(2147483648LL)}}), Json::object({{"quota_tokens_day", Json(1.5)}})}) {
        auto r = users.update(id, bad);
        CHECK(!r && r.error().code == "invalid_value");
    }
    CHECK(users.update(id, Json::object({{"role", Json(nullptr)}})).error().code == "invalid_role");
    CHECK(users.update("u_missing", Json::object()).error().status == 404);
}

TEST(users_disable_ends_sessions_and_calls_back) {
    Site site;
    (void)site.add_user("admin@example.com", "admin");
    const std::string id = site.add_user("bob@example.com")["id"].str();
    std::vector<std::string> off;
    site.core->on_account_off([&](std::string_view who) { off.emplace_back(who); });
    (void)site.core->sessions().create(id);
    CHECK(site.core->users().update(id, Json::object({{"disabled", Json(true)}})).has_value());
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM auth_sessions"), 0);
    CHECK(off.size() == 1 && off[0] == id);
    CHECK(site.core->users().update(id, Json::object({{"disabled", Json(true)}})).has_value());   // already off: no second call
    CHECK_EQ(off.size(), std::size_t{1});
}

TEST(users_last_admin_is_protected) {
    Site site;
    const std::string a = site.add_user("admin@example.com", "admin")["id"].str();
    auto& users = site.core->users();
    for (Json change : {Json::object({{"role", Json("user")}}), Json::object({{"disabled", Json(true)}})}) {
        auto r = users.update(a, change);
        CHECK(!r && r.error().code == "last_admin" && r.error().status == 409);
    }
    CHECK(users.remove(a).error().code == "last_admin");
    const std::string b = site.add_user("two@example.com", "admin")["id"].str();
    CHECK(users.update(a, Json::object({{"role", Json("user")}})).has_value());
    CHECK(users.update(b, Json::object({{"disabled", Json(true)}})).error().code == "last_admin");
    CHECK(users.remove("owner").error().code == "owner_protected");
}

TEST(users_delete_removes_sign_in_material) {
    Site site;
    (void)site.add_user("admin@example.com", "admin");
    const std::string id = site.add_user("bob@example.com")["id"].str();
    (void)site.core->sessions().create(id);
    auto key = site.core->users().create_api_key(id, Json("k"), Json(nullptr), Json::object());
    REQUIRE(key.has_value());
    (void)site.db.execute("INSERT INTO identities (provider, subject, user_id, created) VALUES ('p', 's', ?, 1)", {astrala::db::Value(id)});
    CHECK(site.core->users().remove(id).has_value());
    for (std::string_view t : {"auth_sessions", "api_keys", "identities"}) {
        CHECK_EQ(site.count(std::format("SELECT COUNT(*) n FROM {} WHERE user_id='{}'", t, id)), 0);
    }
    CHECK(site.core->users().get(id)->is_null());
    CHECK(site.core->users().remove(id).error().status == 404);
}

TEST(users_set_password_policy_and_rehash) {
    Site site;
    const std::string id = site.add_user("alice@example.com")["id"].str();
    auto& users = site.core->users();
    CHECK(users.set_password(id, "short").error().code == "weak_password");
    CHECK(users.set_password(id, "a brand new passphrase").has_value());
    auto row = *users.row(id);
    CHECK(users.check_password(row, "a brand new passphrase") && !users.check_password(row, std::string(kPw)));
    // A weaker stored hash is upgraded on a successful check (needs_rehash).
    auto weak = astrala::crypto::hash_password("old weak passphrase", {1U << 3, 8, 1});
    (void)site.db.execute("UPDATE users SET password_hash=? WHERE id=?", {astrala::db::Value(*weak), astrala::db::Value(id)});
    CHECK(users.check_password(*users.row(id), "old weak passphrase"));
    CHECK((*users.row(id))->text_or("password_hash", "").starts_with("scrypt$n=16,r=8,p=1$"));
    CHECK(!users.check_password(std::nullopt, "anything at all"));
}

TEST(users_failure_counter_lock_and_reset) {
    Site site;
    const std::string id = site.add_user("alice@example.com")["id"].str();
    auto& users = site.core->users();
    CHECK(users.lock(id, 120.0).has_value());
    CHECK_EQ(users.lock_remaining(*users.row(id)), 120.0);
    CHECK(!(*users.get(id))["locked_until"].is_null());
    site.clock.advance(121);
    CHECK_EQ(users.lock_remaining(*users.row(id)), 0.0);
    CHECK((*users.get(id))["locked_until"].is_null());
    CHECK(users.record_login_success(id).has_value());
    CHECK(!(*users.get(id))["last_login"].is_null());
}

TEST(users_admin_reset_password) {
    Site site;
    const std::string admin = site.add_user("admin@example.com", "admin")["id"].str();
    const std::string id = site.add_user("carol@example.com")["id"].str();
    auto& users = site.core->users();
    const std::string raw = site.core->sessions().create(id)->raw;
    auto link = users.reset_password(id, admin, 24, false);
    REQUIRE(link.has_value());
    CHECK(link->first.size() >= 43 && link->second["kind"].str() == "reset" && link->second["user_id"].str() == id);
    CHECK(!(*users.get(id))["has_password"].bool_or(true));
    CHECK(!live(site.core->sessions(), raw));
    CHECK(!users.get_invitation(link->first)->is_null());
    auto done = users.accept_invitation(link->first, "", "a completely new passphrase", std::nullopt);
    REQUIRE(done.has_value());
    CHECK(users.check_password(*users.row(id), "a completely new passphrase"));
    CHECK(users.get_invitation(link->first)->is_null());                                   // single use
    CHECK(users.reset_password("owner", admin).error().status == 404);                        // unclaimed owner
}

TEST(users_invitations_basic) {
    Site site;
    auto& users = site.core->users();
    auto inv = users.create_invitation(Json("New@Example.com"), Json("builder"), "owner", Json(72));
    REQUIRE(inv.has_value());
    CHECK(inv->second["email"].str() == "new@example.com" && inv->second["kind"].str() == "invite");
    CHECK(users.create_invitation(Json("x@example.com"), Json(nullptr), "owner", Json(0)).error().code == "invalid_value");
    CHECK(users.create_invitation(Json("x@example.com"), Json(nullptr), "owner", Json(721)).error().code == "invalid_value");
    CHECK(users.create_invitation(Json("x@example.com"), Json(nullptr), "owner", Json(true)).error().code == "invalid_value");
    auto acc = users.accept_invitation(inv->first, "New Person", std::string(kPw), "attacker@evil.test");
    REQUIRE(acc.has_value());
    CHECK((*acc)["email"].str() == "new@example.com" && (*acc)["role"].str() == "builder" && (*acc)["email_verified"].bool_or(false));
    CHECK(users.accept_invitation(inv->first, "x", std::string(kPw), std::nullopt).error().code == "invalid_invitation");
    CHECK_EQ(users.list_invitations(false)->size(), std::size_t{0});
    CHECK_EQ(users.list_invitations(true)->size(), std::size_t{1});
}

TEST(users_api_keys) {
    Site site;
    const std::string id = site.add_user("alice@example.com")["id"].str();
    auto& users = site.core->users();
    auto k = users.create_api_key(id, Json("laptop"), Json(30), Json::object({{"rpm", Json(10)}, {"surfaces", Json::array()}}));
    REQUIRE(k.has_value());
    CHECK(k->first.starts_with("ak_") && k->second["prefix"].str() == k->first.substr(0, 9) && k->second["rpm"].int_or(0) == 10);
    auto found = users.find_api_key(k->first);
    REQUIRE(found && *found);
    CHECK_EQ((*found)->second.text_or("id", ""), std::string_view(id));
    CHECK(!*users.find_api_key(k->first + "x"));
    CHECK(!*users.find_api_key("ak_short"));
    CHECK(!*users.find_api_key(k->first.substr(3)));
    for (Json bad : {Json("soon"), Json(0), Json(3651), Json(true)}) {
        CHECK(users.create_api_key(id, Json(""), bad, Json::object()).error().code == "invalid_value");
    }
    CHECK(users.create_api_key(id, Json(""), Json(nullptr), Json::object({{"surfaces", Json(Json::Array{Json("ftp")})}})).error().code == "invalid_value");
    CHECK(users.create_api_key(id, Json(""), Json(nullptr), Json::object({{"rpm", Json(100001)}})).error().code == "invalid_value");
    site.clock.advance(31 * 86400);
    CHECK(!*users.find_api_key(k->first));                                                    // expired
    auto k2 = users.create_api_key(id, Json(nullptr), Json(nullptr), Json::object({{"models", Json("ollama::*, ,mlx::x")}}));
    CHECK_EQ(k2->second["models"].dump(), Json(Json::Array{Json("ollama::*"), Json("mlx::x")}).dump());
    (void)site.add_user("admin@example.com", "admin");
    CHECK(users.update(id, Json::object({{"disabled", Json(true)}})).has_value());
    CHECK(!*users.find_api_key(k2->first));                                                   // owner disabled
}

TEST(users_settings) {
    Site site;
    const std::string id = site.add_user("alice@example.com")["id"].str();
    auto& users = site.core->users();
    CHECK_EQ(users.get_settings(id)->dump(), std::string("{}"));
    CHECK(users.put_settings(id, Json::object({{"theme", Json("dark")}, {"density", Json(2)}}), true).has_value());
    auto merged = users.put_settings(id, Json::object({{"density", Json(nullptr)}, {"lang", Json("de")}}), true);
    CHECK_EQ(merged->dump(), Json::object({{"theme", Json("dark")}, {"lang", Json("de")}}).dump());
    auto stored = site.db.one("SELECT settings FROM users WHERE id=?", {astrala::db::Value(id)});
    CHECK_EQ(std::string((*stored)->text_or("settings", "")), std::string(R"({"theme":"dark","lang":"de"})"));
    CHECK(users.put_settings(id, Json::array(), false).error().code == "invalid_value");
    CHECK(users.put_settings(id, Json::object({{"blob", Json(std::string(70000, 'x'))}}), true).error().status == 413);
    CHECK(users.put_settings("u_missing", Json::object(), false).error().status == 404);
    (void)site.db.execute("UPDATE users SET settings='not json' WHERE id=?", {astrala::db::Value(id)});
    CHECK_EQ(users.get_settings(id)->dump(), std::string("{}"));
}

TEST(users_claim_owner_and_create_admin) {
    Site site;
    auto& users = site.core->users();
    auto owner = site.core->create_admin("me@example.com", kPw);
    REQUIRE(owner.has_value());
    CHECK((*owner)["id"].str() == "owner" && (*owner)["role"].str() == "admin" && (*owner)["email_verified"].bool_or(false));
    CHECK(site.core->owner_claimed());
    CHECK(users.claim_owner(Json("other@example.com"), kPw).error().code == "owner_claimed");
    CHECK(users.claim_owner(Json("me@example.com"), "a second fine passphrase").has_value());   // same address: new password
    // Second admin: created; then promoted / recovered (sessions revoked) when it exists.
    auto second = site.core->create_admin("two@example.com", kPw);
    REQUIRE(second.has_value());
    CHECK((*second)["role"].str() == "admin" && (*second)["id"].str() != "owner");
    (void)users.update((*second)["id"].str(), Json::object({{"role", Json("user")}, {"disabled", Json(true)}}));
    const std::string sid = (*second)["id"].str();
    (void)site.core->sessions().create(sid);
    auto again = site.core->create_admin("two@example.com", "a recovered passphrase");
    REQUIRE(again.has_value());
    CHECK((*again)["role"].str() == "admin" && !(*again)["disabled"].bool_or(true));
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM auth_sessions"), 0);
    CHECK(site.core->create_admin("bad", kPw).error().code == "invalid_email");
    CHECK(site.core->create_admin("three@example.com", "short").error().code == "weak_password");
}

TEST(users_set_aside_frees_the_address_and_keeps_it_readable) {
    Site site;
    auto& users = site.core->users();
    auto u = users.create(Json("A.Very.Long.Local.Part.Indeed.For.A.Mailbox.Name.That.Goes.On@Example.com"), {.password = std::string(kPw)});
    REQUIRE(u.has_value());
    CHECK(users.set_aside((*u)["id"].str()).has_value());
    auto row = *users.row((*u)["id"].str());
    const std::string email(row->text_or("email", ""));
    const auto at = email.find('@');
    CHECK(email.substr(at + 1) == "set-aside.invalid" && at <= 64 && row->int_or("disabled", 0) == 1 && row->is_null("password_hash"));
    CHECK((*users.create(Json("a.very.long.local.part.indeed.for.a.mailbox.name.that.goes.on@example.com"), {}))["id"].str() != (*u)["id"].str());
    CHECK(users.set_aside("owner").has_value());
    CHECK_EQ((*users.row("owner"))->int_or("disabled", 1), 0);
}

// ------------------------------------------------------------------------------------------------ helpers
TEST(safe_next_rejects_and_accepts) {
    const std::vector<std::string> evil = {
        "https://evil.test", "http://evil.test/", "//evil.test", "///evil.test", "////evil.test/", "/\\evil.test", "\\\\evil.test",
        "/\\/evil.test", "http:evil.test", "https:/evil.test", "javascript:alert(1)", "data:text/html,x", "evil.test",
        "@evil.test", " //evil.test", "/\t/evil.test", "/\n/evil.test", "/ok\r\nLocation: https://evil.test", "\t//evil.test",
        "//evil.test/%2f..", "/..//evil.test", "/a/../..//evil.test", "/./evil", "", "/" + std::string(3000, 'a'), "//",
        std::string("/\0", 2), "HtTp://evil.test", "//localhost@evil.test", "/\\", "\\/evil.test", "ftp://evil.test", "%2F%2Fevil.test",
        // more: backslash, scheme-relative, control and encoded variants
        "/\x7f", "/a\x1b[31m", "/\x0b/evil.test", "/\x0c/evil.test", "/a/..", "/a/.", "/..", "/.", "/./", "/a/./b", "/a/../b?x",
        "\\", "/\\\\evil.test", "/x\\y", "\xEF\xBC\x8F\xEF\xBC\x8F" "evil.test", "/\xff", "/\xc0\xaf", "/\xed\xa0\x80",
        "//%2e%2e", "\r/evil", "/evil\r", " /x"};
    for (const std::string& v : evil) CHECK_EQ(fa::safe_next(v), std::string("/"));
    for (std::string ok : std::vector<std::string>{"/", "/chat/42", "/chat?id=1&x=//y", "/a/b#frag", "/search?q=https://example.com", "/%2F%2Fevil.test",
                           "/@evil.test", "/a..b", "/über", "/a?x=/../", "/a#/./", "/%2e%2e/x", "/ /evil", "/" + std::string(1999, 'a')}) {
        CHECK_EQ(fa::safe_next(ok), ok);
    }
    CHECK_EQ(fa::safe_next(std::nullopt), std::string("/"));
    CHECK_EQ(fa::safe_next(std::nullopt, "/home"), std::string("/home"));
    CHECK_EQ(fa::safe_next("//x", "/home"), std::string("/home"));
    CHECK_EQ(fa::safe_next("/" + std::string(1000, '\xc3') ), std::string("/"));                  // invalid UTF-8
    std::string umlauts = "/";
    for (int i = 0; i < 1999; ++i) umlauts += "\xc3\xbc";
    CHECK_EQ(fa::safe_next(umlauts), umlauts);                                                     // 2000 characters
    CHECK_EQ(fa::safe_next(umlauts + "\xc3\xbc"), std::string("/"));
}

TEST(login_notices_and_errors) {
    CHECK_EQ(std::string(*fa::login_notice("idle")),
             std::string("You were signed out because nothing happened for a while. Sign in to continue."));
    CHECK(fa::login_notice("password_set").has_value());
    CHECK(!fa::login_notice("") && !fa::login_notice("IDLE") && !fa::login_notice("<script>"));
    CHECK(fa::login_error("session_expired").has_value() && !fa::login_error("bad_state"));
}

TEST(public_sso_codes_are_a_closed_set) {
    const std::set<std::string> allowed = {"provider_error", "email_unverified", "email_required", "not_permitted", "no_account",
                                           "provider_unreachable", "rate_limited", "failed"};
    for (std::string_view c : {"provider_error", "domain_not_allowed", "link_refused", "account_disabled", "bad_nonce", "bad_id_token",
                               "", "rate_limited", "provider_misconfigured", "x"}) {
        CHECK(allowed.contains(std::string(fa::public_sso_code(c))));
        CHECK(fa::login_error(fa::public_sso_code(c)).has_value());
    }
    CHECK_EQ(std::string(fa::public_sso_code("not_provisioned")), std::string("no_account"));
    CHECK_EQ(std::string(fa::public_sso_code("bad_nonce")), std::string("failed"));
}

TEST(loggable_escapes_everything_unprintable) {
    const std::string hostile = std::string("a\nb\r\0\x1b[31m", 10) + "\xE2\x80\xA8" + "\xC3\xA9";
    CHECK_EQ(fa::loggable(hostile), std::string("'a\\nb\\r\\x00\\x1b[31m\\u2028\\xe9'"));
    CHECK_EQ(fa::loggable(hostile, 4), std::string("'a\\nb\\r'"));
    CHECK_EQ(fa::loggable(std::string(500, 'x')).size(), std::size_t{34});
    CHECK_EQ(fa::loggable("it's"), std::string("\"it's\""));
    CHECK_EQ(fa::loggable("a'\"b"), std::string("'a\\'\"b'"));
    CHECK_EQ(fa::loggable("\xF0\x9F\x98\x80"), std::string("'\\U0001f600'"));
}

TEST(clean_name_rules) {
    CHECK_EQ(fa::clean_name(Json("  Bob \x01 Smith\xE2\x80\x8B ")), std::string("Bob  Smith"));   // controls and ZWSP removed
    CHECK_EQ(fa::clean_name(Json(5), "fb"), std::string("fb"));
    CHECK_EQ(fa::clean_name(Json(""), "fb"), std::string("fb"));
    std::string long_name;
    for (int i = 0; i < 100; ++i) long_name += "\xC3\xA9";
    CHECK_EQ(fa::clean_name(Json(long_name)).size(), std::size_t{160});                           // 80 characters
    CHECK_EQ(fa::clean_name(Json("Zoë\xC2\xA0X")), std::string("ZoëX"));                           // NBSP is not printable
}

TEST(service_wiring_and_maintenance) {
    Site site;
    CHECK(!site.core->owner_claimed());
    CHECK(site.core->users().claim_owner(Json("me@example.com"), kPw).has_value());
    CHECK(site.core->owner_claimed());
    (void)site.core->sessions().create("owner");
    (void)site.core->hit("x", 5, 60);
    site.clock.advance(40 * 86400);
    const Json report = site.core->maintenance();
    CHECK_EQ(report["sessions"].int_or(-1), 1);
    CHECK_EQ(report["rate_events"].int_or(-1), 1);
    CHECK(report.contains("oidc_states") && report.contains("invitations"));
    CHECK(site.core->is_public_path("/login") && site.core->is_public_path("/static/css/pages.css") && site.core->is_public_path("/auth/oidc/x/callback"));
    CHECK(!site.core->is_public_path("/") && !site.core->is_public_path("/api/me") && !site.core->is_public_path("/loginx"));
    CHECK_EQ(site.core->link("/auth/invite/t"), std::string("http://localhost/auth/invite/t"));
    auto key = site.core->api_key("k_missing");
    CHECK(!key && key.error().status == 404);
}

TEST(feature_registration) {
    const auto& f = astrala_feature_auth();
    CHECK(f.name == "auth" && f.order == 10 && f.policy.empty() && static_cast<bool>(f.install) && static_cast<bool>(f.maintenance));
    CHECK_EQ(f.schema.size(), fa::schema_statements().size() + 6);
    CHECK(f.schema.back().add_column_table == "api_keys" && f.schema.back().add_column_name == "tokens");
    Site site;
    FakeServices services(site.cfg, site.db, *site.core);
    FakeRoutes routes;
    CHECK(f.install(routes, services).has_value());
    CHECK_EQ(routes.entries.size(), std::size_t{14});
}

// Ported from tests/unit/test_apicompat.py::test_key_limits_validation_and_update (update and count parts).
TEST(users_update_api_key_and_count_use) {
    const auto arr = [](std::initializer_list<Json> xs) {
        Json a = Json::array();
        for (const Json& x : xs) a.push_back(x);
        return a;
    };
    Site site;
    auto& users = site.core->users();
    REQUIRE(fa::ensure_owner(site.db, 100.0).has_value());
    auto made = users.create_api_key("owner", Json("k"), Json(), Json::object({{"rpm", 5}, {"tokens_day", 1000}, {"models", "ollama::*, lm*"},
                                                                                {"surfaces", arr({"ollama", "anthropic"})}}));
    REQUIRE(made.has_value());
    const Json& info = made->second;
    CHECK_EQ(info["models"].dump(), arr({"ollama::*", "lm*"}).dump());
    CHECK_EQ(info["surfaces"].dump(), arr({"anthropic", "ollama"}).dump());
    CHECK(!info.contains("key_hash"));
    const std::string id = info["id"].str();
    auto up = users.update_api_key("owner", id, Json("renamed"), Json::object({{"rpm", Json()}, {"surfaces", Json::array()}}));
    REQUIRE(up.has_value());
    CHECK_EQ((*up)["name"].str(), std::string("renamed"));
    CHECK((*up)["rpm"].is_null() && (*up)["surfaces"].is_null());
    CHECK_EQ((*up)["tokens_day"].int_or(0), std::int64_t{1000});
    auto other = users.update_api_key("someone-else", id, Json("x"), Json::object());
    REQUIRE(!other.has_value());
    CHECK_EQ(other.error().status, 404);
    CHECK_EQ(other.error().message, std::string("No such API key."));
    // Validation as at creation; nothing changes on a refusal; the name is kept when not given (UNSET).
    for (const Json& bad : {Json::object({{"rpm", 0.5}}), Json::object({{"rpm", true}}), Json::object({{"tokens_day", -1}}),
                            Json::object({{"surfaces", arr({"ftp"})}}), Json::object({{"models", arr({1})}})}) {
        auto r = users.update_api_key("owner", id, std::nullopt, bad);
        CHECK(!r.has_value() && r.error().code == "invalid_value");
    }
    auto same = users.update_api_key("owner", id, std::nullopt, Json::object({{"rpm", 7}}));
    REQUIRE(same.has_value());
    CHECK_EQ((*same)["name"].str(), std::string("renamed"));
    CHECK_EQ((*same)["rpm"].int_or(0), std::int64_t{7});
    REQUIRE(users.count_api_key_use(id, 12).has_value());
    auto got = users.get_api_key(id);
    REQUIRE(got.has_value());
    CHECK_EQ((*got)["tokens"].int_or(0), std::int64_t{12});
    CHECK_EQ((*got)["requests"].int_or(0), std::int64_t{1});
    REQUIRE(users.count_api_key_use(id, -5).has_value());   // negative tokens count as 0
    REQUIRE(users.count_api_key_use(id, 3, false).has_value());
    got = users.get_api_key(id);
    CHECK_EQ((*got)["tokens"].int_or(0), std::int64_t{15});
    CHECK_EQ((*got)["requests"].int_or(0), std::int64_t{2});
    CHECK(users.count_api_key_use("k_missing", 1).has_value());
}

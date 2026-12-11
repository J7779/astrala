// Port of the key-storage and key-authentication tests of tests/unit/test_apicompat.py (astrala/auth/schema.py,
// users.py, service.py -> feat_auth), builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): the additive migration of an
// old api_keys table, limit validation at creation, x-api-key / Bearer authentication without a cookie fallback, and
// local-mode keys. Python's AuthService.authenticate(request) is AuthCore::principal_for_headers here.
#include <set>
#include <string>

#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;

TEST(apikeys_ported_old_api_keys_table_is_migrated) {
    auto db = memory_db();
    REQUIRE(db.script("CREATE TABLE api_keys (id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT NOT NULL DEFAULT '', "
                      "prefix TEXT NOT NULL, key_hash TEXT NOT NULL UNIQUE, created DOUBLE PRECISION NOT NULL, "
                      "last_used DOUBLE PRECISION, expires DOUBLE PRECISION, disabled INTEGER NOT NULL DEFAULT 0);"
                      "INSERT INTO api_keys (id, user_id, prefix, key_hash, created) VALUES ('k_old', 'owner', 'ak_x', 'h', 1);")
                .has_value());
    REQUIRE(fa::ensure_schema(db).has_value());
    REQUIRE(fa::ensure_schema(db).has_value());
    std::set<std::string> cols;
    auto rows = db.query("PRAGMA table_info(api_keys)");
    REQUIRE(rows.has_value());
    for (const auto& r : *rows) cols.insert(std::string(r.text_or("name", "")));
    for (auto c : {"rpm", "tokens_day", "models", "surfaces", "requests", "tokens"}) CHECK(cols.contains(c));
    REQUIRE(fa::ensure_owner(db, 100.0).has_value());
    app::Config local;   // local mode
    AuthCore::Options o;
    o.clock = [] { return 100.0; };
    o.scrypt = kTestScrypt;
    auto core = AuthCore::create(local, db, std::move(o));
    REQUIRE(core.has_value());
    auto info = (*core)->users().get_api_key("k_old");
    REQUIRE(info.has_value());
    CHECK_EQ((*info)["requests"].int_or(-1), std::int64_t{0});
    CHECK((*info)["models"].is_null());
    CHECK((*info)["rpm"].is_null());
}

TEST(apikeys_ported_key_limits_validated_at_creation) {
    Site site;
    REQUIRE(fa::ensure_owner(site.db, 100.0).has_value());
    auto& users = site.core->users();
    Json ftp = Json::array();
    ftp.push_back(Json("ftp"));
    Json one = Json::array();
    one.push_back(Json(1));
    for (const Json& bad : {Json::object({{"rpm", 0.5}}), Json::object({{"rpm", true}}), Json::object({{"tokens_day", -1}}),
                            Json::object({{"surfaces", ftp}}), Json::object({{"models", one}})}) {
        auto r = users.create_api_key("owner", Json("k"), Json(), bad);
        CHECK(!r.has_value());
    }
}

TEST(apikeys_ported_authenticate_x_api_key_and_no_cookie_fallback) {
    Site site;
    const std::string uid = site.add_user("a@example.com")["id"].str();
    auto made = site.core->users().create_api_key(uid, Json("k"), Json(), Json::object());
    REQUIRE(made.has_value());
    const std::string raw = made->first;
    const std::string kid = made->second["id"].str();
    auto sess = site.core->sessions().create(uid);
    REQUIRE(sess.has_value());
    const std::string cookie = sess->raw;
    auto p = site.core->principal_for_headers(std::nullopt, raw, std::nullopt, false);
    REQUIRE(p.has_value() && p->has_value());
    CHECK_EQ((*p)->id, uid);
    CHECK_EQ(app::via_name((*p)->via), std::string_view("api_key"));
    REQUIRE((*p)->key.has_value());
    CHECK_EQ((*p)->key->key_id, kid);
    auto b = site.core->principal_for_headers("Bearer " + raw, std::nullopt, std::nullopt, false);
    REQUIRE(b.has_value() && b->has_value() && (*b)->key.has_value());
    CHECK_EQ((*b)->key->key_id, kid);
    // The session alone signs in; a bad key next to it never falls back to the cookie.
    auto s = site.core->principal_for_headers(std::nullopt, std::nullopt, cookie, false);
    REQUIRE(s.has_value() && s->has_value());
    const std::string n40(40, 'n');
    CHECK(!site.core->principal_for_headers(std::nullopt, "ak_" + n40, cookie, false).value_or(std::nullopt).has_value());
    CHECK(!site.core->principal_for_headers(std::nullopt, std::string("sk-ant-whatever"), cookie, false).value_or(std::nullopt).has_value());
    CHECK(!site.core->principal_for_headers("Bearer ak_" + n40, std::nullopt, cookie, false).value_or(std::nullopt).has_value());
}

TEST(apikeys_ported_local_mode_keys_are_optional_but_checked) {
    Site site{app::Config{}};   // local mode
    auto none = site.core->principal_for_headers(std::nullopt, std::nullopt, std::nullopt, false);
    REQUIRE(none.has_value() && none->has_value());
    CHECK_EQ(app::via_name((*none)->via), std::string_view("local"));
    auto junk = site.core->principal_for_headers(std::nullopt, std::string("anything-not-a-key"), std::nullopt, false);
    REQUIRE(junk.has_value() && junk->has_value());
    CHECK_EQ(app::via_name((*junk)->via), std::string_view("local"));
    auto made = site.core->users().create_api_key("owner", Json("k"), Json(), Json::object());
    REQUIRE(made.has_value());
    const std::string raw = made->first;
    const std::string kid = made->second["id"].str();
    auto p = site.core->principal_for_headers(std::nullopt, raw, std::nullopt, false);
    REQUIRE(p.has_value() && p->has_value());
    CHECK_EQ((*p)->id, std::string("owner"));
    CHECK_EQ(app::via_name((*p)->via), std::string_view("api_key"));
    REQUIRE((*p)->key.has_value());
    CHECK_EQ((*p)->key->key_id, kid);
    REQUIRE(site.core->users().revoke_api_key("owner", kid).has_value());
    auto revoked = site.core->principal_for_headers(std::nullopt, raw, std::nullopt, false);
    CHECK(!revoked.value_or(std::nullopt).has_value());   // a revoked key is refused, not ignored
}

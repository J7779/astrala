// Port of the assertions of tests/unit/test_users.py that units_test.cpp does not already make (see
// cpp/tests/PORTED_UNIT_UI.md). users.MAX_API_KEYS is a compile-time constant here (kMaxApiKeys), so the cap is
// reached by creating that many keys instead of monkeypatching it down to 2.
#include <string>

#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;
namespace db = astrala::db;

namespace {

astrala::app::Config cfg_with(std::vector<std::string> domains, std::string registration = "invite") {
    auto c = server_cfg();
    c.auth.allowed_email_domains = std::move(domains);
    c.auth.registration = std::move(registration);
    return c;
}

template <class R>
std::string code_of(const R& r) { return r ? std::string("(ok)") : r.error().code; }

}   // namespace

TEST(users_ported_owner_row) {
    Site site;
    auto owner = site.core->users().row("owner");
    REQUIRE(owner && *owner);
    CHECK((*owner)->text_or("id", "") == "owner" && (*owner)->text_or("role", "") == "admin");
    CHECK((*owner)->is_null("email") && (*owner)->is_null("password_hash"));
    REQUIRE(site.db.execute("UPDATE users SET name='Renamed' WHERE id='owner'").has_value());
    auto again = fa::ensure_owner(site.db, site.clock.t);
    REQUIRE(again.has_value());
    CHECK(again->text_or("name", "") == "Renamed");   // never overwritten
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM users"), 1);
}

TEST(users_ported_update_fields) {
    Site site;
    const Json admin = site.add_user("admin@example.com", "admin");
    const std::string bob = site.add_user("bob@example.com")["id"].str();
    auto& u = site.core->users();
    auto out = u.update(bob, Json::object({{"name", Json("Bobby")}, {"role", Json("builder")}, {"quota_tokens_day", Json(5000)},
                                           {"quota_requests_min", Json(3)}}));
    REQUIRE(out.has_value());
    CHECK((*out)["name"].str() == "Bobby" && (*out)["role"].str() == "builder" && (*out)["quota_tokens_day"].int_or(0) == 5000 &&
          (*out)["quota_requests_min"].int_or(0) == 3);
    CHECK(u.update(bob, Json::object({{"quota_tokens_day", Json(nullptr)}}))->at_path({"quota_tokens_day"}).is_null());
    CHECK(u.update(bob, Json::object())->at_path({"name"}).str() == "Bobby");   // nothing to change is fine
    for (const Json& bad : {Json::object({{"role", Json("god")}}), Json::object({{"disabled", Json("yes")}}),
                            Json::object({{"quota_tokens_day", Json(-1)}}), Json::object({{"quota_requests_min", Json(1.5)}}),
                            Json::object({{"quota_tokens_day", Json(true)}})})
        CHECK(!u.update(bob, bad).has_value());
    CHECK_EQ(code_of(u.update("missing", Json::object({{"name", Json("x")}}))), std::string("not_found"));
    CHECK(admin["role"].str() == "admin");
}

TEST(users_ported_disable_ends_sessions) {
    Site site;
    (void)site.add_user("admin@example.com", "admin");
    const std::string bob = site.add_user("bob@example.com")["id"].str();
    REQUIRE(site.db.execute("INSERT INTO auth_sessions (id_hash, user_id, csrf, created, last_seen, expires) VALUES ('h', ?, 'c', 1, 1, 9e12)",
                            {db::Value(bob)}).has_value());
    auto off = site.core->users().update(bob, Json::object({{"disabled", Json(true)}}));
    REQUIRE(off.has_value());
    CHECK((*off)["disabled"] == Json(true));
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM auth_sessions"), 0);
    CHECK(site.core->users().update(bob, Json::object({{"disabled", Json(false)}}))->at_path({"disabled"}) == Json(false));
}

TEST(users_ported_invitation_rules) {
    Site site(cfg_with({"example.com"}));
    auto& u = site.core->users();
    (void)site.add_user("taken@example.com");
    const std::pair<std::pair<const char*, const char*>, const char*> cases[] = {
        {{"taken@example.com", "user"}, "email_taken"}, {{"x@evil.test", "user"}, "domain_not_allowed"},
        {{"ok@example.com", "emperor"}, "invalid_role"}, {{"nonsense", "user"}, "invalid_email"}};
    for (const auto& [args, expected] : cases)
        CHECK_EQ(code_of(u.create_invitation(Json(args.first), Json(args.second), "owner", Json(72))), std::string(expected));
    CHECK(!u.create_invitation(Json("ok@example.com"), Json("user"), "owner", Json(0)).has_value());
    // expiry
    auto inv = u.create_invitation(Json("ok@example.com"), Json("user"), "owner", Json(1));
    REQUIRE(inv.has_value());
    site.clock.advance(3601);
    CHECK(u.get_invitation(inv->first)->is_null());
    CHECK(!u.accept_invitation(inv->first, "", kPw, std::nullopt).has_value());
    // open invitation: the invitee chooses the address, which is then NOT treated as verified
    auto open = u.create_invitation(Json(nullptr), Json("user"), "owner", Json(72));
    REQUIRE(open.has_value());
    CHECK(open->second["email"].is_null());
    CHECK_EQ(code_of(u.accept_invitation(open->first, "", kPw, std::nullopt)), std::string("invalid_email"));
    CHECK_EQ(code_of(u.accept_invitation(open->first, "", kPw, "x@evil.test")), std::string("domain_not_allowed"));
    CHECK_EQ(code_of(u.accept_invitation(open->first, "", kPw, "taken@example.com")), std::string("email_taken"));
    CHECK(!u.get_invitation(open->first)->is_null());   // still usable after a failed try
    auto user = u.accept_invitation(open->first, "", kPw, "chosen@example.com");
    REQUIRE(user.has_value());
    CHECK((*user)["email"].str() == "chosen@example.com" && (*user)["email_verified"] == Json(false));
    // revoke
    auto later = u.create_invitation(Json("later@example.com"), Json(nullptr), "owner", Json(72));
    REQUIRE(later.has_value());
    CHECK(u.revoke_invitation(later->second["id"].str()).value_or(false));
    CHECK(u.get_invitation(later->first)->is_null());
    CHECK(!u.revoke_invitation(later->second["id"].str()).value_or(true));
}

TEST(users_ported_closed_registration_refuses_invitations_but_not_resets) {
    Site site;
    auto& open_users = site.core->users();
    auto inv = open_users.create_invitation(Json("a@example.com"), Json(nullptr), "owner", Json(72));
    REQUIRE(inv.has_value());
    const std::string bob = site.add_user("bob@example.com")["id"].str();
    const auto closed_cfg = cfg_with({}, "closed");
    fa::Users closed(site.db, closed_cfg, site.clock.fn(), kTestScrypt);
    CHECK(closed.get_invitation(inv->first)->is_null());
    CHECK_EQ(code_of(closed.create_invitation(Json("b@example.com"), Json(nullptr), "owner", Json(72))), std::string("registration_closed"));
    auto reset = closed.reset_password(bob, "owner");
    REQUIRE(reset.has_value());
    CHECK(closed.get_invitation(reset->first)->at_path({"kind"}).str() == "reset");
}

TEST(users_ported_api_key_expiry_disabled_owner_and_cap) {
    Site site;
    auto& u = site.core->users();
    (void)site.add_user("admin@example.com", "admin");
    const std::string bob = site.add_user("bob@example.com")["id"].str();
    auto k = u.create_api_key(bob, Json("temp"), Json(1), Json::object());
    REQUIRE(k.has_value());
    CHECK(k->second["expires"].double_or(0) == site.clock.t + 86400);
    CHECK(u.find_api_key(k->first)->has_value());
    site.clock.advance(86401);
    CHECK(!u.find_api_key(k->first)->has_value());
    auto k2 = u.create_api_key(bob, Json(nullptr), Json(nullptr), Json::object());
    REQUIRE(k2.has_value());
    REQUIRE(u.update(bob, Json::object({{"disabled", Json(true)}})).has_value());
    CHECK(!u.find_api_key(k2->first)->has_value());   // disabled owner: key is dead
    REQUIRE(u.update(bob, Json::object({{"disabled", Json(false)}})).has_value());
    CHECK(u.find_api_key(k2->first)->has_value());
    CHECK(!u.create_api_key(bob, Json(nullptr), Json(-1), Json::object()).has_value());
    CHECK(!u.create_api_key("ghost", Json(nullptr), Json(nullptr), Json::object()).has_value());
    std::string last = "(ok)";
    for (std::size_t i = 0; i < fa::kMaxApiKeys + 1 && last == "(ok)"; ++i)
        last = code_of(u.create_api_key(bob, Json(nullptr), Json(nullptr), Json::object()));
    CHECK_EQ(last, std::string("too_many_keys"));
}

TEST(users_ported_claim_owner) {
    Site site(cfg_with({"corp.example"}));
    auto& u = site.core->users();
    CHECK_EQ(u.count_admins().value_or(-1), 0);
    CHECK_EQ(code_of(u.claim_owner(Json("me@home.example"), "short")), std::string("weak_password"));
    auto owner = u.claim_owner(Json("Me@Home.Example"), kPw, "Me");   // the bootstrap admin is exempt from the domain list
    REQUIRE(owner.has_value());
    CHECK((*owner)["id"].str() == "owner" && (*owner)["email"].str() == "me@home.example" && (*owner)["role"].str() == "admin" &&
          (*owner)["name"].str() == "Me");
    CHECK((*owner)["has_password"] == Json(true) && (*owner)["email_verified"] == Json(true));
    CHECK_EQ(u.count_admins().value_or(-1), 1);
    CHECK(u.check_password(*u.row("owner"), kPw));
    auto listed = u.list("", 50, 0);
    REQUIRE(listed.has_value());
    CHECK((*listed)["users"].size() == 1 && (*listed)["users"][0]["id"].str() == "owner");   // now a normal, listed account
    REQUIRE(u.claim_owner(Json("me@home.example"), "another fine passphrase").has_value());
    CHECK(u.check_password(*u.row("owner"), "another fine passphrase") && u.get("owner")->at_path({"name"}).str() == "Me");
    CHECK_EQ(code_of(u.claim_owner(Json("thief@home.example"), kPw)), std::string("owner_claimed"));
}

TEST(users_ported_claim_owner_refuses_address_of_another_account) {
    Site site;
    (void)site.add_user("taken@example.com");
    CHECK_EQ(code_of(site.core->users().claim_owner(Json("taken@example.com"), kPw)), std::string("email_taken"));
}

// WP-01 seat hook: a refusing check blocks account creation and re-enabling and writes nothing.
#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;

namespace {
std::int64_t users_count(Site& s) {
    auto r = s.db.one("SELECT COUNT(*) AS n FROM users WHERE email IS NOT NULL");
    return r && *r ? (**r).int_or("n", -1) : -1;
}
}   // namespace

TEST(seat_check_refuses_create_and_leaves_no_row) {
    Site s;
    std::vector<Json> asked;
    s.core->users().set_seat_check([&asked](const Json& account) -> std::optional<fa::AuthError> {
        asked.push_back(account);
        return fa::AuthError{"license_seats", "This licence covers 1 account and 1 are in use. Disable an account or get a licence with more seats.", 402, 0};
    });
    const auto before = users_count(s);
    fa::Users::CreateOptions o;
    o.password = "a perfectly fine passphrase";
    auto made = s.core->users().create(Json("new@example.com"), o);
    REQUIRE(!made.has_value());
    CHECK_EQ(made.error().status, 402);
    CHECK_EQ(made.error().code, std::string("license_seats"));
    CHECK_EQ(users_count(s), before);
    REQUIRE(asked.size() == 1);
    CHECK_EQ(asked[0]["reason"].str(), std::string("create"));
}

TEST(seat_check_refuses_reenable_only) {
    Site s;
    fa::Users::CreateOptions o;
    o.password = "a perfectly fine passphrase";
    auto made = s.core->users().create(Json("b@example.com"), o);
    REQUIRE(made.has_value());
    const std::string id = (*made)["id"].str();
    bool refuse = true;
    int calls = 0;
    s.core->users().set_seat_check([&](const Json&) -> std::optional<fa::AuthError> {
        ++calls;
        if (refuse) return fa::AuthError{"license_seats", "no seat", 402, 0};
        return std::nullopt;
    });
    REQUIRE(s.core->users().update(id, Json::object({{"disabled", true}})).has_value());   // disabling never asks
    CHECK_EQ(calls, 0);
    auto again = s.core->users().update(id, Json::object({{"disabled", false}}));
    REQUIRE(!again.has_value());
    CHECK_EQ(again.error().status, 402);
    auto row = s.core->users().row(id);
    REQUIRE(row && *row);
    CHECK((**row).truthy("disabled"));
    refuse = false;
    CHECK(s.core->users().update(id, Json::object({{"disabled", false}})).has_value());
    CHECK_EQ(calls, 2);
}

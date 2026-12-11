// Port of the assertions of tests/unit/test_auth_routes.py test_an_active_page_and_clients_without_the_header_count_
// as_activity that routes_test.cpp does not already make: odd X-Astrala-Idle values (a lone Latin-1 superscript two,
// a negative number, 40 digits) are ignored and count as activity, never a server error (see PORTED_UNIT_UI.md).
#include <string>

#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;

TEST(route_ported_odd_idle_headers_count_as_activity) {
    auto cfg = server_cfg();
    cfg.auth.session_idle_minutes = 30;
    cfg.auth.session_absolute_hours = 24;
    Site site(std::move(cfg));
    App app(site);
    (void)site.add_user("alice@example.com");
    Client c(app);
    REQUIRE(c.login("alice@example.com").status == 200);
    for (const std::string& header : {std::string("\xb2"), std::string("6\xb2" "0"), std::string("-60"), std::string(40, '9')}) {
        site.clock.advance(25 * 60);
        CHECK_EQ(c.get("/api/me", {{"X-Astrala-Idle", header}}).status, 200);
    }
}

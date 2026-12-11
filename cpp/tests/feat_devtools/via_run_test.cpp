// Core item 31 follow-up (2026-12-09): the coding workbench is for a signed-in administrator at the keyboard. A
// background run's principal (Via::run), even an administrator's, is refused on every route as an API key or a web key
// is (403 "The coding tools are for administrators."). A run never arrives over HTTP; in-process it can only read
// (Services::dispatch, core item 32), so the read routes are where the package's own check is the one that answers.
#include <format>

#include "astrala/app/services.hpp"
#include "support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_devtools();

using astrala::Json;
namespace app = astrala::app;

namespace {

app::Principal admin(app::Via via) {
    app::Principal p;
    p.id = "admin1";
    p.role = app::Role::admin;
    p.via = via;
    return p;
}

}   // namespace

TEST(devtools_refuses_a_run_principal) {
    astrala::testing::TestAppOptions o;
    o.mode = "server";
    o.principal = admin(app::Via::session);
    o.features = {&astrala_feature_devtools()};
    o.scratch = std::string(ASTRALA_REPO_ROOT) + "/.test-data/cpp-mcpfix/devtools";
    o.name = "viarun";
    astrala::testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    for (const char* path : {"/api/devtools/settings", "/api/devtools/roots", "/api/devtools/review/sessions"}) {
        // The administrator's own session: allowed (over HTTP and in-process).
        CHECK_EQ(app.get(path).status, 200);
        auto as_session = app.services().dispatch(admin(app::Via::session), "GET", path);
        REQUIRE(as_session.has_value());
        CHECK_EQ(as_session->status, 200);
        // The same administrator's background run: refused by the workbench itself.
        auto as_run = app.services().dispatch(admin(app::Via::run), "GET", path);
        REQUIRE(as_run.has_value());
        CHECK_EQ(as_run->status, 403);
        CHECK_EQ(as_run->json()["detail"].str(), std::string("The coding tools are for administrators."));
    }
}

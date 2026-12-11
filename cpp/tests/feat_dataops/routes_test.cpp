// The dataops routes over real HTTP (TestApp): Python's confirmations, status codes and error texts, admin-only in
// server mode, and a backup -> upload -> inspect -> apply round trip.
#include <chrono>
#include <print>
#include <thread>

#include "astrala/feat_dataops/redact.hpp"
#include "support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_dataops();

using namespace astrala;
using astrala::testing::TestApp;

namespace {

std::string scratch() { return std::string(ASTRALA_DATAOPS_SCRATCH) + "/routes"; }

app::Principal person(app::Role role) {
    app::Principal p;
    p.id = role == app::Role::admin ? "admin1" : "user1";
    p.email = p.id + "@example.com";
    p.role = role;
    return p;
}

Json wait_job(TestApp& t) {
    for (int i = 0; i < 300; ++i) {
        const Json j = t.get("/api/dataops/job").json();
        if (j["state"].is_string() && j["state"].str() != "running") return j;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return Json();
}

}   // namespace

TEST(routes_local_confirmations_and_round_trip) {
    TestApp t({.features = {&astrala_feature_dataops()}, .scratch = scratch(), .name = "local"});
    REQUIRE(t.ok());
    CHECK(t.services().find<feat_dataops::Redactor>() != nullptr);
    auto r = t.post("/api/dataops/backups", R"({"include_secrets": true})");
    CHECK_EQ(r.status, 400);
    CHECK_EQ(r.jstr("detail"), std::string("Secrets in an unencrypted backup need an explicit second confirmation."));
    CHECK_EQ(t.post("/api/dataops/backups", R"({"password": "short"})").jstr("detail"), std::string("Use a password of at least 8 characters."));
    CHECK_EQ(t.post("/api/dataops/backups", R"({"password": 5})").jstr("detail"), std::string("Invalid password."));
    CHECK_EQ(t.put("/api/dataops/schedule", R"({"frequency": "hourly"})").jstr("detail"), std::string("frequency must be off, daily or weekly."));
    CHECK_EQ(t.put("/api/dataops/schedule", R"({"keep": "x"})").jstr("detail"), std::string("keep must be a number."));
    CHECK_EQ(t.put("/api/dataops/schedule", R"({"keep": 61})").jstr("detail"), std::string("keep must be between 1 and 60."));
    auto s = t.put("/api/dataops/schedule", R"({"frequency": "weekly", "keep": "3"})");
    CHECK_EQ(s.status, 200);
    CHECK_EQ(s.json()["keep"].int_or(0), 3);
    CHECK_EQ(t.post("/api/dataops/restore/apply", R"({"confirm": "yes"})").jstr("detail"), std::string(R"(Confirm with {"confirm": "RESTORE"}.)"));
    CHECK_EQ(t.post("/api/dataops/me/delete", "{}").jstr("detail"), std::string(R"(Confirm with {"confirm": "DELETE"}.)"));
    // Python answers 404 for "..%2Fconfig.json"; the http library refuses an encoded "/" earlier with 400 (reported
    // to the lead: cpp/src/http/parser.cpp). Nothing is served either way; names that reach the route answer 404.
    CHECK(t.get("/api/dataops/backups/..%2Fconfig.json").status != 200);
    CHECK_EQ(t.get("/api/dataops/backups/..config.json").status, 404);
    CHECK_EQ(t.get("/api/dataops/backups/config.json").status, 404);
    CHECK_EQ(t.del("/api/dataops/backups/nope.zip").status, 404);
    auto bad = t.post("/api/dataops/restore/upload", "hello");
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string("This is not an Astrala backup (expected a .zip or .zip.enc file)."));

    auto started = t.post("/api/dataops/backups", R"({"note": "first"})");
    REQUIRE(started.status == 200);
    CHECK(started.json()["started"].bool_or(false));
    const Json job = wait_job(t);
    REQUIRE(job["state"].str() == "done");
    const std::string name = job["result"]["name"].str();
    auto list = t.get("/api/dataops/backups").json();
    CHECK_EQ(list["backups"][0]["name"].str(), name);
    CHECK_EQ(list["schedule"]["frequency"].str(), std::string("weekly"));
    CHECK(list["parts"].items().size() == 4);
    auto dl = t.get("/api/dataops/backups/" + name);
    REQUIRE(dl.status == 200);
    CHECK_EQ(dl.header("content-type"), std::string("application/octet-stream"));
    CHECK(dl.header("content-disposition").contains(name));
    auto up = t.post("/api/dataops/restore/upload", dl.body);
    REQUIRE(up.status == 200);
    const std::string uploaded = up.jstr("name");
    CHECK(uploaded.starts_with("uploaded-") && uploaded.ends_with(".zip"));
    auto pv = t.post("/api/dataops/restore/inspect", Json::object({{"name", uploaded}}).dump());
    REQUIRE(pv.status == 200);
    CHECK_EQ(pv.json()["automations_default"].str(), std::string("off"));
    auto ap = t.post("/api/dataops/restore/apply", Json::object({{"confirm", "RESTORE"}, {"token", pv.json()["token"]}}).dump());
    REQUIRE(ap.status == 200);
    CHECK(ap.json()["restart_required"].bool_or(false));
    CHECK(ap.json()["safety_backup"].str().starts_with("astrala-"));
    CHECK(t.get("/api/dataops/backups").json()["restart"]["required"].bool_or(false));
    CHECK_EQ(t.post("/api/dataops/restore/cancel", "{}").json()["cleared"].int_or(-1), 0);
    auto ex = t.get("/api/dataops/me/export");
    CHECK_EQ(ex.status, 200);
    CHECK_EQ(ex.header("content-type"), std::string("application/zip"));
    CHECK(ex.header("content-disposition").contains("astrala-my-data-owner.zip"));
    CHECK_EQ(t.del("/api/dataops/backups/" + name).status, 200);
}

TEST(routes_server_mode_admin_only) {
    {
        TestApp u({.features = {&astrala_feature_dataops()}, .mode = "server", .principal = person(app::Role::user), .scratch = scratch(), .name = "user"});
        REQUIRE(u.ok());
        CHECK_EQ(u.get("/api/dataops/backups").status, 403);
        CHECK_EQ(u.post("/api/dataops/backups", "{}").status, 403);
        CHECK_EQ(u.post("/api/dataops/restore/upload", "PK\x03\x04").status, 403);
        auto ex = u.get("/api/dataops/me/export");
        CHECK_EQ(ex.status, 200);
        CHECK(ex.header("content-disposition").contains("astrala-my-data-user1.zip"));
    }
    {
        TestApp anon({.features = {&astrala_feature_dataops()}, .mode = "server", .principal = std::nullopt, .scratch = scratch(), .name = "anon"});
        REQUIRE(anon.ok());
        CHECK_EQ(anon.get("/api/dataops/me/export").status, 401);
        CHECK_EQ(anon.get("/api/dataops/backups").status, 401);
    }
    {
        TestApp a({.features = {&astrala_feature_dataops()}, .mode = "server", .principal = person(app::Role::admin), .scratch = scratch(), .name = "admin"});
        REQUIRE(a.ok());
        CHECK_EQ(a.get("/api/dataops/backups").status, 200);
    }
}

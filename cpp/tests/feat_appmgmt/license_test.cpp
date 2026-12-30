// The licence feature: key file reading (throwaway keys refused when bundled), trial, install / remove, the 402
// gate, revocations with replay protection, clock set backwards, seats. Signing uses the in-memory test keys of
// tests/license/signer.hpp (never a keychain).
#include <cstdlib>
#include <format>

#include "http/testenv.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "features.hpp"
#include "helpers.hpp"
#include "license/signer.hpp"
#include "license_feature.hpp"
#include "support.hpp"
#include "test.hpp"
#include "db/win_acl.hpp"

using namespace appmgmt_test;
using namespace astrala::license;
using namespace astrala::license::testing;
using astrala::Json;
using astrala::appmgmt::LicenseService;
using astrala::testing::TestApp;

namespace {

constexpr std::int64_t kDaySec = 86400;

std::string key_file(std::string_view name, bool required, std::string_view comment = "") {
    const auto dir = scratch("lic-keys-" + std::string(name));
    Json k = Json::object({{"public_key_pem", Json(spki_pem(key_a().pub.point))}});
    Json keys = Json::array();
    keys.push_back(std::move(k));
    Json data = Json::object({{"required", Json(required)}, {"released", Json()}, {"keys", std::move(keys)}});
    if (!comment.empty()) data.set("_comment", Json(std::string(comment)));
    write_file(dir / "license_keys.json", astrala::python_json_dumps(data));
    return (dir / "license_keys.json").string();
}

astrala::appmgmt::EnvFn env_of(std::map<std::string, std::string> m) {
    return [m = std::move(m)](std::string_view n) -> std::optional<std::string> {
        auto it = m.find(std::string(n));
        return it == m.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
}

std::int64_t micros(std::int64_t s) { return s * 1'000'000; }

struct LicApp {
    explicit LicApp(std::string_view name, bool required, std::string mode = "local") {
        base_env();
        ::setenv("ASTRALA_LICENSE_KEYS_FILE", key_file(name, required).c_str(), 1);
        ::setenv("ASTRALA_LICENSE_MACHINE_UUID", "11111111-2222-3333-4444-555555555555", 1);
        astrala::testing::TestAppOptions o;
        o.features = {&astrala::appmgmt::engines_feature(), &astrala::appmgmt::appx_feature(), &astrala::appmgmt::license_feature()};
        o.mode = std::move(mode);
        o.name = std::string(name);
        if (o.mode == "server") o.principal = astrala::app::Principal{.id = "adm", .email = "", .name = "A", .role = astrala::app::Role::admin};
        app = std::make_unique<TestApp>(std::move(o));
        ::unsetenv("ASTRALA_LICENSE_KEYS_FILE");
    }
    std::unique_ptr<TestApp> app;
};

}   // namespace

TEST(license_key_config) {
    const auto f = key_file("cfg", true);
    auto cfg = astrala::appmgmt::build_key_config("/nonexistent", env_of({{"ASTRALA_LICENSE_KEYS_FILE", f}}));
    CHECK(cfg.required);
    CHECK_EQ(cfg.keys.size(), 1u);
    CHECK_EQ(cfg.source, std::string("test override"));
    // a bundled build ignores the override
    auto bundled = astrala::appmgmt::build_key_config("/nonexistent", env_of({{"ASTRALA_LICENSE_KEYS_FILE", f}, {"ASTRALA_BUNDLED", "1"}}));
    CHECK(!bundled.required);
    CHECK(bundled.keys.empty());
    // throwaway developer keys: refused in a bundled build (the build's own file), accepted in the source tree
    const auto root = scratch("lic-root");
    write_file(root / "resources/license_keys.json",
               astrala::python_json_dumps(Json::object({{"_comment", Json("THROWAWAY development keys (tools/dev_license.py)")},
                                                        {"required", Json(true)}, {"keys", Json::array()}})));
    auto t = astrala::appmgmt::build_key_config(root.string(), env_of({{"ASTRALA_BUNDLED", "1"}}));
    CHECK(t.required);
    CHECK(t.keys.empty());
    CHECK(!t.errors.empty());
    // broken file in a bundled build stays required
    write_file(root / "resources/license_keys.json", "{nope");
    CHECK(astrala::appmgmt::build_key_config(root.string(), env_of({{"ASTRALA_BUNDLED", "1"}})).required);
    CHECK(!astrala::appmgmt::build_key_config(root.string(), env_of({})).required);
}

TEST(license_gate_paths) {
    using astrala::appmgmt::gate_allows;
    CHECK(gate_allows("GET", "/api/license"));
    CHECK(gate_allows("GET", "/"));
    CHECK(!gate_allows("POST", "/api/chats"));
    CHECK(!gate_allows("GET", "/api/license/../chats"));
}

TEST(license_trial_install_gate_http) {
    astrala::clock::TestClock clock(micros(kT0 + 10 * kDaySec));
    LicApp a("lic-http", true);
    REQUIRE(a.app->ok());
    auto v = a.app->get("/api/license");
    CHECK_EQ(v.status, 200);
    CHECK_EQ(v.json()["state"].str(), std::string("trial"));
    CHECK_EQ(v.json()["required"].bool_or(false), true);
    // 15 days later: the trial is over; the API answers 402, the licence routes stay open
    clock.set_wall(micros(kT0 + 26 * kDaySec));
    auto blocked = a.app->post("/api/engines/check", "{}");
    CHECK_EQ(blocked.status, 402);
    CHECK_EQ(blocked.header("x-astrala-license"), std::string("trial_expired"));
    CHECK_EQ(blocked.header("cache-control"), std::string("no-store"));
    CHECK_EQ(a.app->get("/api/license").status, 200);
    CHECK_EQ(a.app->get("/api/appx/prefs").status, 200);   // reads and the app extras stay open
    // install a signed licence
    const auto k = key_a();
    const std::string text = sign_license(k, sample_license(k.pub.key_id));
    auto bad = a.app->post("/api/license", R"({"text":"ASTRALA-LICENSE-1.garbage"})");
    CHECK_EQ(bad.status, 400);
    CHECK(!bad.json()["code"].str().empty());
    auto ok = a.app->post("/api/license", astrala::python_json_dumps(Json::object({{"text", Json(text)}})));
    CHECK_EQ(ok.status, 200);
    CHECK_EQ(ok.json()["state"].str(), std::string("licensed"));
    CHECK_EQ(a.app->post("/api/engines/check", "{}").status != 402, true);
    // stored as Python does: data/astrala.lic, mode 0600
    const auto lic = std::filesystem::path(a.app->services().paths().data) / "astrala.lic";
    CHECK(std::filesystem::exists(lic));
#if ASTRALA_WINDOWS
    CHECK(astrala::test::win::owner_only(lic));
#else
    CHECK((std::filesystem::status(lic).permissions() & std::filesystem::perms::group_read) == std::filesystem::perms::none);
#endif
    // the clock set back by days: Python keeps the high-water mark, the licence stays valid until it expires
    clock.set_wall(micros(kT0 + 2 * kDaySec));
    auto back = a.app->get("/api/license");
    CHECK_EQ(back.status, 200);
    // remove
    clock.set_wall(micros(kT0 + 30 * kDaySec));
    CHECK_EQ(a.app->del("/api/license").status, 200);
    CHECK_EQ(a.app->post("/api/engines/check", "{}").status, 402);
    // machine code: admin only route, answers
    auto m = a.app->get("/api/license/machine");
    CHECK_EQ(m.status, 200);
}

TEST(license_revocation_replay) {
    astrala::clock::TestClock clock(micros(kT0 + 10 * kDaySec));
    LicApp a("lic-rev", true);
    REQUIRE(a.app->ok());
    const auto k = key_a();
    const auto lic = sample_license(k.pub.key_id);
    REQUIRE(a.app->post("/api/license", astrala::python_json_dumps(Json::object({{"text", Json(sign_license(k, lic))}}))).status == 200);
    RevocationList newer;
    newer.key_id = k.pub.key_id;
    newer.issued = kT0 + 9 * kDaySec;
    newer.revoked.push_back({lic.id, "chargeback", kT0 + 8 * kDaySec});
    RevocationList older = newer;
    older.issued = kT0 + 5 * kDaySec;
    older.revoked.clear();
    auto r1 = a.app->post("/api/license", astrala::python_json_dumps(Json::object(
                                              {{"text", Json(sign_doc(k, kRevokedPrefix, *revocation_payload_json(newer)))}})));
    CHECK_EQ(r1.status, 200);
    CHECK_EQ(a.app->get("/api/license").json()["state"].str(), std::string("invalid"));
    // an older list cannot take the revocation back
    auto r2 = a.app->post("/api/license", astrala::python_json_dumps(Json::object(
                                              {{"text", Json(sign_doc(k, kRevokedPrefix, *revocation_payload_json(older)))}})));
    CHECK(r2.status == 200 || r2.status == 400);
    CHECK_EQ(a.app->get("/api/license").json()["state"].str(), std::string("invalid"));
    auto kv = astrala::db::kv_get(a.app->services().db(), "license.revocations");
    REQUIRE(kv.has_value());
    CHECK_EQ((*kv)["issued"].int_or(0), kT0 + 9 * kDaySec);
}

TEST(license_not_required_open) {
    LicApp a("lic-open", false);
    REQUIRE(a.app->ok());
    CHECK(a.app->post("/api/engines/check", "{}").status != 402);
    auto v = a.app->get("/api/license");
    CHECK_EQ(v.json()["required"].bool_or(true), false);
}

TEST(license_service_seats_and_trial_days) {
    astrala::clock::TestClock clock(micros(kT0 + 10 * kDaySec));
    LicApp a("lic-seats", true, "server");
    REQUIRE(a.app->ok());
    auto svc = a.app->services().find<LicenseService>();
    REQUIRE(svc != nullptr);
    auto& db = a.app->services().db();
    REQUIRE(db.execute("CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, disabled INTEGER NOT NULL DEFAULT 0)", {}).has_value());
    for (int i = 0; i < 4; ++i)
        REQUIRE(db.execute("INSERT INTO users (id, email) VALUES (?, ?)", {astrala::db::Value(std::format("u{}", i)),
                                                                          astrala::db::Value(std::format("u{}@example.com", i))}).has_value());
    CHECK(svc->check_new_seat(1).has_value());   // the fifth seat is free
    REQUIRE(db.execute("INSERT INTO users (id, email) VALUES ('u9', 'u9@example.com')", {}).has_value());
    auto full = svc->check_new_seat(1);
    CHECK(!full.has_value());
    if (!full) {
        CHECK_EQ(full.error().code, std::string("license_seats"));
        CHECK_EQ(full.error().status, 402);
    }
    // a non-admin GET of the view is allowed; POST is admin only in the policy
    CHECK_EQ(a.app->get("/api/license").status, 200);
}

TEST(license_before_start_refuses_when_blocked) {
    astrala::clock::TestClock clock(micros(kT0 + 10 * kDaySec));
    LicApp a("lic-start", true);
    REQUIRE(a.app->ok());
    CHECK(!a.app->services().check_before_start("fake", Json::object()).has_value());   // trial: allowed
    clock.set_wall(micros(kT0 + 30 * kDaySec));
    auto no = a.app->services().check_before_start("fake", Json::object({{"model", Json("m")}}));
    REQUIRE(no.has_value());
    CHECK_EQ(no->status, 402);
    CHECK(no->message.starts_with("Astrala is not licensed: "));
    // licensed again: allowed
    const auto k = key_a();
    REQUIRE(a.app->post("/api/license", astrala::python_json_dumps(Json::object({{"text", Json(sign_license(k, sample_license(k.pub.key_id)))}}))).status == 200);
    CHECK(!a.app->services().check_before_start("load", Json::object()).has_value());
}

TEST(license_before_seat_hook) {
    astrala::clock::TestClock clock(micros(kT0 + 10 * kDaySec));
    LicApp a("lic-seathook", true, "server");
    REQUIRE(a.app->ok());
    auto& db = a.app->services().db();
    REQUIRE(db.execute("CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, role TEXT, disabled INTEGER NOT NULL DEFAULT 0)", {}).has_value());
    for (int i = 0; i < 5; ++i)
        REQUIRE(db.execute("INSERT INTO users (id, email, role) VALUES (?, ?, 'admin')",
                           {astrala::db::Value(std::format("u{}", i)), astrala::db::Value(std::format("u{}@example.com", i))}).has_value());
    auto no = a.app->services().check_before_seat(Json::object({{"reason", Json("create")}}));
    REQUIRE(no.has_value());
    CHECK_EQ(no->status, 402);
    CHECK_EQ(no->message, std::string("The trial allows 5 accounts and 5 are in use. Disable an account or get a licence with more seats."));
    REQUIRE(db.execute("UPDATE users SET disabled=1 WHERE id='u4'", {}).has_value());
    CHECK(!a.app->services().check_before_seat(Json::object({{"reason", Json("enable")}})).has_value());
}

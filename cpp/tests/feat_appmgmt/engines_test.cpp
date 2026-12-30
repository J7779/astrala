// Engines: the read-only list for non-maintainers, admin-only policy, the maintainer tools against a fake release
// server on 127.0.0.1:18650-18699 (no downloads). The engines ship with the app as one program (astrala-engine):
// installing, upgrading or selecting a llama.cpp runtime from the app is refused, and nothing is written under
// <data>/engines; history and audit rows.
#include <cstdlib>
#include <sys/stat.h>
#include <filesystem>
#include <fstream>
#include <format>

#include "http/testenv.hpp"
#include "astrala/db/database.hpp"
#include "astrala/platform/paths.hpp"
#include "engines.hpp"
#include "features.hpp"
#include "helpers.hpp"
#include "programs.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace appmgmt_test;
using astrala::Json;
using astrala::appmgmt::Engines;
using astrala::testing::TestApp;
namespace stdfs = std::filesystem;

namespace {

struct EngApp {
    EngApp(std::string name, bool maintainer, FakeServer* fake, std::string mode = "local",
           astrala::app::Role role = astrala::app::Role::admin) {
        base_env();
        if (maintainer) ::setenv("ASTRALA_MAINTAINER", "1", 1);
        else ::unsetenv("ASTRALA_MAINTAINER");
        if (fake != nullptr) ::setenv("ASTRALA_ENGINES_FAKE_INDEX", fake->base().c_str(), 1);
        else ::unsetenv("ASTRALA_ENGINES_FAKE_INDEX");
        const auto data = scratch("eng-data-" + name);
        ::setenv("ASTRALA_DATA", data.string().c_str(), 1);   // the scratch data folder (never looked at for engines)
        astrala::testing::TestAppOptions o;
        o.features = {&astrala::appmgmt::engines_feature(), &astrala::appmgmt::license_feature()};
        o.mode = std::move(mode);
        o.name = std::move(name);
        if (o.mode == "server") o.principal = astrala::app::Principal{.id = "u1", .email = "", .name = "U", .role = role};
        app = std::make_unique<TestApp>(std::move(o));
        engines = data / "engines";
        runtimes = engines / "runtimes";
    }
    ~EngApp() {
        ::unsetenv("ASTRALA_MAINTAINER");
        ::unsetenv("ASTRALA_ENGINES_FAKE_INDEX");
        ::unsetenv("ASTRALA_ENGINES_LLAMA_PIN");
    }
    EngApp(const EngApp&) = delete;
    EngApp& operator=(const EngApp&) = delete;
    Json wait_job() {
        auto e = app->services().find<Engines>();
        if (e) e->wait_idle();
        return app->get("/api/engines/job").json()["job"];
    }
    std::unique_ptr<TestApp> app;
    stdfs::path engines, runtimes;
};

}   // namespace

TEST(engines_registry) {
    const auto& r = astrala::appmgmt::registry();
    CHECK_EQ(r.size(), 13u);
    for (const auto& c : r) CHECK(!c.source.starts_with("pip:") && c.id != "python" && c.id.find("mlx") == std::string::npos);
    CHECK(astrala::appmgmt::find_component("whisper-cpp") != nullptr);
    CHECK(astrala::appmgmt::find_component("stable-diffusion-cpp") != nullptr);
    astrala::appmgmt::Component pipc = *astrala::appmgmt::find_component("llama-cpp");
    pipc.id = "numpy";
    pipc.source = "pip:numpy";
    CHECK(!astrala::appmgmt::validate_component(pipc).has_value());
    for (const auto& c : r) CHECK(astrala::appmgmt::validate_component(c).has_value());
    CHECK(astrala::appmgmt::find_component("llama-cpp") != nullptr);
    CHECK_EQ(astrala::appmgmt::engine_kinds().size(), 8u);
}

TEST(engines_url_rules) {
    auto env = [](std::string_view n) -> std::optional<std::string> {
        if (n == "ASTRALA_ENGINES_FAKE_INDEX") return std::string("http://127.0.0.1:18650");
        return std::nullopt;
    };
    using astrala::appmgmt::check_engine_url;
    CHECK(check_engine_url("https://github.com/x", env).has_value());
    CHECK(check_engine_url("http://127.0.0.1:18650/x", env).has_value());
    CHECK(!check_engine_url("http://127.0.0.1:18651/x", env).has_value());
    CHECK(!check_engine_url("http://github.com/x", env).has_value());
    CHECK(!check_engine_url("https://github.com:8443/x", env).has_value());
    CHECK(!check_engine_url("https://u:p@github.com/x", env).has_value());
    auto bad = check_engine_url("https://evil.example.com/x", env);
    REQUIRE(!bad.has_value());
    CHECK_EQ(bad.error().message, std::string("Host evil.example.com is not on the allow-list."));
    auto none = [](std::string_view) -> std::optional<std::string> { return std::string("http://10.0.0.1:80"); };
    CHECK(astrala::appmgmt::fake_index(none).empty());
}

TEST(engines_list_non_maintainer) {
    EngApp a("eng-list", false, nullptr);
    REQUIRE(a.app->ok());
    auto r = a.app->get("/api/engines");
    CHECK_EQ(r.status, 200);
    const Json j = r.json();
    CHECK_EQ(j["maintainer"].bool_or(true), false);
    CHECK_EQ(j["components"].size(), 13u);
    CHECK(j.find("runtimes") == nullptr);
    const Json& c0 = j["components"][0];
    CHECK(c0.find("versions") == nullptr);
    CHECK(c0.find("updatable") == nullptr);
    CHECK(c0.find("installed") != nullptr);
    CHECK_EQ(a.app->post("/api/engines/check", "{}").status, 404);
    CHECK_EQ(a.app->post("/api/engines/check", "{}").jstr("detail"), std::string(astrala::appmgmt::kMaintainerOff));
    CHECK_EQ(a.app->get("/api/engines/history").status, 404);
    CHECK_EQ(a.app->get("/api/engines/setup-llama").status, 200);
    CHECK_EQ(a.app->get("/api/engines/boot").status, 200);
}

TEST(engines_admin_only_in_server_mode) {
    EngApp a("eng-user", false, nullptr, "server", astrala::app::Role::user);
    REQUIRE(a.app->ok());
    CHECK_EQ(a.app->get("/api/engines").status, 403);
    CHECK_EQ(a.app->post("/api/engines/setup-llama", "{}").status, 403);
}

TEST(engines_server_mode_updates_off) {
    EngApp a("eng-srv", false, nullptr, "server", astrala::app::Role::admin);
    REQUIRE(a.app->ok());
    auto r = a.app->post("/api/engines/setup-llama", "{}");
    CHECK_EQ(r.status, 403);
    CHECK(r.jstr("detail").starts_with("Server mode: updating and restarting are off."));
}

TEST(engines_maintainer_tools_install_nothing) {
    FakeServer fake;
    REQUIRE(fake.ok());
    EngApp a("eng-maint", true, &fake);
    REQUIRE(a.app->ok());
    auto list = a.app->get("/api/engines");
    REQUIRE(list.json()["maintainer"].bool_or(false));
    // llama.cpp has no version index any more (it is built into astrala-engine)
    CHECK_EQ(a.app->post("/api/engines/check", R"({"id":"llama-cpp","force":true})").status, 404);
    CHECK_EQ(a.app->post("/api/engines/check", R"({"id":"nope"})").status, 404);
    CHECK_EQ(a.app->post("/api/engines/install", R"({"id":"mlx","version":"1.0"})").status, 404);   // MLX is gone
    CHECK_EQ(a.app->post("/api/engines/install", R"({"id":"whisper-cpp","version":"1.0"})").status, 400);   // link only
    CHECK_EQ(a.app->post("/api/engines/install", R"({"id":"nope","version":"1.0"})").status, 404);
    auto llama = a.app->post("/api/engines/install", R"({"id":"llama-cpp","version":"b9001"})");
    CHECK_EQ(llama.status, 400);
    CHECK(llama.jstr("detail").find("cannot be changed from here") != std::string::npos);
    CHECK_EQ(a.app->post("/api/engines/preview", R"({"id":"llama-cpp","version":"b9001"})").status, 400);
    CHECK_EQ(a.app->post("/api/engines/install", R"({"id":5})").status, 400);
    CHECK_EQ(a.app->post("/api/engines/install", std::string(5000, ' ')).status, 413);
    // runtime selection: only the engine built into the app
    auto bad = a.app->post("/api/engines/runtime", R"({"tag":"b9001"})");
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string(astrala::appmgmt::kEngineShipsWithApp));
    auto sel = a.app->post("/api/engines/runtime", R"({"tag":"bundled"})");
    CHECK_EQ(sel.status, 200);
    REQUIRE(sel.json()["runtimes"].size() == 1u);
    CHECK_EQ(sel.json()["runtimes"][0]["tag"].str(), std::string("bundled"));
    CHECK(sel.json()["runtimes"][0]["active"].bool_or(false));
    CHECK(a.app->get("/api/engines/job").json()["job"].is_null());
    auto hist = a.app->get("/api/engines/history").json()["history"];
    CHECK_EQ(hist.size(), 1u);   // the "bundled" selection
    auto audits = a.app->services().db().query("SELECT tool, ok FROM audit_log WHERE source = 'engines'", {});
    REQUIRE(audits.has_value());
    CHECK(audits->size() >= 2);
    auto rs = a.app->post("/api/engines/restart", "{}");   // TestApp installs no restart handler
    CHECK_EQ(rs.status, 409);
    CHECK_EQ(rs.jstr("detail"), std::string("This launch mode cannot restart itself; restart Astrala by hand."));
    std::error_code ec;
    CHECK(!stdfs::exists(a.runtimes, ec));
    CHECK(!stdfs::exists(a.engines / "llama", ec));
}

TEST(engines_setup_llama_ships_with_the_app) {
    EngApp a("eng-setup", false, nullptr);
    REQUIRE(a.app->ok());
    const auto envdir = scratch("eng-setup-bin");
    const std::string saved_engines_dir = std::getenv("ASTRALA_ENGINES_DIR") ? std::getenv("ASTRALA_ENGINES_DIR") : "";   // NOLINT(concurrency-mt-unsafe)
    ::setenv("ASTRALA_ENGINES_DIR", envdir.string().c_str(), 1);
    // A developer checkout may hold a real astrala-engine (build folder or engines/build/bin, the last places looked).
    const bool dev_engine = astrala::platform::engine_program().has_value();
    auto st = a.app->get("/api/engines/setup-llama").json();
    CHECK_EQ(st["pin"].str(), std::string("astrala-engine"));
    CHECK_EQ(st["can_install"].bool_or(true), false);
    CHECK_EQ(st["reason"].str(), std::string(astrala::appmgmt::kEngineShipsWithApp));
    CHECK_EQ(st["available"].bool_or(false), dev_engine);
    if (!dev_engine) {
        auto r = a.app->post("/api/engines/setup-llama", "{}");
        CHECK_EQ(r.status, 409);
        CHECK_EQ(r.jstr("detail"), std::string(astrala::appmgmt::kEngineShipsWithApp));
    }
    // a stand-in astrala-engine: `astrala-engine llama-server --version` answers like llama.cpp
#if ASTRALA_WINDOWS   // no shell script can stand in for a program there
    (void)astrala::testing::copy_program(ASTRALA_AM_FAKE_LLAMA, envdir / "astrala-engine");
#else
    {
        std::ofstream f(envdir / "astrala-engine");
        f << "#!/bin/sh\n[ \"$1\" = llama-server ] && [ \"$2\" = --version ] && echo \"version: 1.1.1 (fake)\"\nexit 0\n";
    }
    test_chmod((envdir / "astrala-engine"), 0755);
    test_chmod(envdir, 0755);
#endif
    auto after = a.app->get("/api/engines/setup-llama").json();
    CHECK_EQ(after["available"].bool_or(false), true);
    auto again = a.app->post("/api/engines/setup-llama", "{}");
    CHECK_EQ(again.status, 200);
    CHECK_EQ(again.json()["already"].bool_or(false), true);
    const auto listed = a.app->get("/api/engines");
    const Json comps = listed.json()["components"];
    bool llama = false, acestep = false;
    for (std::size_t i = 0; i < comps.size(); ++i) {
        if (comps[i]["id"].str() == "llama-cpp") {
            llama = true;
            CHECK_EQ(comps[i]["installed"].str(), std::string("1.1.1 (fake)"));
            CHECK_EQ(comps[i]["note"].str(), std::string("astrala-engine"));
        }
        if (comps[i]["id"].str() == "acestep-cpp") {
            acestep = true;
            CHECK_EQ(comps[i]["installed"].str(), std::string("installed"));
        }
    }
    if (!llama || !acestep) std::fprintf(stderr, "  /api/engines answered %d: %s\n", listed.status, listed.body.substr(0, 2000).c_str());
    CHECK(llama && acestep);
    auto eng = a.app->services().find<Engines>();
    REQUIRE(eng != nullptr);
    const auto cmd = eng->llama_binary();
    REQUIRE(cmd.has_value());
    CHECK_EQ(cmd->first.size(), std::size_t{2});
    CHECK_EQ(cmd->first[0], (envdir / (std::string("astrala-engine") + astrala::testing::kExe)).make_preferred().string());
    CHECK_EQ(cmd->first[1], std::string("llama-server"));
    std::error_code ec;
    CHECK(!stdfs::exists(a.engines, ec) || stdfs::is_empty(a.engines, ec));   // nothing written under <data>/engines
    // back to the empty engines folder of helpers.cpp (never unset: unset would let the real engine be found)
    ::setenv("ASTRALA_ENGINES_DIR", saved_engines_dir.c_str(), 1);
}

TEST(engines_hf_import_route) {
    EngApp a("eng-import", false, nullptr);
    REQUIRE(a.app->ok());
    // A fake user cache in scratch; the real ~/.cache/huggingface is never looked at.
    const stdfs::path hub = scratch("eng-import-hub");
    auto blob = [&](std::string_view folder, std::string_view file, std::string_view text) {
        const stdfs::path r = hub / std::string(folder);
        std::error_code ec;
        stdfs::create_directories(r / "blobs", ec);
        stdfs::create_directories(r / "snapshots" / "c1", ec);
        std::ofstream(r / "blobs" / "e1") << text;
        stdfs::create_symlink(stdfs::path("../../blobs/e1"), r / "snapshots" / "c1" / std::string(file), ec);
    };
    blob("models--org--Tiny-GGUF", "tiny.gguf", "gguf");
    blob("models--mlx-community--Tiny-4bit", "model.safetensors", "mlx");
    blob("models--ggerganov--whisper.cpp", "ggml-tiny.bin", "w");
    ::setenv("HF_HUB_CACHE", hub.string().c_str(), 1);
    auto l = a.app->get("/api/engines/hf-import");
    CHECK_EQ(l.status, 200);
    const Json repos = l.json()["repos"];
    CHECK_EQ(repos.size(), 2u);
    CHECK_EQ(l.json()["dest"].str(), a.app->services().paths().hf_hub);
    CHECK_EQ(a.app->post("/api/engines/hf-import", "{}").status, 400);   // confirm is required
    CHECK_EQ(a.app->post("/api/engines/hf-import", R"({"confirm":true,"repos":"x"})").status, 400);
    CHECK_EQ(a.app->post("/api/engines/hf-import", R"({"confirm":true,"repos":[]})").status, 400);
    auto one = a.app->post("/api/engines/hf-import", R"({"confirm":true,"repos":["org/Tiny-GGUF"]})");
    CHECK_EQ(one.status, 200);
    REQUIRE(one.json()["results"].size() == 1);
    CHECK(one.json()["results"][0]["moved"].bool_or(false));
    const stdfs::path dest(a.app->services().paths().hf_hub);
    std::error_code ec;
    CHECK(stdfs::is_regular_file(dest / "models--org--Tiny-GGUF" / "snapshots" / "c1" / "tiny.gguf", ec));
    CHECK(!stdfs::exists(hub / "models--org--Tiny-GGUF", ec));
    auto rest = a.app->post("/api/engines/hf-import", R"({"confirm":true})");
    CHECK_EQ(rest.status, 200);
    CHECK_EQ(rest.json()["results"].size(), 1u);
    CHECK(stdfs::exists(hub / "models--mlx-community--Tiny-4bit", ec));   // MLX is never moved
    ::unsetenv("HF_HUB_CACHE");
    auto audits = a.app->services().db().query("SELECT tool FROM audit_log WHERE tool = 'engines.hf_import'", {});
    REQUIRE(audits.has_value());
    CHECK_EQ(audits->size(), 2u);
}

TEST(engines_server_mode_user_cannot_import) {
    EngApp a("eng-import-user", false, nullptr, "server", astrala::app::Role::user);
    REQUIRE(a.app->ok());
    CHECK_EQ(a.app->get("/api/engines/hf-import").status, 403);
    CHECK_EQ(a.app->post("/api/engines/hf-import", R"({"confirm":true})").status, 403);
}

// The 12 routes of feature "providers" through the core's pipeline (TestApp), and _no_locations.
#include "astrala/app/feature.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_providers/manager.hpp"
#include "fake.hpp"
#include "routes.hpp"
#include "support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_providers();

using astrala::Json;
namespace fp = astrala::feat_providers;

namespace {

astrala::testing::TestApp make_app(std::string name, std::string mode = "local") {
    astrala::testing::TestAppOptions o;
    o.features = {&astrala_feature_providers()};
    o.mode = std::move(mode);
    o.name = std::move(name);
    o.scratch = std::string(ASTRALA_FP_SCRATCH) + "/routes";
    return astrala::testing::TestApp(std::move(o));
}

// Point the built-in remotes at closed loopback ports first: tests never probe a real Ollama / LM Studio.
void park_builtins(astrala::testing::TestApp& app) {
    CHECK_EQ(app.put("/api/providers/ollama", R"({"url": "http://127.0.0.1:18456"})").status, 200);
    CHECK_EQ(app.put("/api/providers/lmstudio", R"({"url": "http://127.0.0.1:18457"})").status, 200);
}

}   // namespace

TEST(routes_providers_crud) {
    auto app = make_app("crud");
    park_builtins(app);
    auto r = app.get("/api/providers");
    CHECK_EQ(r.status, 200);
    CHECK(r.json()["providers"].size() == 2U);
    r = app.post("/api/providers", R"({"url": "nope"})");
    CHECK_EQ(r.status, 400);
    CHECK(r.json()["detail"] == Json("Enter a full http(s) URL, e.g. http://127.0.0.1:8000"));
    r = app.post("/api/providers", R"({"name": "My Box", "url": "http://127.0.0.1:18458/v1/", "api_key": " k "})");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.jstr("id"), std::string("custom-my-box"));
    r = app.post("/api/providers", R"({"name": "My Box", "url": "http://127.0.0.1:18458/v1"})");
    CHECK_EQ(r.jstr("id"), std::string("custom-my-box-2"));
    CHECK_EQ(app.put("/api/providers/missing", R"({"enabled": false})").status, 404);
    r = app.del("/api/providers/ollama");
    CHECK_EQ(r.status, 400);
    CHECK(r.json()["detail"] == Json("Only custom endpoints can be removed."));
    CHECK_EQ(app.del("/api/providers/custom-my-box").status, 200);
    CHECK_EQ(app.del("/api/providers/custom-my-box").status, 400);
    CHECK_EQ(app.post("/api/providers", "[1]").status, 422);
}

TEST(routes_models_load_info_unload) {
    auto app = make_app("models");
    park_builtins(app);
    auto mgr = app.services().find<fp::ProviderManager>();
    REQUIRE(mgr != nullptr);
    auto fake = std::make_shared<fptest::FakeProvider>();
    mgr->add_provider(fake);
    auto r = app.get("/api/models?refresh=1");
    CHECK_EQ(r.status, 200);
    for (const char* k : {"models", "current", "default", "providers", "loaded"}) CHECK(r.json().contains(k));
    CHECK(r.json()["models"].size() >= 3U);
    CHECK_EQ(app.get("/api/models?refresh=x").status, 422);
    r = app.post("/api/models/load", "{}");
    CHECK_EQ(r.status, 400);
    CHECK(r.json()["detail"] == Json("model is required"));
    CHECK_EQ(app.post("/api/models/load", R"({"model": "nope::a"})").status, 400);
    r = app.post("/api/models/load", R"({"model": "fake::a", "context": "abc"})");
    CHECK_EQ(r.status, 400);
    CHECK(r.json()["detail"] == Json("context must be a number of tokens"));
    r = app.post("/api/models/load", R"({"model": "fake::a", "context": 100})");
    CHECK_EQ(r.status, 400);
    CHECK(r.json()["detail"] == Json("context must be at least 512 tokens. Nothing was changed."));
    r = app.post("/api/models/load", R"({"model": "a"})");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.jstr("model"), std::string("fake::a"));
    fptest::sleep_for(0.2);
    CHECK_EQ(mgr->status("fake::a")["state"].str(), std::string("ready"));
    r = app.get("/api/models/info?model=fake::a");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.jstr("state"), std::string("ready"));
    CHECK(r.json()["context"].contains("current"));
    CHECK_EQ(app.get("/api/models/info?model=zz::a").status, 404);
    CHECK_EQ(app.get("/api/models/info").status, 422);
    r = app.get("/api/models/loaded");
    CHECK_EQ(r.status, 200);
    for (const char* k : {"loaded", "queue", "llama_processes", "mlx_bytes", "embedders", "events", "process_bytes"}) CHECK(r.json().contains(k));
    CHECK(r.json()["loaded"].size() == 1U);
    r = app.put("/api/models/context", R"({"model": "fake::a", "context": 4096})");
    CHECK_EQ(r.status, 200);
    CHECK(r.json()["context"]["default"] == Json(4096));
    CHECK(app.post("/api/models/sleep", R"({"model": "fake::a"})").json()["ok"] == Json(true));
    CHECK(app.post("/api/models/unload", "").json()["unloaded"] == Json(0));
    r = app.post("/api/models/delete", R"({"type": "gguf", "name": "a", "confirm": "b"})");
    CHECK_EQ(r.status, 400);
    CHECK(r.json()["detail"] == Json("type, name and a matching confirm are required"));
}

TEST(routes_no_locations) {
    const Json v = Json::parse(R"({"id": "/x", "path": "/p", "url": "u", "note": "http://h", "deep": [{"file": 1, "name": "~/n", "k": "~/k"}], "n": 3})").value();
    const Json out = fp::no_locations(v);
    CHECK(out == Json::parse(R"({"id": "/x", "deep": [{"name": "~/n"}], "n": 3})").value());
}

TEST(routes_model_context_for_chats) {
    auto app = make_app("modelctx");
    park_builtins(app);
    auto mgr = app.services().find<fp::ProviderManager>();
    mgr->add_provider(std::make_shared<fptest::FakeProvider>());
    auto mc = app.services().find<astrala::feat_chats::ModelContext>();
    REQUIRE(mc != nullptr);
    CHECK(mc->context_arg("fake::a", Json()).value() == std::nullopt);
    CHECK(mc->context_arg("fake::a", Json("0")).value() == std::nullopt);
    CHECK(mc->context_arg("fake::a", Json(8192)).value() == std::optional<std::int64_t>(8192));
    CHECK(mc->context_arg("fake::a", Json(" 4096 ")).value() == std::optional<std::int64_t>(4096));
    auto bad = mc->context_arg("fake::a", Json("lots"));
    REQUIRE(!bad);
    CHECK_EQ(bad.error().status, 400);
    CHECK(bad.error().detail == Json("context must be a number of tokens"));
    bad = mc->context_arg("fake::a", Json(10));
    REQUIRE(!bad);
    CHECK(bad.error().detail == Json("context must be at least 512 tokens. Nothing was changed."));
}

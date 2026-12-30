// The package's routes through the real core (TestApp, local mode). The Hub is not reached: only routes that fail
// before any network call, the presets routes and the download list are exercised here (hub_test.cpp covers the
// Hub). Routes that would run the repository's bin/llama (--help for the option table) are not called.
#include "http/testenv.hpp"
#include "astrala/app/feature.hpp"
#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include <typeinfo>

#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/rerank.hpp"
#include "astrala/feat_providers/manager.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "astrala/proc/process.hpp"
#include "../feat_localmodels/fakes.hpp"

#include <chrono>
#include <format>
#include <thread>
#include "app/support.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_localmodels();
const astrala::app::Feature& astrala_feature_providers();

using namespace astrala;

namespace {
void wp05_write(const std::string& path, const std::string& data) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return;
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
}
std::string wp05_read(const std::string& path) {
    std::string out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) return out;
    char buf[4096];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}
}   // namespace

TEST(routes_presets_and_hub_errors) {
    testing::TestAppOptions o;
    for (const auto* f : astrala_features_localmodels()) o.features.push_back(f);
    o.features.push_back(&astrala_feature_providers());
    o.name = "routes";
    testing::TestApp ta(o);
    REQUIRE(ta.ok());
    // The Hugging Face cache is the scratch one main() set, never ~/.cache/huggingface.
    CHECK(ta.services().paths().hf_hub.starts_with(WP05_SCRATCH));
    auto lm = ta.services().find<feat_localmodels::LocalModels>();
    REQUIRE(lm != nullptr);
    CHECK(lm->llamacpp != nullptr);

    auto r = ta.get("/api/preset");
    CHECK_EQ(r.status, 422);
    CHECK(r.body.find("\"missing\"") != std::string::npos);
    r = ta.put("/api/preset", R"({"values": {"a": 1}})");
    CHECK_EQ(r.status, 400);
    CHECK_EQ(r.body, std::string(R"({"detail":"model is required"})"));

    r = ta.put("/api/preset", R"({"model": "*", "values": {"ctx-size": 8192, "bad key": 1, "mlock": true}})");
    CHECK_EQ(r.status, 200);
    const Json j = r.json();
    CHECK_EQ(std::string(j["section"].str()), std::string("*"));
    CHECK(j["exists"].truthy());
    CHECK_EQ(std::string(j["values"]["ctx-size"].str()), std::string("8192"));
    CHECK(!j["values"].contains("bad key"));
    CHECK(!j["reloaded"].truthy());
    CHECK(j["form"].is_object() || j["form"].is_array());

    r = ta.put("/api/preset", R"({"model": "mlx::org/m", "raw": "temp = 0.5\n"})");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(std::string(r.json()["section"].str()), std::string("mlx:org/m"));
    r = ta.get("/api/preset?model=mlx::org/m");
    CHECK_EQ(std::string(r.json()["raw"].str()), std::string("temp = 0.5"));

    r = ta.get("/api/presets");
    CHECK_EQ(r.status, 200);
    const Json all = r.json();
    CHECK(std::string(all["path"].str()).ends_with("/data/models.ini"));
    REQUIRE(all["sections"].size() == 2u);
    CHECK_EQ(std::string(all["sections"][1]["model"].str()), std::string("mlx::org/m"));
    CHECK(all["sections"][0]["model"].is_null());

    r = ta.put("/api/presets", R"({"text": "[*]\nmlock = 1\n"})");
    CHECK_EQ(r.status, 200);
    CHECK(r.json()["ok"].truthy());
    CHECK(std::string(r.json()["text"].str()).find("mlock = 1") != std::string::npos);

    r = ta.get("/api/hub/repo?id=nope");
    CHECK_EQ(r.status, 400);
    CHECK_EQ(r.body, std::string(R"({"detail":"Expected a repo id like org/name"})"));
    r = ta.get("/api/hub/repo");
    CHECK_EQ(r.status, 422);
    r = ta.post("/api/hub/download", R"({"repo": "no pe"})");
    CHECK_EQ(r.status, 400);
    r = ta.get("/api/hub/downloads");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.json()["downloads"].size(), 0u);
    CHECK(r.json().contains("dir"));
    r = ta.post("/api/hub/downloads/none/resume", "{}");
    CHECK_EQ(r.status, 404);
    CHECK_EQ(r.body, std::string(R"({"detail":"No such download"})"));
    r = ta.post("/api/hub/downloads/none/cancel", "{}");
    CHECK_EQ(r.body, std::string(R"({"ok":false})"));
    r = ta.del("/api/hub/downloads/none?discard=1");
    CHECK_EQ(r.body, std::string(R"({"ok":true})"));
    r = ta.del("/api/hub/downloads/none?discard=x");
    CHECK_EQ(r.status, 422);
    r = ta.get("/api/hub/search?limit=abc");
    CHECK_EQ(r.status, 422);

    // Both libraries in the build: the model manager reads this package's store (no second models.ini writer).
    auto store = ta.services().find<feat_providers::PresetStore>();
    REQUIRE(store != nullptr);
    const feat_providers::PresetStore& store_ref = *store;
    CHECK(std::string(typeid(store_ref).name()).find("PresetStoreAdapter") != std::string::npos);
    auto mgr = ta.services().find<feat_providers::ProviderManager>();
    REQUIRE(mgr != nullptr);
    CHECK(mgr->presets() == store.get());
    CHECK(ta.services().find<feat_localmodels::Presets>() == lm->presets);
    REQUIRE(store->update("org/x:Q4", {{"ctx-size", "1234"}}).has_value());
    CHECK(lm->presets->has("org/x:Q4"));   // the same in-memory store, not a re-read of the file
    CHECK(store->effective("llamacpp::org/x:Q4").at("ctx-size") == "1234");
    // The provider is registered with the manager; ModelLibrary, llama_processes are provided.
    CHECK(ta.services().models().provider("llamacpp") != nullptr);
    CHECK(ta.services().find<feat_providers::ModelLibrary>() != nullptr);
    // The rerank launcher is found through the header-only interface (as feat_imagegen will).
    auto rr = ta.services().find<feat_localmodels::Reranker>();
    REQUIRE(rr != nullptr);
    auto refused = rr->scores("https://example.com/r.gguf", "q", {"a"}, {});
    REQUIRE(!refused.has_value());
    CHECK_EQ(refused.error().status, 403);
    r = ta.post("/api/models/delete", R"({"type": "gguf", "name": "a/b:Q4", "confirm": "a/b:Q4"})");
    CHECK_EQ(r.status, 404);
    CHECK_EQ(r.body, std::string(R"({"detail":"No local gguf model named a/b:Q4"})"));
    r = ta.get("/api/models/loaded");
    CHECK_EQ(r.status, 200);
    CHECK(r.json()["llama_processes"].is_array());

    // The library scan is safe now (scratch cache): empty, with the roots.
    r = ta.get("/api/hub/local?refresh=1");
    CHECK_EQ(r.status, 200);
    CHECK(r.json()["models"].is_array());
    CHECK(r.json()["roots"].size() >= 1u);
    CHECK(std::filesystem::path(r.json()["embeddings_dir"].str()).generic_string().ends_with("/models/embeddings"));
}

namespace {
// Runs fn with this process's stderr going to a file; returns what was written.
template <class F>
std::string capture_stderr(const std::string& file, F fn) {
    std::fflush(stderr);
#if ASTRALA_WINDOWS
    const int saved = ::_dup(2);
    const int fd = ::_open(file.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    ::_dup2(fd, 2);
    fn();
    std::fflush(stderr);
    ::_dup2(saved, 2);
    ::_close(saved);
    ::_close(fd);
#else
    const int saved = ::dup(2);
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    ::dup2(fd, 2);
    fn();
    std::fflush(stderr);
    ::dup2(saved, 2);
    ::close(saved);
    ::close(fd);
#endif
    return wp05_read(file);
}
}   // namespace

TEST(routes_after_restore_rereads_presets) {
    testing::TestAppOptions o;
    for (const auto* f : astrala_features_localmodels()) o.features.push_back(f);
    o.features.push_back(&astrala_feature_providers());
    o.name = "restore";
    testing::TestApp ta(o);
    REQUIRE(ta.ok());
    auto lm = ta.services().find<feat_localmodels::LocalModels>();
    REQUIRE(lm != nullptr);
    const std::string ini = lm->presets->path().string();
    REQUIRE(ta.put("/api/presets", R"({"text": "[*]\nmlock = 1\n"})").status == 200);
    // A restore replaced models.ini on disk: after the listeners run, the new file is served.
    wp05_write(ini, "[*]\nctx-size = 4096\n\n[org/restored:Q4]\nmodel = /x.gguf\n");
    CHECK_EQ(ta.services().run_after_restore(), 0u);
    auto r = ta.get("/api/presets");
    CHECK(std::string(r.json()["text"].str()).find("[org/restored:Q4]") != std::string::npos);
    CHECK(std::string(r.json()["text"].str()).find("mlock") == std::string::npos);
    CHECK(lm->presets->has("org/restored:Q4"));
    // A malformed file (invalid UTF-8) leaves the previous presets in place and is logged.
    wp05_write(ini, std::string("[*]\nbroken = \xff\xfe\n"));
    std::size_t failed = 0;
    const auto err = capture_stderr(ini + ".stderr", [&] { failed = ta.services().run_after_restore(); });
    CHECK_EQ(failed, 1u);
    CHECK(err.find("models.ini was not reloaded") != std::string::npos);
    CHECK(lm->presets->has("org/restored:Q4"));
    CHECK(!lm->presets->has("broken"));
    r = ta.get("/api/presets");
    CHECK(std::string(r.json()["text"].str()).find("ctx-size = 4096") != std::string::npos);
}

TEST(routes_stray_sweep_is_in_the_event_log) {
    testing::TestAppOptions o;
    for (const auto* f : astrala_features_localmodels()) o.features.push_back(f);
    o.features.push_back(&astrala_feature_providers());
    o.name = "stray";
    testing::TestApp ta(o);
    REQUIRE(ta.ok());
    const std::filesystem::path runtime = ta.services().paths().runtime;
    std::filesystem::create_directories(runtime);
    wp05_write((runtime / "llama-stray.key").string(), "k\n");
    wp05_write(ta.folder() + "/m.gguf", "GGUF");
    proc::SpawnOptions so;
    so.argv = {wp05::fake_llama(), "--model",
               ta.folder() + "/m.gguf", "--port", "0", "--api-key-file", (runtime / "llama-stray.key").string()};
    so.env = proc::Environment::engine();
    auto p = proc::Process::spawn(so);
    REQUIRE(p.has_value());
    for (int i = 0; i < 40 && feat_localmodels::find_servers(runtime).empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wp05_write((runtime / "llama-servers.json").string(), std::format(R"({{"{}": {{"owner": {}, "model": "s"}}}})", p->pid(), test_pid()));
    // GET /api/models/loaded reports it.
    auto r = ta.get("/api/models/loaded");
    REQUIRE(r.json()["llama_processes"].size() == 1u);
    CHECK_EQ(std::string(r.json()["llama_processes"][0]["model"].str()), std::string("s"));
    std::jthread reaper([&] { (void)p->wait_for(std::chrono::milliseconds(10000)); });
    auto mgr = ta.services().find<feat_providers::ProviderManager>();
    REQUIRE(mgr != nullptr);
    (void)mgr->sweep(true);
    reaper.join();
    bool logged = false;
    for (const auto& e : ta.services().find<feat_providers::SchedulerView>()->events().items())
        if (e["action"].str() == "unload" && e["model"].str() == "llamacpp::s" && e["reason"].str() == "stray" && e["verified"].truthy()) logged = true;
    CHECK(logged);
}

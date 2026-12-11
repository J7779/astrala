// WP-19: the model tools against the real scheduler with FakeProviders (tests/feat_providers/fake.hpp): admission
// (refuse / warn), the estimator hook, pressure unloads of idle models, measurements, the preload schedule (which
// consults check_before_start) and the settings store.
#include <format>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "fake.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_modelsx;

namespace {

#include "../../src/feat_modelsx/schema.sql.inc"

struct Rig {
    std::shared_ptr<fptest::FakeProvider> prov = std::make_shared<fptest::FakeProvider>("fake", true, true, 0.01);
    fptest::Rig mr;
    std::optional<db::Database> db;
    std::shared_ptr<Tools> tools;
    double clock = 1'765'000'000.0;
    std::optional<std::string> refuse;
    std::vector<std::string> asked;
    std::string pressure = "normal";

    explicit Rig(const std::string& name) {
        prov->gen_time = 0.01;
        mr = fptest::make_manager({prov});
        auto d = db::Database::open(wp19::scratch(name) / "astrala.db");
        if (d) db.emplace(std::move(*d));
        if (db) {
            (void)db->script("CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL, updated REAL);");
            (void)db->script(kModelsxSchema);
        }
        ToolsDeps td;
        td.db = db ? &*db : nullptr;
        td.manager = mr.m;
        td.now = [this] { return clock; };
        td.store_settings = [this] { return mr.store->settings; };
        td.preset_values = [](std::string_view) { return std::map<std::string, std::string, std::less<>>{}; };
        td.info = [](std::string_view) { return std::optional<feat_providers::ModelInfo>(feat_providers::ModelInfo{}); };
        td.default_context = [](std::string_view, const feat_providers::ModelInfo&) { return std::optional<std::int64_t>(8192); };
        td.mlx_library_size = [](std::string_view) { return std::optional<std::int64_t>(); };
        td.memory = [] { return std::optional<std::pair<std::int64_t, std::int64_t>>(std::pair<std::int64_t, std::int64_t>{64LL << 30, 8LL << 30}); };
        td.pressure = [this] { return pressure; };
        td.power = [] { return Json::object({{"source", "ac"}, {"on_battery", false}, {"has_battery", false}, {"percent", Json()}}); };
        td.before_start = [this](const Json& info) {
            asked.emplace_back(info["model"].string_or(""));
            return refuse;
        };
        tools = std::make_shared<Tools>(std::move(td));
    }
    Status set(const Json& patch) {
        auto s = clean_settings(patch, tools->settings());
        if (!s) return std::unexpected(s.error());
        return tools->save_settings(*s);
    }
};

}   // namespace

TEST(service_settings_round_trip_in_kv) {
    Rig r("svc-settings");
    REQUIRE(r.db.has_value());
    CHECK_EQ(r.tools->settings()["fit_mode"].str(), "warn");
    REQUIRE(r.set(Json::object({{"fit_mode", "refuse"}, {"ram_fraction", 0.5}})).has_value());
    auto stored = db::kv_get(*r.db, std::string(kSettingsKey));
    REQUIRE(stored.has_value());
    CHECK_EQ((*stored)["fit_mode"].str(), "refuse");
    CHECK_EQ(r.tools->settings()["ram_fraction"].double_or(0), 0.5);
}

TEST(service_admission_refuses_and_warns) {
    Rig r("svc-admit");
    r.mr.store->set("memory_budget_gb", Json(1.0));   // 1 GB: the 4 GB fake models do not fit
    REQUIRE(r.set(Json::object({{"fit_mode", "refuse"}})).has_value());
    (void)r.tools->install_hooks();
    r.tools->refresh_caches();
    const auto no = r.tools->admit("fake::a", std::nullopt);
    REQUIRE(no.has_value());
    CHECK(no->starts_with("This model needs about "));
    CHECK(no->ends_with("or raise the limit in Settings → Memory & performance."));
    // Through the scheduler: the load is refused with the same text.
    auto lease = r.mr.m->acquire("fake::a", app::StreamOptions{}, {});
    CHECK(!lease.has_value());
    if (!lease) CHECK(lease.error().message.find("This model needs about") != std::string::npos);
    auto ev = r.db->query("SELECT kind FROM mx_events WHERE kind = 'fit_refused'");
    CHECK(ev && !ev->empty());
    REQUIRE(r.set(Json::object({{"fit_mode", "warn"}})).has_value());
    CHECK(!r.tools->admit("fake::a", std::nullopt).has_value());
    auto warn = r.db->query("SELECT kind FROM mx_events WHERE kind = 'fit_warning'");
    CHECK(warn && !warn->empty());
    r.mr.store->set("memory_budget_gb", Json(0));
    CHECK(!r.tools->admit("fake::a", std::nullopt).has_value());
}

TEST(service_estimator_hook_and_measurements) {
    Rig r("svc-measure");
    (void)r.tools->install_hooks();
    r.tools->refresh_caches();
    CHECK(r.tools->hook_estimate("fake::a") > 4'000'000'000LL);
    auto lease = r.mr.m->acquire("fake::a", app::StreamOptions{}, {});
    REQUIRE(lease.has_value());
    lease->reset();
    r.tools->refresh_caches();
    (void)r.tools->record_measurements();
    r.clock += 60;
    (void)r.tools->record_measurements();
    auto rows = r.db->query("SELECT model, provider FROM mx_loads");
    CHECK(rows.has_value());
}

TEST(service_pressure_unloads_idle_models_once) {
    Rig r("svc-pressure");
    auto lease = r.mr.m->acquire("fake::a", app::StreamOptions{}, {});
    REQUIRE(lease.has_value());
    lease->reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));   // idle_seconds >= 1
    CHECK(r.tools->pressure_step("normal").empty());
    const auto out = r.tools->pressure_step("critical");
    CHECK_EQ(out.size(), 1U);
    CHECK_EQ(r.tools->pressure_state()["level"].str(), "critical");
    auto ev = r.db->query("SELECT kind FROM mx_events WHERE kind IN ('pressure', 'pressure_unload')");
    CHECK(ev && ev->size() >= 2U);
    CHECK(r.tools->pressure_step("critical").empty());   // within 20 s of the last unload
}

TEST(service_preload_consults_check_before_start) {
    Rig r("svc-preload");
    REQUIRE(r.set(Json::object({{"preload_enabled", true},
                                {"preload", [] {
                                     Json a = Json::array();
                                     a.push_back(Json::object({{"model", "fake::b"}, {"time", "07:30"}, {"days", Json::array()}}));
                                     return a;
                                 }()}}))
                .has_value());
    const LocalTime at{2026, 12, 9, 7, 30, 2};
    r.refuse = "The licence does not allow this now.";
    auto out = r.tools->preload_step(at);
    CHECK(out.empty());
    CHECK_EQ(r.asked.size(), 1U);
    auto failed = r.db->query("SELECT detail FROM mx_events WHERE kind = 'preload_failed'");
    CHECK(failed && failed->size() == 1U);
    CHECK(r.tools->preload_step(at).empty());   // fired today already
    CHECK_EQ(r.asked.size(), 1U);
    r.refuse.reset();
    r.tools->reset_fired();
    out = r.tools->preload_step(at);
    CHECK_EQ(out.size(), 1U);
    CHECK_EQ(r.asked.size(), 2U);
    bool loaded = false;
    for (const auto& s : r.mr.m->loaded_public().items()) loaded = loaded || s["model"].str() == "fake::b";
    CHECK(loaded);
    CHECK(r.tools->preload_step(LocalTime{2026, 12, 9, 7, 31, 2}).empty());
}

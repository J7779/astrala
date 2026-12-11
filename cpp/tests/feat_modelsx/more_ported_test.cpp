// Port of the remaining tests of tests/unit/test_modelsx.py with the Python test's own inputs (builder port-u1b,
// 2026-12-10): machine readers, the preload schedule, settings validation, Elo, pick_pair, routing / fallback, the
// disk report, the Ollama / LM Studio scans, the template preview, the benchmark prompt, and the scheduler hooks
// (two models fit the estimator's budget, measurements calibrate, pressure unloads only idle models, preload loads).
// (Registered by the glob in src/feat_modelsx/CMakeLists.txt.)
#include <chrono>
#include <cmath>
#include <map>
#include <random>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_helpers/host.hpp"
#include "astrala/feat_modelsx/logic.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "fake.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
namespace mx = astrala::feat_modelsx;
namespace stdfs = std::filesystem;

namespace {

#include "../../src/feat_modelsx/schema.sql.inc"

Json arr(std::initializer_list<Json> xs) {
    Json a = Json::array();
    for (const auto& x : xs) a.push_back(x);
    return a;
}

std::vector<std::string> models_of(const Json& list) {
    std::vector<std::string> out;
    for (const auto& e : list.items()) out.push_back(e["model"].str());
    return out;
}

void write_gguf(const stdfs::path& p, std::size_t n = 64) {
    (void)fs::create_directories(p.parent_path(), 0755);
    (void)fs::write_file_atomic(p, std::string("GGUF") + std::string(n, '\0'), 0644);
}

std::map<std::string, stdfs::file_time_type> mtimes(const stdfs::path& root) {
    std::map<std::string, stdfs::file_time_type> out;
    for (const auto& e : stdfs::recursive_directory_iterator(root))
        if (e.is_regular_file()) out[e.path().string()] = e.last_write_time();
    return out;
}

// The scheduler with FakeProviders and the model tools on top (tests/unit/test_modelsx.py make_svc, _Meta).
struct Svc {
    std::shared_ptr<fptest::FakeProvider> prov = std::make_shared<fptest::FakeProvider>("fake", true, true, 0.01);
    fptest::Rig mr;
    std::optional<db::Database> db;
    std::shared_ptr<mx::Tools> tools;

    Svc(const std::string& name, std::map<std::string, std::int64_t> models, std::optional<double> budget_gb = std::nullopt) {
        prov->models = std::move(models);
        prov->gen_time = 0.01;
        mr = fptest::make_manager({prov});
        if (budget_gb) mr.store->set("memory_budget_gb", Json(*budget_gb));
        auto d = db::Database::open(wp19::scratch(name) / "astrala.db");
        if (d) db.emplace(std::move(*d));
        if (db) {
            (void)db->script("CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL, updated REAL);");
            (void)db->script(kModelsxSchema);
        }
        mx::ToolsDeps td;
        td.db = db ? &*db : nullptr;
        td.manager = mr.m;
        td.now = [] { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); };
        td.store_settings = [this] { return mr.store->settings; };
        td.preset_values = [](std::string_view) { return std::map<std::string, std::string, std::less<>>{}; };
        td.info = [](std::string_view) {
            feat_providers::ModelInfo i;
            i.context_max = 32768;
            i.context_default = 8192;
            i.arch = Json::object({{"n_layer", 32}, {"n_head_kv", 8}, {"head_dim", 128}});
            return std::optional<feat_providers::ModelInfo>(i);
        };
        td.default_context = [](std::string_view, const feat_providers::ModelInfo&) { return std::optional<std::int64_t>(8192); };
        td.mlx_library_size = [](std::string_view) { return std::optional<std::int64_t>(); };
        td.memory = [] { return std::optional<std::pair<std::int64_t, std::int64_t>>(std::pair<std::int64_t, std::int64_t>{64LL << 30, 8LL << 30}); };
        td.pressure = [] { return std::string("normal"); };
        td.power = [] { return Json::object({{"source", "ac"}, {"on_battery", false}, {"has_battery", false}, {"percent", Json()}}); };
        tools = std::make_shared<mx::Tools>(std::move(td));
    }
    std::vector<std::string> loaded() const {
        auto l = prov->loaded();
        std::ranges::sort(l);
        return l;
    }
    Status set(const Json& patch) {
        auto s = mx::clean_settings(patch, tools->settings());
        if (!s) return std::unexpected(s.error());
        return tools->save_settings(*s);
    }
};

}   // namespace

// test_readers_return_a_shape_on_this_machine (read_pressure / read_power are register.cpp's: proc::memory_pressure
// and parse_pmset over `pmset -g batt`, repeated here)
TEST(modelsx_ported_readers_return_a_shape) {
    const auto p = std::string(proc::to_string(proc::memory_pressure()));
    CHECK(!p.empty());
    proc::SpawnOptions so;
    so.argv = {"/usr/bin/pmset", "-g", "batt"};
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::seconds(3);
    auto r = proc::run_capture(std::move(so), lim);
    const Json power = mx::parse_pmset(r ? r->head + r->tail : std::string());
    CHECK(power.contains("on_battery"));
}

// test_due_preloads_once_per_day_and_weekday
TEST(modelsx_ported_due_preloads) {
    auto entries = mx::clean_preload(arr({Json::object({{"model", "fake::a"}, {"time", "08:30"}, {"days", Json::array()}}),
                                          Json::object({{"model", "fake::b"}, {"time", "08:30"}, {"days", arr({Json(6)})}})}));
    REQUIRE(entries.has_value());
    const mx::LocalTime mon{2026, 12, 7, 8, 30, 0};   // a Monday
    std::map<std::string, std::string> fired;
    CHECK(models_of(mx::due_preloads(*entries, mon, fired)) == std::vector<std::string>{"fake::a"});
    CHECK_EQ(mx::due_preloads(*entries, mon, fired).size(), 0U);   // already fired today
    std::map<std::string, std::string> none;
    CHECK_EQ(mx::due_preloads(*entries, mx::LocalTime{2026, 12, 7, 8, 31, 0}, none).size(), 0U);
    const mx::LocalTime sun{2026, 12, 13, 8, 30, 6};
    auto got = models_of(mx::due_preloads(*entries, sun, fired));
    std::ranges::sort(got);
    CHECK(got == (std::vector<std::string>{"fake::a", "fake::b"}));
}

// test_settings_validation
TEST(modelsx_ported_settings_validation) {
    auto s = mx::clean_settings(Json::object({{"fit_mode", "refuse"}, {"battery_max_gb", "6"},
                                              {"routing", Json::object({{"small", "fake::a"}, {"small_max_tokens", "50"}})}}),
                                Json::object());
    REQUIRE(s.has_value());
    CHECK_EQ((*s)["fit_mode"].str(), "refuse");
    CHECK_EQ((*s)["battery_max_gb"].double_or(0), 6.0);
    CHECK_EQ((*s)["routing"]["small_max_tokens"].int_or(0), 50);
    const Json bad[] = {
        Json::object({{"fit_mode", "maybe"}}),
        Json::object({{"nope", 1}}),
        Json::object({{"ram_fraction", 2}}),
        Json::object({{"helper_model", "not an id"}}),
        Json::object({{"preload", arr({Json::object({{"model", "fake::a"}, {"time", "25:00"}})})}}),
        Json::object({{"routing", Json::object({{"evil", 1}})}}),
        Json::object({{"fallback", "x"}}),
    };
    for (const auto& b : bad) {
        auto r = mx::clean_settings(b, Json::object());
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().code, std::string("invalid"));
    }
}

// test_elo_replay
TEST(modelsx_ported_elo_replay) {
    std::vector<mx::Battle> battles(3, mx::Battle{"a", "b", "left"});
    battles.push_back({"b", "c", "tie"});
    battles.push_back({"c", "a", "bad"});
    battles.push_back({"a", "a", "left"});
    battles.push_back({"a", "b", "nonsense"});
    const Json t = mx::elo_table(battles);
    REQUIRE(t.size() >= 3U);
    CHECK_EQ(t[0]["model"].str(), "a");
    Json a;
    double sum = 0;
    for (const auto& r : t.items()) {
        if (r["model"].str() == "a") a = r;
        sum += r["rating"].double_or(0);
    }
    CHECK_EQ(a["win"].int_or(-1), 3);
    CHECK_EQ(a["bad"].int_or(-1), 1);
    CHECK_EQ(a["battles"].int_or(-1), 4);
    const Json first = mx::elo_table({mx::Battle{"x", "y", "left"}});
    CHECK_EQ(first[0]["rating"].double_or(0), 1016.0);
    CHECK_EQ(first[1]["rating"].double_or(0), 984.0);
    CHECK(std::abs(sum - 3000.0) <= 0.2);   // zero-sum (ratings are rounded)
}

// test_pick_pair
TEST(modelsx_ported_pick_pair) {
    std::mt19937_64 rng(1);
    auto below = [&](std::uint64_t n) { return rng() % n; };
    auto p = mx::pick_pair({"m1", "m2", "m3"}, below);
    REQUIRE(p.has_value());
    CHECK(p->first != p->second);
    const std::set<std::string> pool{"m1", "m2", "m3"};
    CHECK(pool.contains(p->first) && pool.contains(p->second));
    auto dup = mx::pick_pair({"m1", "m1"});
    CHECK(!dup.has_value());
    if (!dup) CHECK_EQ(dup.error().code, std::string("invalid"));
}

// test_routing_rules
TEST(modelsx_ported_routing_rules) {
    auto rules = mx::clean_routing(Json::object({{"enabled", true}, {"vision", "p::vl"}, {"small", "p::tiny"}, {"small_max_tokens", 50},
                                                 {"long", "p::long"}, {"long_min_tokens", 10000}, {"default", "p::main"}}));
    REQUIRE(rules.has_value());
    auto in = [&](bool image, std::int64_t tokens) {
        mx::RouteInput r;
        r.rules = *rules;
        r.has_image = image;
        r.tokens = tokens;
        r.available = {"p::vl", "p::tiny", "p::long", "p::main"};
        r.vision_ok = [](std::string_view m) { return m == "p::vl"; };
        r.default_model = "p::main";
        return r;
    };
    CHECK_EQ(std::string(mx::route(in(true, 5))["model"].string_or("")), "p::vl");
    CHECK_EQ(std::string(mx::route(in(false, 20))["model"].string_or("")), "p::tiny");
    CHECK_EQ(std::string(mx::route(in(false, 20000))["model"].string_or("")), "p::long");
    CHECK_EQ(std::string(mx::route(in(false, 500))["model"].string_or("")), "p::main");
    auto bat = in(false, 500);
    bat.on_battery = true;
    bat.battery_model = "p::tiny";
    CHECK_EQ(std::string(mx::route(bat)["reason"].string_or("")), "battery");
    auto only_main = in(true, 5);
    only_main.available = {"p::main"};
    CHECK(mx::route(only_main)["model"].is_null());
    CHECK_EQ(mx::rough_tokens(std::string(360, 'x')), 100);
}

// test_fallback_order
TEST(modelsx_ported_fallback_order) {
    CHECK(mx::fallback_order("a", arr({Json("b"), Json("a"), Json("zz"), Json("c")}), {"a", "b", "c"}) ==
          (std::vector<std::string>{"a", "b", "c"}));
}

// test_disk_report_duplicates_and_unused
TEST(modelsx_ported_disk_report) {
    const double now = 1'765'000'000.0;
    const Json entries = arr({
        Json::object({{"name", "org/m:Q4_K_M"}, {"repo", "org/m"}, {"type", "gguf"}, {"size", 4000}, {"root", "/hf"}, {"path", "/hf/x/m-Q4_K_M.gguf"}}),
        Json::object({{"name", "lmstudio/org/m"}, {"repo", "lmstudio/org/m"}, {"type", "gguf"}, {"size", 4000}, {"root", "/lms"},
                      {"path", "/lms/org/m/m-Q4_K_M.gguf"}, {"external", true}}),
        Json::object({{"name", "org/mlx"}, {"repo", "org/mlx"}, {"type", "mlx"}, {"size", 9000}, {"root", "/hf"}, {"path", "/hf/y"}}),
        Json::object({{"name", "org/mlx"}, {"repo", "org/mlx"}, {"type", "mlx"}, {"size", 9000}, {"root", "/dl"}, {"path", "/dl/y"}}),
    });
    const std::map<std::string, double, std::less<>> used{{"org/m:Q4_K_M", now - 3600}, {"org/mlx", now - 90 * 86400}};
    const Json rep = mx::disk_report(entries, used, now, 30);
    CHECK_EQ(rep["total"].int_or(0), 22000);
    CHECK_EQ(rep["models"][0]["size"].int_or(0), 9000);
    bool file = false, two_roots = false;
    for (const auto& d : rep["duplicates"].items()) {
        if (d["file"].string_or("") == "m-q4_k_m.gguf") file = true;   // the same GGUF in the HF cache and LM Studio
        if (d["roots"].int_or(0) == 2) two_roots = true;                // one repo in two download roots
    }
    CHECK(file);
    CHECK(two_roots);
    std::set<std::string> unused;
    for (const auto& m : rep["unused"].items()) unused.insert(m["name"].str());
    CHECK(unused == std::set<std::string>{"org/mlx"});
    std::int64_t mlx_roots = 0;
    for (const auto& r : rep["repos"].items())
        if (r["repo"].str() == "org/mlx") mlx_roots = r["roots"].int_or(0);
    CHECK_EQ(mlx_roots, 2);
}

// test_scan_ollama_and_lmstudio_fake_tree
TEST(modelsx_ported_scan_ollama_and_lmstudio) {
    const auto tmp = wp19::scratch("port-scan");
    const auto root = tmp / "ollama";
    const std::string digest(64, 'a');
    write_gguf(root / "blobs" / ("sha256-" + digest));
    (void)fs::write_file_atomic(root / "blobs" / ("sha256-" + std::string(64, 'b')), "not a gguf", 0644);
    const auto man = root / "manifests" / "registry.ollama.ai" / "library" / "qwen3" / "4b";
    (void)fs::create_directories(man.parent_path(), 0755);
    (void)fs::write_file_atomic(
        man, R"({"layers": [{"mediaType": "application/vnd.ollama.image.model", "digest": "sha256:)" + digest + R"("}]})", 0644);
    const auto bad = root / "manifests" / "registry.ollama.ai" / "library" / "junk" / "latest";
    (void)fs::create_directories(bad.parent_path(), 0755);
    (void)fs::write_file_atomic(
        bad, R"({"layers": [{"mediaType": "application/vnd.ollama.image.model", "digest": "sha256:)" + std::string(64, 'b') + R"("}]})",
        0644);
    const auto before = mtimes(root);
    const Json items = mx::scan_ollama(root);
    // FAILING (C++ bug, reported): is_gguf() reads the file with fs::read_file(path, 4), which refuses any file larger
    // than 4 bytes, so no real GGUF blob or LM Studio file is ever found.
    CHECK_EQ(items.size(), 1U);
    if (items.size() == 1U) {
        CHECK_EQ(items[0]["name"].str(), "qwen3:4b");
        CHECK_EQ(items[0]["source"].str(), "ollama");
    }
    CHECK(mtimes(root) == before);   // read-only
    const auto lms = tmp / "lms";
    write_gguf(lms / "pub" / "repo" / "model-Q4_K_M.gguf");
    write_gguf(lms / "pub" / "repo" / "mmproj-F16.gguf");
    write_gguf(lms / "pub" / "big" / "big-00001-of-00002.gguf");
    write_gguf(lms / "pub" / "big" / "big-00002-of-00002.gguf");
    std::map<std::string, Json> found;
    for (const auto& i : mx::scan_lmstudio({lms, tmp / "missing"}).items()) found[i["name"].str()] = i;
    CHECK_EQ(found.size(), 2U);
    CHECK(found.contains("pub/repo/model-Q4_K_M"));
    CHECK(found.contains("pub/big/big-00001-of-00002"));
    CHECK(found["pub/repo/model-Q4_K_M"]["mmproj"].string_or("").ends_with("mmproj-F16.gguf"));
    CHECK_EQ(found["pub/big/big-00001-of-00002"]["size"].int_or(0), 2 * 68);
    CHECK_EQ(mx::import_section_name(Json::object({{"source", "ollama"}, {"name", "qwen3:4b"}})), "ollama/qwen3-4b");
}

// test_render_template_and_sandbox (through the sandboxed C++ `template` helper of this build)
TEST(modelsx_ported_render_template_and_sandbox) {
    const auto base = wp19::scratch("port-tpl");
    feat_helpers::HostOptions o;
    o.root = wp19::repo();
    o.logs = base / "logs";
    (void)fs::create_directories(o.logs, 0700);
    o.work = base / "work";
    o.helpers_dir = WP19_HELPERS_DIR;
    o.read_environment = false;
    o.sandbox = true;
    feat_helpers::ProcessHelperHost host(std::move(o));
    mx::RenderRequest rq;
    rq.template_text =
        "{% for m in messages %}<|im_start|>{{ m.role }}\n{{ m.content }}<|im_end|>\n{% endfor %}"
        "{% if add_generation_prompt %}<|im_start|>assistant\n{% endif %}";
    auto out = mx::render_template(host, rq);
    REQUIRE(out.has_value());
    CHECK(out->starts_with("<|im_start|>system\nYou are a helpful assistant.<|im_end|>"));
    CHECK(out->ends_with("<|im_start|>assistant\n"));
    for (const char* t : {"{{ raise_exception('no system role') }}", "{{ ''.__class__.__mro__[1].__subclasses__() }}", "   "}) {
        mx::RenderRequest bad;
        bad.template_text = t;
        auto r = mx::render_template(host, bad);
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().status, 400);
    }
}

// test_bench_prompt_sizes
TEST(modelsx_ported_bench_prompt_sizes) {
    const std::string s = mx::bench_prompt(128), l = mx::bench_prompt(1536);
    CHECK(l.size() > 8 * s.size());
    CHECK_EQ(mx::bench_prompt(128), s);
}

// test_estimator_drives_the_budget_two_models_fit
TEST(modelsx_ported_estimator_two_models_fit) {
    Svc s("port-two", {{"main", 6'000'000'000}, {"helper", 1'000'000'000}, {"other", 6'000'000'000}}, 11.0);
    (void)s.mr.m->list_models(false, {});
    CHECK_EQ(s.tools->install_hooks(), std::string("hooks"));
    s.tools->refresh_caches();
    const std::int64_t e_main = s.tools->hook_estimate("fake::main");
    CHECK_EQ(e_main, s.tools->estimate_model("fake::main", std::nullopt)["total"].int_or(0));
    CHECK(e_main > 6'000'000'000LL);
    for (const char* mid : {"fake::main", "fake::helper"}) (void)fptest::gen(*s.mr.m, mid);
    CHECK(s.loaded() == (std::vector<std::string>{"helper", "main"}));   // main + helper fit in the budget together
    (void)fptest::gen(*s.mr.m, "fake::other");
    const auto l = s.loaded();
    CHECK(std::ranges::find(l, "other") != l.end());
    CHECK_EQ(l.size(), 2U);
}

// test_measurements_calibrate
TEST(modelsx_ported_measurements_calibrate) {
    Svc s("port-measure", {{"a", 4'000'000'000}});
    (void)s.mr.m->list_models(false, {});
    (void)fptest::gen(*s.mr.m, "fake::a");
    CHECK_EQ(s.tools->record_measurements(), 1);
    CHECK_EQ(s.tools->record_measurements(), 0);   // one row per load
    auto row = s.db->one("SELECT * FROM mx_loads");
    REQUIRE(row && *row);
    const std::int64_t measured = (*row)->int_or("measured", 0), est_raw = (*row)->int_or("est_raw", 0);
    CHECK_EQ(measured, 4'000'000'000LL);
    CHECK(est_raw > measured);
    s.tools->clear_estimates();
    const Json est = s.tools->estimate_model("fake::a", std::nullopt);
    CHECK(std::abs(est["factor"].double_or(0) - std::max(0.7, static_cast<double>(measured) / static_cast<double>(est_raw))) <= 1e-3);
}

// test_pressure_unloads_only_idle_models
TEST(modelsx_ported_pressure_unloads_only_idle_models) {
    Svc s("port-pressure", {{"a", 1'000'000'000}, {"b", 1'000'000'000}}, 20.0);
    (void)s.mr.m->list_models(false, {});
    for (const char* mid : {"fake::a", "fake::b"}) (void)fptest::gen(*s.mr.m, mid);
    auto lease = s.mr.m->acquire("fake::b", app::StreamOptions{}, {});   // b is generating
    REQUIRE(lease.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));       // a idle_seconds >= 1
    s.tools->set_pressure_state(Json::object({{"level", "normal"}}), 0);
    CHECK(s.tools->pressure_step("normal").empty());
    const auto gone = s.tools->pressure_step("warn");
    CHECK(gone == std::vector<std::string>{"fake::a"});
    CHECK(s.loaded() == std::vector<std::string>{"b"});
    bool logged = false;
    for (const auto& e : s.mr.m->events().items())
        if (e["action"].string_or("") == "unload" && e["reason"].string_or("") == "memory_pressure") logged = true;
    CHECK(logged);
    auto kinds = s.db->query("SELECT kind FROM mx_events ORDER BY id");
    REQUIRE(kinds.has_value());
    std::vector<std::string> k;
    for (const auto& r : *kinds) k.emplace_back(r.text_or("kind", ""));
    CHECK(k == (std::vector<std::string>{"pressure", "pressure_unload"}));
    lease->reset();
    REQUIRE(s.set(Json::object({{"pressure_unload", false}})).has_value());
    CHECK(s.tools->pressure_step("critical").empty());
}

// test_preload_step_loads_politely
TEST(modelsx_ported_preload_step_loads) {
    Svc s("port-preload", {{"a", 1'000'000'000}});
    (void)s.mr.m->list_models(false, {});
    REQUIRE(s.set(Json::object({{"preload_enabled", true},
                                {"preload", arr({Json::object({{"model", "fake::a"}, {"time", "07:00"}, {"days", Json::array()}})})}}))
                .has_value());
    s.tools->reset_fired();
    CHECK(s.tools->preload_step(mx::LocalTime{2026, 12, 7, 7, 0, 0}) == std::vector<std::string>{"fake::a"});
    for (int i = 0; i < 50 && s.loaded().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(s.loaded() == std::vector<std::string>{"a"});
}

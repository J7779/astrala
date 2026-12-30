// WP-19: differential tests against Python. fixtures/golden.json (checked in, frozen) was written once by a generator
// run with the Python reference astrala/modelsx.py (600 estimate cases, 120 Elo vote sequences,
// 60 preload schedules x 200 steps, settings, 300 routing cases, disk reports, parsers).
#include <format>
#include <map>

#include "astrala/base/text.hpp"
#include "astrala/feat_modelsx/logic.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_modelsx;

namespace {

std::optional<std::int64_t> opt_int(const Json& j) {
    if (j.is_null()) return std::nullopt;
    return j.int_or(0);
}
std::string d(const Json& j) { return wp19::dumps(j); }
std::string diff_at(const std::string& a, const std::string& b) {
    std::size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) ++i;
    const std::size_t from = i > 120 ? i - 120 : 0;
    return std::format("at {}: C++ ...{} vs Python ...{}", i, a.substr(from, 240), b.substr(from, 240));
}
#define CHECK_SAME(cpp, py, what)                                                                         \
    do {                                                                                                  \
        const std::string astrala_c = d(cpp), astrala_p = d(py);                                          \
        if (astrala_c != astrala_p) ::astrala::test::report("golden " what, diff_at(astrala_c, astrala_p), std::source_location::current()); \
    } while (false)

}   // namespace

TEST(golden_fixture_present) {
    const Json g = wp19::golden();
    CHECK_EQ(g["estimates"].size(), 600U);
    CHECK_EQ(g["elo"].size(), 120U);
    CHECK_EQ(g["preload"].size(), 60U);
}

TEST(golden_estimates_limits_verdicts) {
    int n = 0;
    for (const auto& c : wp19::golden()["estimates"].items()) {
        const Json& in = c["estimate_in"];
        EstimateInput e;
        e.weights = in["weights"].int_or(0);
        e.provider = in["provider"].str();
        e.kv_bytes = opt_int(in["kv_bytes"]);
        e.context = opt_int(in["context"]);
        e.projector = in["projector"].int_or(0);
        e.draft = in["draft"].int_or(0);
        e.lora = in["lora"].int_or(0);
        e.factor = in["factor"].double_or(1.0);
        const Json est = estimate(e);
        CHECK_SAME(est, c["estimate"], "estimate");
        const Json& li = c["limit_in"];
        const auto [lim, why] = limit_bytes(opt_int(li["total_ram"]), li["budget_gb"].double_or(0), li["ram_fraction"].double_or(0),
                                            li["on_battery"].bool_or(false), li["battery_mode"].bool_or(false),
                                            li["battery_max_gb"].double_or(0));
        CHECK_EQ(lim, c["limit"][0].int_or(-1));
        CHECK_EQ(why, c["limit"][1].str());
        CHECK_EQ(verdict(est["total"].int_or(0), lim), c["verdict"].str());
        const Json& ai = c["auto_in"];
        const auto ac = auto_context(opt_int(ai["kv_per_1k"]), ai["fixed"].int_or(0), ai["free"].int_or(0), opt_int(ai["ctx_max"]));
        CHECK_SAME(ac ? Json(static_cast<long long>(*ac)) : Json(), c["auto"], "auto_context");
        const Json& fi = c["fit_in"];
        CHECK_SAME(fit_for_size(fi["size"].int_or(0), opt_int(fi["params"]), opt_int(fi["context"]), fi["limit"].int_or(0)), c["fit"], "fit_for_size");
        std::vector<std::pair<std::int64_t, std::int64_t>> samples;
        for (const auto& s : c["samples"].items()) samples.emplace_back(s[0].int_or(0), s[1].int_or(0));
        CHECK_SAME(Json(calibration(samples)), c["calibration"], "calibration");
        ++n;
    }
    CHECK_EQ(n, 600);
}

TEST(golden_elo) {
    for (const auto& c : wp19::golden()["elo"].items()) {
        std::vector<Battle> bs;
        for (const auto& b : c["battles"].items()) {
            auto s = [](const Json& j) { return j.is_null() ? std::optional<std::string>() : std::optional<std::string>(j.str()); };
            bs.push_back(Battle{s(b["left"]), s(b["right"]), s(b["vote"])});
        }
        CHECK_SAME(elo_table(bs), c["table"], "elo_table");
    }
}

TEST(golden_preload_next_runs) {
    int due_total = 0;
    for (const auto& c : wp19::golden()["preload"].items()) {
        std::map<std::string, std::string> fired;
        for (const auto& st : c["steps"].items()) {
            const Json& n = st["now"];
            const LocalTime lt{static_cast<int>(n["year"].int_or(0)), static_cast<int>(n["month"].int_or(0)), static_cast<int>(n["day"].int_or(0)),
                               static_cast<int>(n["hour"].int_or(0)), static_cast<int>(n["minute"].int_or(0)), static_cast<int>(n["wday"].int_or(0))};
            const Json due = due_preloads(c["entries"], lt, fired);
            CHECK_SAME(due, st["due"], "due_preloads");
            due_total += static_cast<int>(st["due"].size());
        }
    }
    CHECK(due_total > 0);
}

TEST(golden_settings) {
    const Json current = Json::object({{"helper_model", "mlx::keep"}, {"extra", 1}});
    for (const auto& c : wp19::golden()["settings"].items()) {
        auto r = clean_settings(c["patch"], current);
        if (c["result"].contains("ok")) {
            CHECK(r.has_value());
            if (r) CHECK_SAME(*r, c["result"]["ok"], "clean_settings");
        } else {
            CHECK(!r.has_value());
            if (!r) CHECK_EQ(r.error().message, c["result"]["error"].str());
        }
    }
}

TEST(golden_routing) {
    const Json g = wp19::golden()["routes"];
    std::set<std::string, std::less<>> avail, vision;
    for (const auto& a : g["available"].items()) avail.insert(a.str());
    for (const auto& a : g["vision"].items()) vision.insert(a.str());
    for (const auto& c : g["cases"].items()) {
        const Json& in = c["in"];
        RouteInput ri;
        ri.rules = in["rules"];
        ri.has_image = in["has_image"].bool_or(false);
        ri.tokens = in["tokens"].int_or(0);
        ri.available = avail;
        ri.vision_ok = [&](std::string_view m) { return vision.contains(m); };
        if (in["default"].is_string()) ri.default_model = in["default"].str();
        ri.on_battery = in["on_battery"].bool_or(false);
        ri.battery_model = in["battery_model"].str();
        CHECK_SAME(route(ri), c["out"], "route");
    }
    for (const auto& c : wp19::golden()["rough_tokens"].items()) CHECK_EQ(rough_tokens(c["text"].str()), c["n"].int_or(-1));
    for (const auto& c : wp19::golden()["fallback"].items()) {
        Json out = Json::array();
        for (const auto& m : fallback_order(c["primary"].str(), c["chain"], avail)) out.push_back(Json(m));
        CHECK_SAME(out, c["out"], "fallback_order");
    }
}

TEST(golden_disk_report) {
    for (const auto& c : wp19::golden()["disk"].items()) {
        std::map<std::string, double, std::less<>> lu;
        for (const auto& [k, v] : c["last_used"].members()) lu[k] = v.double_or(0);
        CHECK_SAME(disk_report(c["entries"], lu, c["now"].double_or(0), c["days"].int_or(30)), c["out"], "disk_report");
    }
}

TEST(golden_parsers_and_helpers) {
    const Json g = wp19::golden();
    for (const auto& c : g["pmset"].items()) CHECK_SAME(parse_pmset(c["text"].str()), c["out"], "parse_pmset");
    for (const auto& c : g["pressure_sysctl"].items()) {
        const auto r = parse_pressure_sysctl(c["text"].str());
        CHECK_SAME(r ? Json(*r) : Json(), c["out"], "parse_pressure_sysctl");
    }
    for (const auto& c : g["memory_pressure"].items()) {
        const auto r = parse_memory_pressure(c["text"].str());
        CHECK_SAME(r ? Json(*r) : Json(), c["out"], "parse_memory_pressure");
    }
    for (const auto& c : g["bench_prompt"].items()) CHECK_EQ(bench_prompt(c["n"].int_or(0)), c["text"].str());
    for (const auto& c : g["import_section"].items()) CHECK_EQ(import_section_name(c["item"]), c["out"].str());
    for (const auto& c : g["gguf_parts"].items()) {
        Json out = Json::array();
        for (const auto& p : gguf_parts(c["path"].str())) out.push_back(Json(p.generic_string()));
        CHECK_SAME(out, c["out"], "gguf_parts");
    }
    for (const auto& c : g["lora_paths"].items()) {
        std::map<std::string, std::string, std::less<>> v;
        for (const auto& [k, x] : c["values"].members()) v[k] = x.str();
        Json out = Json::array();
        for (const auto& p : lora_paths(v)) out.push_back(Json(p));
        CHECK_SAME(out, c["out"], "lora_paths");
    }
}


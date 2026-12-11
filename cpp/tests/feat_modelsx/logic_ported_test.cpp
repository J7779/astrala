// Port of the pure-function tests of tests/unit/test_modelsx.py with the Python test's own inputs (builder port-u1,
// 2026-12-10): estimate, calibration, limit / verdict, auto context, fit for size, GGUF parts and LoRA paths, the
// memory-pressure and pmset parsers. (Registered by the glob in src/feat_modelsx/CMakeLists.txt.)
#include <cmath>

#include "astrala/feat_modelsx/logic.hpp"
#include "test.hpp"

using astrala::Json;
namespace mx = astrala::feat_modelsx;

// test_estimate_adds_parts_and_applies_factor, test_estimate_unknown_arch_is_approximate_and_bounded
TEST(modelsx_ported_estimate) {
    mx::EstimateInput in;
    in.weights = 4'000'000'000;
    in.provider = "llamacpp";
    in.kv_bytes = 1'000'000'000;
    in.context = 8192;
    in.projector = 600'000'000;
    in.draft = 100'000'000;
    in.lora = 50'000'000;
    in.factor = 1.1;
    const Json e = mx::estimate(in);
    const double raw = 4e9 + 1e9 + 6e8 + 1e8 + 5e7 + (4.5e8 + 4e9 * 0.02);
    CHECK_EQ(e["raw"].int_or(0), static_cast<long long>(raw));
    CHECK_EQ(e["total"].int_or(0), static_cast<long long>(static_cast<double>(static_cast<long long>(raw)) * 1.1));
    CHECK(e["approximate"] == Json(false));
    mx::EstimateInput u;
    u.weights = 1'000'000'000;
    u.provider = "mlx";   // the provider name only labels the estimate; the cap is what is tested
    u.context = 100'000;
    const Json a = mx::estimate(u);
    CHECK(a["approximate"] == Json(true));
    CHECK_EQ(a["kv"].int_or(0), 600'000'000);
}

// test_calibration_median_and_clamp
TEST(modelsx_ported_calibration) {
    CHECK_EQ(mx::calibration({}), 1.0);
    CHECK(std::abs(mx::calibration({{100, 110}, {100, 120}, {100, 130}}) - 1.2) < 1e-9);
    CHECK_EQ(mx::calibration({{100, 1000}}), 1.6);
    CHECK_EQ(mx::calibration({{100, 10}}), 0.7);
}

// test_limit_budget_battery_and_verdict
TEST(modelsx_ported_limit_and_verdict) {
    const std::int64_t ram = 64LL * 1'000'000'000;
    CHECK(mx::limit_bytes(ram, 0, 0.75) == (std::pair<std::int64_t, std::string>{48LL * 1'000'000'000, "75% of RAM"}));
    CHECK_EQ(mx::limit_bytes(ram, 20, 0.75).second, std::string("memory budget"));
    CHECK(mx::limit_bytes(ram, 20, 0.75, true, true, 8) == (std::pair<std::int64_t, std::string>{8LL * 1'000'000'000, "battery limit"}));
    CHECK(mx::limit_bytes(ram, 0, 0.75, true, false, 8).second != "battery limit");
    CHECK_EQ(mx::verdict(80, 100), std::string("ok"));
    CHECK_EQ(mx::verdict(95, 100), std::string("tight"));
    CHECK_EQ(mx::verdict(101, 100), std::string("too-large"));
    CHECK_EQ(mx::verdict(1, 0), std::string("unknown"));
}

// test_auto_context, test_fit_for_size_from_search_results
TEST(modelsx_ported_auto_context_and_fit) {
    CHECK(mx::auto_context(100'000'000, 4'000'000'000, 10'000'000'000, 131072) == std::optional<std::int64_t>(60'000 / 1024 * 1024));
    CHECK(mx::auto_context(100'000'000, 4'000'000'000, 10'000'000'000, 32768) == std::optional<std::int64_t>(32768));
    CHECK(!mx::auto_context(100'000'000, 9'900'000'000, 10'000'000'000, std::nullopt).has_value());
    CHECK(!mx::auto_context(std::nullopt, 0, 10'000'000'000, std::nullopt).has_value());
    const Json small = mx::fit_for_size(2'000'000'000, 3'000'000'000, 8192, 48LL * 1'000'000'000);
    const Json big = mx::fit_for_size(70'000'000'000, 120'000'000'000, 8192, 48LL * 1'000'000'000);
    CHECK_EQ(small["verdict"].str(), std::string("ok"));
    CHECK_EQ(big["verdict"].str(), std::string("too-large"));
    CHECK(small["approximate"] == Json(true));
}

// test_gguf_parts_and_lora_paths
TEST(modelsx_ported_gguf_parts_and_lora_paths) {
    const auto parts = mx::gguf_parts("/tmp/x/m-00001-of-00003.gguf");
    REQUIRE(parts.size() == 3);
    CHECK_EQ(parts[0].filename().string(), std::string("m-00001-of-00003.gguf"));
    CHECK_EQ(parts[1].filename().string(), std::string("m-00002-of-00003.gguf"));
    CHECK_EQ(parts[2].filename().string(), std::string("m-00003-of-00003.gguf"));
    const auto one = mx::gguf_parts("/tmp/x/x.gguf");
    REQUIRE(one.size() == 1);
    CHECK_EQ(one[0].string(), std::string("/tmp/x/x.gguf"));
    CHECK_EQ(mx::lora_paths({{"lora", "/a.gguf, /b.gguf"}, {"lora-scaled", "/c.gguf:0.5,/d.gguf"}}),
             (std::vector<std::string>{"/a.gguf", "/b.gguf", "/c.gguf", "/d.gguf"}));
}

// test_pressure_parsers, test_pmset_parser
TEST(modelsx_ported_pressure_and_pmset_parsers) {
    CHECK(mx::parse_pressure_sysctl("1\n") == std::optional<std::string>("normal"));
    CHECK(mx::parse_pressure_sysctl("2") == std::optional<std::string>("warn"));
    CHECK(mx::parse_pressure_sysctl("4") == std::optional<std::string>("critical"));
    CHECK(!mx::parse_pressure_sysctl("").has_value() && !mx::parse_pressure_sysctl("x").has_value());
    const std::string mp = "The system has 68719476736 (4194304 pages with a page size of 16384).\n...\nSystem-wide memory free percentage: 54%\n";
    auto with = [&](std::string_view pct) {
        std::string s = mp;
        s.replace(s.find("54%"), 3, pct);
        return s;
    };
    CHECK(mx::parse_memory_pressure(mp) == std::optional<std::string>("normal"));
    CHECK(mx::parse_memory_pressure(with("15%")) == std::optional<std::string>("warn"));
    CHECK(mx::parse_memory_pressure(with("6%")) == std::optional<std::string>("critical"));
    CHECK(!mx::parse_memory_pressure("nothing").has_value());
    const Json ac = mx::parse_pmset("Now drawing from 'AC Power'\n -InternalBattery-0 (id=123)\t100%; charged; 0:00 remaining present: true\n");
    CHECK_EQ(ac["source"].str(), std::string("AC Power"));
    CHECK(ac["on_battery"] == Json(false) && ac["has_battery"] == Json(true));
    CHECK_EQ(ac["percent"].int_or(0), 100);
    CHECK_EQ(ac.size(), 4u);
    const Json batt = mx::parse_pmset("Now drawing from 'Battery Power'\n -InternalBattery-0 (id=123)\t76%; discharging; 5:12 remaining present: true\n");
    CHECK(batt["on_battery"] == Json(true));
    CHECK_EQ(batt["percent"].int_or(0), 76);
    const Json desk = mx::parse_pmset("Now drawing from 'AC Power'\n");
    CHECK(desk["has_battery"] == Json(false) && desk["percent"].is_null());
}

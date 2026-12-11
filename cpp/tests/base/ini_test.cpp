// Tests of astrala::ini (reference: astrala/presets.py Presets; golden corpus tests/base/corpus/ made once by Presets itself, 2026-12-10).
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "astrala/base/ini.hpp"
#include "astrala/base/json.hpp"
#include "test.hpp"

using namespace astrala;

TEST(ini_presets_shapes) {
    const std::string src =
        "; Astrala model presets.\n; header comment\n\n; Defaults\n[*]\nfit-target = 1024\n\n"
        "; Imported\n[org/model:Q4]\nmodel = /x/y.gguf\n; keep me\nunknown-key = 5\nctx-size = 65536\n";
    auto d = ini::Document::parse(src);
    CHECK(d.has("*"));
    CHECK(d.has("org/model:Q4"));
    CHECK_EQ(d.section_names().size(), 2u);
    const auto kv = d.get("org/model:Q4");
    REQUIRE(kv.size() == 3u);
    CHECK_EQ(kv[0].first, "model");
    CHECK_EQ(kv[2].second, "65536");
    CHECK_EQ(d.text(), src);   // round trip of a well-formed file
    d.update("org/model:Q4", {{"ctx-size", "8192"}, {"unknown-key", std::nullopt}, {"temp", "0.7"}});
    CHECK_EQ(d.raw("org/model:Q4"), "model = /x/y.gguf\n; keep me\nctx-size = 8192\ntemp = 0.7");
    CHECK(d.ensure("mlx:new", {{"a", "1"}, {"b", ""}}, "Created\nby test"));
    CHECK(!d.ensure("mlx:new", {}, std::nullopt));
    CHECK(d.text().ends_with("\n; Created\n; by test\n[mlx:new]\na = 1\n"));
    CHECK(d.remove("*"));
    CHECK(!d.remove("*"));
    CHECK(d.text().find("; Defaults") == std::string::npos);
    CHECK_EQ(ini::encode_value("a\nb\\c"), "a\\nb\\\\c");
    CHECK_EQ(ini::decode_value("a\\nb\\\\c"), "a\nb\\c");
    CHECK_EQ(ini::decode_value("no newline \\t"), "no newline \\t");
}

TEST(ini_python_corpus) {
    const auto p = std::filesystem::path(ASTRALA_BASE_CORPUS) / "ini.json";
    if (!std::filesystem::exists(p)) {
        ::astrala::test::report("golden corpus missing:", "ini corpus", std::source_location::current());
        return;
    }
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    auto j = Json::parse(ss.str());
    REQUIRE(j.has_value());
    int n = 0;
    for (const auto& rec : j->items()) {
        auto d = ini::Document::parse(rec["in"].str());
        Json names = Json::array();
        for (const auto& name : d.section_names()) names.push_back(name);
        CHECK_EQ(names.dump(), rec["names"].dump());
        CHECK_EQ(d.text(), rec["text"].str());
        for (const auto& [sec, pairs] : rec["get"].members()) {
            Json got = Json::array();
            for (const auto& [k, v] : d.get(sec)) got.push_back(Json(Json::Array{Json(k), Json(v)}));
            CHECK_EQ(got.dump(), pairs.dump());
            CHECK_EQ(d.raw(sec), rec["raw"][sec].str());
        }
        for (const auto& op : rec["ops"].items()) {
            const auto& kind = op[0].str();
            const auto& sec = op[1].str();
            const auto& args = op[2];
            if (kind == "update") {
                ini::Patch patch;
                for (const auto& kvp : args.items()) {
                    patch.emplace_back(kvp[0].str(), kvp[1].is_null() ? std::nullopt : std::optional<std::string>(kvp[1].str()));
                }
                d.update(sec, patch);
            } else if (kind == "remove") {
                (void)d.remove(sec);
            } else if (kind == "ensure") {
                ini::Pairs vals;
                for (const auto& kvp : args[0].items()) vals.emplace_back(kvp[0].str(), kvp[1].str());
                (void)d.ensure(sec, vals, args[1].is_null() ? std::nullopt : std::optional<std::string_view>(args[1].str()));
            } else {
                d.set_raw(sec, args[0].str());
            }
            CHECK_EQ(d.text(), op[3].str());
        }
        ++n;
    }
    CHECK_EQ(n, 120);
}

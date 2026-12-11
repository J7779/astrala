// Tests of astrala::Json (reference: Python json module; golden corpus tests/base/corpus/, made once by Python 3.14 on 2026-12-10).
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "astrala/base/json.hpp"
#include "test.hpp"

using astrala::Json;

namespace {

std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

Json P(std::string_view s) {
    auto r = Json::parse(s);
    if (!r) return Json("<<parse error>>");
    return *r;
}

std::string S(std::string_view s) { return P(s).str(); }

bool fails(std::string_view s) {
    auto r = Json::parse(s);
    return !r && r.error().code == "parse";
}

}   // namespace

TEST(json_rfc8259_examples) {
    const std::string image = R"({
      "Image": {
          "Width":  800,
          "Height": 600,
          "Title":  "View from 15th Floor",
          "Thumbnail": {
              "Url":    "http://www.example.com/image/481989943",
              "Height": 125,
              "Width":  100
          },
          "Animated" : false,
          "IDs": [116, 943, 234, 38793]
        }
    })";
    auto j = Json::parse(image);
    REQUIRE(j.has_value());
    CHECK_EQ(j->at_path({"Image", "Width"}).int_or(0), 800);
    CHECK_EQ(j->at_path({"Image", "Thumbnail", "Url"}).str(), "http://www.example.com/image/481989943");
    CHECK_EQ(j->at_path({"Image", "IDs"})[3].int_or(0), 38793);
    CHECK(j->at_path({"Image", "Animated"}).is_bool());
    CHECK_EQ(j->dump(),
             R"({"Image":{"Width":800,"Height":600,"Title":"View from 15th Floor","Thumbnail":{"Url":"http://www.example.com/image/481989943","Height":125,"Width":100},"Animated":false,"IDs":[116,943,234,38793]}})");

    const std::string arr = R"([
        {
           "precision": "zip",
           "Latitude":  37.7668,
           "Longitude": -122.3959,
           "Address":   "",
           "City":      "SAN FRANCISCO",
           "State":     "CA",
           "Zip":       "94107",
           "Country":   "US"
        },
        {
           "precision": "zip",
           "Latitude":  37.371991,
           "Longitude": -122.026020,
           "Address":   "",
           "City":      "SUNNYVALE",
           "State":     "CA",
           "Zip":       "94085",
           "Country":   "US"
        }
    ])";
    auto a = Json::parse(arr);
    REQUIRE(a.has_value());
    CHECK_EQ(a->size(), 2u);
    CHECK_EQ((*a)[1]["Longitude"].double_or(0), -122.02602);
    CHECK_EQ((*a)[1]["Longitude"].dump(), "-122.02602");
    CHECK_EQ(S("\"Hello world!\""), "Hello world!");
    CHECK_EQ(P("42").int_or(0), 42);
    CHECK(P("true").bool_or(false));
    CHECK(P(" null ").is_null());
}

TEST(json_numbers) {
    CHECK_EQ(P("9223372036854775807").int_or(0), std::numeric_limits<std::int64_t>::max());
    CHECK_EQ(P("-9223372036854775808").int_or(0), std::numeric_limits<std::int64_t>::min());
    CHECK(P("-9223372036854775808").is_int());
    CHECK(!P("9223372036854775808").is_int());   // out of range: a double
    CHECK_EQ(P("9223372036854775808").double_or(0), 9223372036854775808.0);
    CHECK_EQ(P("1e308").double_or(0), 1e308);
    CHECK_EQ(P("1e308").dump(), "1e+308");
    CHECK(fails("1e309"));
    CHECK(fails("-1e400"));
    CHECK_EQ(P("1e-400").double_or(1), 0.0);   // underflow to zero, as Python
    CHECK_EQ(P("-0.0").dump(), "-0.0");
    CHECK(std::signbit(P("-0.0").double_or(0)));
    CHECK_EQ(P("-0").dump(), "0");             // integer -0 is 0, as Python
    CHECK_EQ(Json(0.1 + 0.2).dump(), "0.30000000000000004");
    CHECK_EQ(Json(1.0).dump(), "1.0");
    CHECK_EQ(Json(-1.0).dump(), "-1.0");
    CHECK_EQ(Json(1e16).dump(), "1e+16");
    CHECK_EQ(Json(1e15).dump(), "1000000000000000.0");
    CHECK_EQ(Json(1e-4).dump(), "0.0001");
    CHECK_EQ(Json(1e-5).dump(), "1e-05");
    CHECK_EQ(Json(1.5e-7).dump(), "1.5e-07");
    CHECK_EQ(Json(123456789012345678.0).dump(), "1.2345678901234568e+17");
    CHECK_EQ(Json(5e-324).dump(), "5e-324");
    CHECK_EQ(Json(1.7976931348623157e308).dump(), "1.7976931348623157e+308");
    CHECK_EQ(Json(0.5).dump(), "0.5");
    CHECK_EQ(Json(100.25).dump(), "100.25");
    CHECK(Json(std::nan("")).is_null());
    CHECK(Json(std::numeric_limits<double>::infinity()).is_null());
    CHECK(Json(18446744073709551615ULL).kind() == Json::Kind::real);
    CHECK(Json(9223372036854775807ULL).is_int());
    CHECK_EQ(P("1E2").dump(), "100.0");
    CHECK_EQ(P("1.5e+3").double_or(0), 1500.0);
    for (const char* bad : {"01", "-", "1.", ".5", "+1", "1e", "1e+", "0x10", "NaN", "Infinity", "-Infinity", "1.e5",
                            "--1", "- 1", "00", "-01"}) {
        CHECK(fails(bad));
    }
    // Round trip of shortest repr for random bit patterns.
    std::mt19937_64 rng(42);
    for (int i = 0; i < 20000; ++i) {
        const double d = std::bit_cast<double>(rng());
        if (!std::isfinite(d)) continue;
        const auto back = Json::parse(Json(d).dump());
        REQUIRE(back.has_value());
        CHECK_EQ(std::bit_cast<std::uint64_t>(back->double_or(0)), std::bit_cast<std::uint64_t>(d));
    }
}

TEST(json_escapes) {
    CHECK_EQ(S(R"("\"\\\/\b\f\n\r\t")"), "\"\\/\b\f\n\r\t");
    CHECK_EQ(S(R"("Aé€")"), "A\xC3\xA9\xE2\x82\xAC");
    CHECK_EQ(S(R"("😀")"), "\xF0\x9F\x98\x80");
    CHECK_EQ(S(R"("\ud83d")"), "\xEF\xBF\xBD");             // lone high
    CHECK_EQ(S(R"("\ude00x")"), "\xEF\xBF\xBDx");           // lone low
    CHECK_EQ(S(R"("\ud83dA")"), "\xEF\xBF\xBD" "A");    // high then non-low
    CHECK_EQ(S(R"("\ud83d😀")"), "\xEF\xBF\xBD\xF0\x9F\x98\x80");
    CHECK_EQ(S(R"("\u0000")"), std::string("\0", 1));
    CHECK(fails(R"("\x41")"));
    CHECK(fails(R"("\u12")"));
    CHECK(fails(R"("\u12G4")"));
    CHECK(fails(R"("\U0041")"));
    CHECK(fails("\"a\nb\""));      // raw control character
    CHECK(fails("\"a\tb\""));
    CHECK(fails(std::string("\"a\0b\"", 5)));
    // Writer: every escape, as Python json.dumps(ensure_ascii=False).
    std::string all;
    for (int c = 0; c < 0x20; ++c) all.push_back(static_cast<char>(c));
    all += "\"\\/\x7F\xC3\xA9\xE2\x80\xA8\xF0\x9F\x98\x80";
    CHECK_EQ(Json(all).dump(),
             "\"\\u0000\\u0001\\u0002\\u0003\\u0004\\u0005\\u0006\\u0007\\b\\t\\n\\u000b\\f\\r\\u000e\\u000f"
             "\\u0010\\u0011\\u0012\\u0013\\u0014\\u0015\\u0016\\u0017\\u0018\\u0019\\u001a\\u001b\\u001c\\u001d"
             "\\u001e\\u001f\\\"\\\\/\x7F\xC3\xA9\xE2\x80\xA8\xF0\x9F\x98\x80\"");
    CHECK_EQ(Json("\x7F\xC3\xA9\xE2\x80\xA8\xF0\x9F\x98\x80").dump({.indent = 0, .sort_keys = false, .ensure_ascii = true}),
             "\"\\u007f\\u00e9\\u2028\\ud83d\\ude00\"");
    // Invalid UTF-8 in a built value is written as U+FFFD (never passed through).
    CHECK_EQ(Json(std::string_view("a\xFF" "b")).dump(), "\"a\xEF\xBF\xBD" "b\"");
}

TEST(json_invalid_utf8_rejected) {
    for (std::string_view bad : {"\"\xFF\"", "\"\xC0\xAF\"", "\"\xE0\x80\xAF\"", "\"\xED\xA0\x80\"", "\"\xF4\x90\x80\x80\"",
                                 "\"\xC3\"", "\"\xE2\x82\"", "\"\x80\"", "\"\xF8\x88\x80\x80\x80\""}) {
        CHECK(fails(bad));
    }
    CHECK(P("\"\xF4\x8F\xBF\xBF\"").is_string());
    CHECK(fails("\xEF\xBB\xBF{}"));   // BOM
}

TEST(json_structure_errors) {
    for (const char* bad : {"", " ", "[", "]", "{", "}", "[1,]", "{\"a\":1,}", "{\"a\"}", "{\"a\" 1}", "{1:2}", "[1 2]",
                            "{\"a\":1 \"b\":2}", "tru", "nul", "falsey", "[1]]", "{}{}", "[,1]", "'a'", "{\"a\":}",
                            "\"abc", "[\"a\",", "/* c */ 1", "1 // c", "\v1", "\xC2\xA0" "1"}) {
        CHECK(fails(bad));
    }
    auto r = Json::parse("[1, 2,, 3]");
    REQUIRE(!r);
    CHECK(r.error().message.find("byte 6") != std::string::npos);
    CHECK_EQ(r.error().status, 400);
    // allow_trailing_whitespace_only = false reads one value from the front.
    auto front = Json::parse("[1] trailing", {.max_depth = 128, .max_bytes = 1024, .allow_trailing_whitespace_only = false});
    REQUIRE(front.has_value());
    CHECK_EQ(front->dump(), "[1]");
}

TEST(json_limits) {
    std::string deep(200, '[');
    deep += std::string(200, ']');
    CHECK(fails(deep));
    auto ok = Json::parse(deep, {.max_depth = 200, .max_bytes = 1 << 20, .allow_trailing_whitespace_only = true});
    CHECK(ok.has_value());
    std::string very_deep(1'000'000, '[');
    auto r = Json::parse(very_deep, {.max_depth = 10'000'000, .max_bytes = 1 << 22, .allow_trailing_whitespace_only = true});
    CHECK(!r);   // clamped to kMaxDepthCeiling; no stack overflow
    std::string deep_obj;
    for (int i = 0; i < 1000; ++i) deep_obj += "{\"a\":";
    CHECK(fails(deep_obj));
    CHECK(!Json::parse("[1,2,3]", {.max_depth = 128, .max_bytes = 4, .allow_trailing_whitespace_only = true}));
    CHECK(Json::parse("[1,2,3]", {.max_depth = 128, .max_bytes = 7, .allow_trailing_whitespace_only = true}).has_value());
    CHECK(!Json::parse("[[1]]", {.max_depth = 1, .max_bytes = 100, .allow_trailing_whitespace_only = true}));
    CHECK(Json::parse("[1]", {.max_depth = 1, .max_bytes = 100, .allow_trailing_whitespace_only = true}).has_value());
    // Many keys (dedupe path) and large arrays.
    std::string big = "{";
    for (int i = 0; i < 20000; ++i) big += std::format("\"k{}\":{},", i % 5000, i);
    big += "\"end\":true}";
    auto b = Json::parse(big);
    REQUIRE(b.has_value());
    CHECK_EQ(b->size(), 5001u);
    CHECK_EQ((*b)["k0"].int_or(0), 15000);
    CHECK_EQ(b->members()[1].first, "k1");
}

TEST(json_truncated_at_every_offset) {
    const std::string doc =
        R"({"a":[1,-2.5e3,true,false,null,"xé😀\n"],"b":{"c":{}},"d":[],"e":"é",)"
        "\"f\":\"\xE4\xB8\xAD\"}";
    REQUIRE(Json::parse(doc).has_value());
    for (std::size_t n = 0; n < doc.size(); ++n) {
        auto r = Json::parse(std::string_view(doc).substr(0, n));
        // Only a prefix that is itself a complete value may parse; none is here except none.
        CHECK(!r);
    }
}

TEST(json_mutation_loop) {
    const std::vector<std::string> seeds = {
        R"({"a":[1,2,{"b":null}],"c":"dé😀","e":-1.5e-3,"f":true})",
        R"([[[[]]],{},{"":""},0,-0,1e5,"\\\"\/"])",
        "{\"k\":\"\xE4\xB8\xAD\xF0\x9F\x98\x80\",\"n\":9223372036854775807}",
    };
    std::mt19937 rng(12345);
    int parsed = 0;
    constexpr int kIterations = 6000;
    for (int it = 0; it < kIterations; ++it) {
        std::string s = seeds[static_cast<std::size_t>(it) % seeds.size()];
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 4) {
                case 0: s[at] = static_cast<char>(rng() & 0xFF); break;
                case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(at), static_cast<char>(rng() & 0xFF)); break;
                case 2: s.erase(at, 1); break;
                default: s[at] = "[]{}\",:\\0e-."[rng() % 13]; break;
            }
        }
        auto r = Json::parse(s);
        if (r) {
            ++parsed;
            // Anything accepted must re-dump to text that parses back to an equal value.
            auto again = Json::parse(r->dump());
            CHECK(again.has_value() && *again == *r);
            auto ascii = Json::parse(r->dump({.indent = 2, .sort_keys = true, .ensure_ascii = true}));
            CHECK(ascii.has_value() && *ascii == *r);
        }
    }
    CHECK(parsed > 0);
}

TEST(json_accessors_and_mutation) {
    Json j;
    CHECK(j.is_null());
    CHECK(!j.truthy());
    j.set("b", 1);
    j.set("a", "x");
    j.set("b", 2);   // replaced in place
    CHECK_EQ(j.dump(), R"({"b":2,"a":"x"})");
    CHECK_EQ(j.canonical(), R"({"a":"x","b":2})");
    CHECK(j.erase("b"));
    CHECK(!j.erase("b"));
    CHECK_EQ(j["missing"]["deeper"][3].int_or(7), 7);
    CHECK_EQ(j["a"].string_or("no"), "x");
    CHECK_EQ(j["a"].int_or(5), 5);
    Json arr;
    arr.push_back(1);
    arr.push_back(Json::object({{"k", true}}));
    CHECK_EQ(arr.dump(), R"([1,{"k":true}])");
    CHECK_EQ(arr[9].dump(), "null");
    CHECK(arr.mutable_items() != nullptr);
    CHECK(arr.mutable_members() == nullptr);
    CHECK_EQ(Json(2.0).int_or(0), 2);
    CHECK_EQ(Json(2.5).int_or(0), 0);
    CHECK_EQ(Json(1e300).int_or(-1), -1);
    CHECK_EQ(Json(3).double_or(0), 3.0);
    CHECK(Json(1) == Json(1.0));
    CHECK(!(Json(1) == Json(1.5)));
    CHECK(!(Json(1) == Json(true)));
    CHECK(P(R"({"a":1,"b":[1,2]})") == P(R"({"b":[1,2.0],"a":1.0})"));
    CHECK(!(P(R"({"a":1})") == P(R"({"a":1,"b":2})")));
    CHECK(!(P("[1,2]") == P("[2,1]")));
    CHECK(!Json(0.0).truthy());
    CHECK(!Json("").truthy());
    CHECK(!Json::array().truthy());
    CHECK(Json("0").truthy());
    CHECK_EQ(Json("abc").size(), 3u);
    CHECK_EQ(Json(static_cast<const char*>(nullptr)).dump(), "null");
    Json scalar = 5;
    scalar.set("k", 1);   // a non-object becomes an object
    CHECK_EQ(scalar.dump(), R"({"k":1})");
    Json* k = scalar.find_mutable("k");
    REQUIRE(k != nullptr);
    *k = "v";
    CHECK_EQ(scalar.dump(), R"({"k":"v"})");
}

TEST(json_indent_layout) {
    auto j = P(R"({"a":[1,{"b":[]}],"c":{},"d":"e"})");
    CHECK_EQ(j.dump({.indent = 2, .sort_keys = false, .ensure_ascii = false}),
             "{\n  \"a\": [\n    1,\n    {\n      \"b\": []\n    }\n  ],\n  \"c\": {},\n  \"d\": \"e\"\n}");
    CHECK_EQ(P("[]").dump({.indent = 4, .sort_keys = false, .ensure_ascii = false}), "[]");
}

TEST(json_python_corpus) {
    const std::filesystem::path dir = std::filesystem::path(ASTRALA_BASE_CORPUS) / "json";
    if (!std::filesystem::exists(dir)) {
        ::astrala::test::report("golden corpus missing:", "json_python_corpus", std::source_location::current());
        return;
    }
    int compared = 0;
    for (int i = 0; i < 200; ++i) {
        const auto base = dir / std::format("{:03}", i);
        const std::string in = slurp(base.string() + ".in");
        auto j = Json::parse(in);
        REQUIRE(j.has_value());
        const std::string sorted = slurp(base.string() + ".sorted");
        const std::string ascii = slurp(base.string() + ".ascii");
        const std::string indent = slurp(base.string() + ".indent");
        const std::string got_sorted = j->canonical();
        const std::string got_ascii = j->dump({.indent = 0, .sort_keys = false, .ensure_ascii = true});
        const std::string got_indent = j->dump({.indent = 2, .sort_keys = false, .ensure_ascii = false});
        CHECK_EQ(got_sorted, sorted);
        CHECK_EQ(got_ascii, ascii);
        CHECK_EQ(got_indent, indent);
        if (got_sorted != sorted) std::fputs(std::format("  corpus doc {:03} differs\n", i).c_str(), stderr);
        auto back = Json::parse(sorted);
        CHECK(back.has_value() && *back == *j);
        ++compared;
    }
    CHECK_EQ(compared, 200);
}

TEST(json_python_dumps_compat) {
    CHECK_EQ(astrala::python_json_dumps(P(R"({"b":[1,2.0,"é"],"a":null})")),
             "{\"b\": [1, 2.0, \"\\u00e9\"], \"a\": null}");
    CHECK_EQ(astrala::python_json_dumps(P("[1,[]]"), {.ensure_ascii = true, .sort_keys = false, .indent = 0, .separators = {}}),
             "[\n1,\n[]\n]");
    CHECK_EQ(astrala::python_float_repr(std::numeric_limits<double>::infinity()), "Infinity");
    CHECK_EQ(astrala::python_float_repr(-std::numeric_limits<double>::infinity(), false), "-inf");
    CHECK_EQ(astrala::python_float_repr(std::nan("")), "NaN");
    CHECK_EQ(astrala::python_float_repr(1e16, false), "1e+16");
    const auto dir = std::filesystem::path(ASTRALA_BASE_CORPUS);
    if (!std::filesystem::exists(dir / "pydumps.json")) {
        ::astrala::test::report("golden corpus missing:", "python dumps corpus", std::source_location::current());
        return;
    }
    using Sep = std::optional<std::pair<std::string_view, std::string_view>>;
    const astrala::PythonDumpOptions combos[] = {
        {},
        {.ensure_ascii = false, .sort_keys = false, .indent = -1, .separators = Sep{}},
        {.ensure_ascii = true, .sort_keys = true, .indent = -1, .separators = Sep{}},
        {.ensure_ascii = true, .sort_keys = false, .indent = -1, .separators = Sep{{",", ":"}}},
        {.ensure_ascii = true, .sort_keys = false, .indent = 2, .separators = Sep{}},
        {.ensure_ascii = true, .sort_keys = false, .indent = 0, .separators = Sep{}},
        {.ensure_ascii = false, .sort_keys = true, .indent = -1, .separators = Sep{{",", ":"}}},
        {.ensure_ascii = true, .sort_keys = false, .indent = 2, .separators = Sep{{", ", ": "}}},
        {.ensure_ascii = false, .sort_keys = true, .indent = 4, .separators = Sep{}},
    };
    auto cases = Json::parse(slurp(dir / "pydumps.json"));
    REQUIRE(cases.has_value());
    std::size_t compared = 0;
    for (const auto& c : cases->items()) {
        auto v = Json::parse(c["in"].str());
        REQUIRE(v.has_value());
        for (std::size_t k = 0; k < std::size(combos); ++k) {
            const std::string got = astrala::python_json_dumps(*v, combos[k]);
            if (got != c["out"][k].str()) std::fputs(std::format("  dumps combo {} differs for {}\n", k, c["in"].str()).c_str(), stderr);
            CHECK_EQ(got, c["out"][k].str());
            ++compared;
        }
    }
    CHECK_EQ(compared, 3000u * std::size(combos));
    auto reprs = Json::parse(slurp(dir / "floatrepr.json"));
    REQUIRE(reprs.has_value());
    for (const auto& r : reprs->items()) {
        std::uint64_t bits = 0;
        const auto& hex = r[0].str();
        (void)std::from_chars(hex.data(), hex.data() + hex.size(), bits, 16);
        const double d = std::bit_cast<double>(bits);
        CHECK_EQ(astrala::python_float_repr(d, false), r[1].str());
        CHECK_EQ(astrala::python_float_repr(d, true), r[2].str());
    }
}

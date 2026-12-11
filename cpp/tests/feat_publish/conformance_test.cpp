// Conformance with the Python reference: fixtures/python.json is written by gen_fixtures.py from astrala/publish.py,
// astrala/icons.py and astrala/lanserve.py; every case there must give the same answer here.
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_publish/icons.hpp"
#include "astrala/feat_publish/lanserve.hpp"
#include "astrala/feat_publish/publish.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_publish;

namespace {

const Json& fixtures() {
    static const Json j = [] {
        auto text = fs::read_file(std::string(ASTRALA_PUB_FIXTURES) + "/python.json", 16u << 20);
        if (!text) return Json();
        auto p = Json::parse(*text);
        return p ? *p : Json();
    }();
    return j;
}

// The fixture stores raw bytes latin-1 decoded: each code point is one byte.
std::string latin1_bytes(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        auto cp = text::decode_utf8(s, i);
        if (!cp) break;
        out.push_back(static_cast<char>(static_cast<unsigned char>(cp->value)));
        i += cp->length;
    }
    return out;
}

template <class R>
Json as_attempt(const R& r) {
    if (r) return Json::object({{"ok", *r}});
    return Json::object({{"error", r.error().message}, {"status", r.error().status}});
}

}   // namespace

TEST(fixtures_present) {
    REQUIRE(fixtures().is_object());
    CHECK(fixtures()["svg"].size() >= 30);
}

TEST(norm_origin_matches_python) {
    for (const Json& c : fixtures()["norm_origin"].items()) {
        const auto got = norm_origin(c.items()[0].str());
        const Json want = c.items()[1];
        if (want.is_null() != !got.has_value() || (got && *got != want.str())) {
            CHECK_EQ(c.items()[0].str(), std::string("<mismatch>"));
        }
    }
}

TEST(slugify_and_check_slug_match_python) {
    for (const Json& c : fixtures()["slugify"].items()) CHECK_EQ(slugify(c.items()[0].str()), c.items()[1].str());
    for (const Json& c : fixtures()["check_slug"].items()) CHECK_EQ(python_json_dumps(as_attempt(check_slug(c.items()[0]))), python_json_dumps(c.items()[1]));
}

TEST(clean_helpers_match_python) {
    const Json old = Json::object({{"name", "old"}});
    for (const Json& c : fixtures()["clean_branding"].items())
        CHECK_EQ(python_json_dumps(as_attempt(clean_branding(c.items()[0], old)), {.sort_keys = true}),
                 python_json_dumps(c.items()[1], {.sort_keys = true}));
    for (const Json& c : fixtures()["clean_origins"].items())
        CHECK_EQ(python_json_dumps(as_attempt(clean_origins(c.items()[0]))), python_json_dumps(c.items()[1]));
    for (const Json& c : fixtures()["clean_host_tools"].items())
        CHECK_EQ(python_json_dumps(as_attempt(clean_host_tools(c.items()[0]))), python_json_dumps(c.items()[1]));
}

TEST(fingerprint_policy_sources_days_match_python) {
    for (const Json& c : fixtures()["fingerprint"].items()) CHECK_EQ(fingerprint(c.items()[0]), c.items()[1].str());
    for (const Json& c : fixtures()["run_policy"].items())
        CHECK_EQ(python_json_dumps(run_policy(c.items()[0], c.items()[1]), {.sort_keys = true}),
                 python_json_dumps(c.items()[2], {.sort_keys = true}));
    Json src = Json::array();
    for (const Json& s : {Json::object({{"n", 1}, {"title", "t"}, {"kind", "url"}, {"ref", "https://a"}, {"path", "/x"}}),
                          Json::object({{"n", 2}, {"kind", "url"}, {"ref", "file:///etc"}}), Json("x"),
                          Json::object({{"kind", "file"}, {"ref", "/p"}})})
        src.push_back(s);
    CHECK_EQ(python_json_dumps(public_sources(src), {.sort_keys = true}), python_json_dumps(fixtures()["public_sources"], {.sort_keys = true}));
    for (const Json& c : fixtures()["utc_day"].items()) CHECK_EQ(utc_day(c.items()[0].double_or(0)), c.items()[1].str());
    for (const Json& c : fixtures()["seconds_to_utc_midnight"].items())
        CHECK_EQ(seconds_to_utc_midnight(c.items()[0].double_or(0)), c.items()[1].int_or(-1));
}

TEST(icon_sniff_matches_python) {
    const std::vector<std::pair<std::string, std::string>> samples = {
        {"png", std::string("\x89PNG\r\n\x1a\nxxxx", 12)}, {"jpeg", "\xff\xd8\xff\xe0"},
        {"webp", std::string("RIFF\0\0\0\0WEBPVP8 ", 16)}, {"svg", "  <svg xmlns='x'>"},
        {"xml_svg", "<?xml version='1.0'?><svg>"}, {"comment_nosvg", "<!-- x -->"}, {"html", "<html>"},
        {"gif", "GIF89a"}, {"empty", ""}, {"bom_svg", "\xef\xbb\xbf<svg>"}, {"svgx", "<svgx>"}};
    for (const auto& [name, data] : samples) {
        const Json& want = fixtures()["sniff"][name];
        const auto got = icons::sniff(data);
        CHECK_EQ(got ? std::string(*got) : std::string("null"), want.is_null() ? std::string("null") : want.str());
    }
}

TEST(svg_sanitiser_output_equals_python_byte_for_byte) {
    std::size_t n = 0;
    for (const auto& [name, c] : fixtures()["svg"].members()) {
        const std::string input = latin1_bytes(c["input"].str());
        auto got = icons::sanitize_svg(input);
        if (c.contains("ok")) {
            CHECK(got.has_value());
            if (got && *got != c["ok"].str()) CHECK_EQ(name + ": " + *got, name + ": " + c["ok"].str());
        } else {
            CHECK(!got.has_value());
            if (!got && got.error().message != c["error"].str()) CHECK_EQ(name + ": " + got.error().message, name + ": " + c["error"].str());
        }
        ++n;
    }
    CHECK(n >= 30);
}

TEST(lan_helpers_match_python) {
    for (const Json& c : fixtures()["split_host"].items()) {
        const auto got = lan::split_host(c.items()[0].str());
        const Json& want = c.items()[1];
        CHECK_EQ(got ? std::format("{}|{}", got->first, got->second) : std::string("null"),
                 want.is_null() ? std::string("null") : std::format("{}|{}", want.items()[0].str(), want.items()[1].str()));
    }
    for (const Json& c : fixtures()["clean_name"].items()) {
        const auto got = lan::clean_name(c.items()[0]);
        CHECK_EQ(got.value_or("null"), c.items()[1].is_null() ? std::string("null") : c.items()[1].str());
    }
    for (const Json& c : fixtures()["route_allowed"].items())
        CHECK_EQ(lan::route_allowed(c.items()[0].str(), c.items()[1].str()), c.items()[2].truthy());
    CHECK_EQ(python_json_dumps(lan::allow_list()), python_json_dumps(fixtures()["allow_list"]));
}

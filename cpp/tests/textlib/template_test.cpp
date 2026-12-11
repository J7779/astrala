// Page templates: byte-for-byte comparison with Jinja 3.1 (fixtures/templates.json from gen_fixtures.py: the 7 page
// templates of resources/templates and synthetic templates, rendered with the environment astrala/web.py builds),
// hostile inputs and the mutation loop.
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

#include "astrala/base/json.hpp"
#include "astrala/textlib/template.hpp"
#include "test.hpp"

using namespace astrala::textlib;
using astrala::Json;

namespace {

Json load_fixture(std::string_view name) {
    std::ifstream in(std::string(ASTRALA_TEXTLIB_FIXTURES) + "/" + std::string(name), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    auto j = Json::parse(ss.str());
    return j ? std::move(*j) : Json();
}

std::vector<std::pair<std::string, std::string>> sources_of(const Json& fx) {
    std::vector<std::pair<std::string, std::string>> src;
    for (const auto& [k, v] : fx["pages"].members()) src.emplace_back(k, v.str());
    for (const auto& [k, v] : fx["synthetic"].members()) src.emplace_back(k, v.str());
    return src;
}

}   // namespace

TEST(templates_render_like_jinja) {
    const Json fx = load_fixture("templates.json");
    REQUIRE(fx["cases"].size() > 40);
    REQUIRE(fx["pages"].size() == 7);
    auto set = Templates::from_sources(sources_of(fx));
    if (!set) std::fputs(set.error().message.c_str(), stderr);
    REQUIRE(set);
    int bad = 0;
    for (const auto& c : fx["cases"].items()) {
        auto r = set->render(c["name"].str(), c["ctx"]);
        if (c.contains("out")) {
            if (!r || *r != c["out"].str()) {
                ++bad;
                std::fputs(std::format("  TEMPLATE {}: got {} want {}\n", c["name"].str(), r ? Json(*r).dump() : r.error().message,
                                       c["out"].dump()).c_str(), stderr);
            }
        } else if (c.contains("undefined")) {
            if (r || r.error().code != "template_undefined" || r.error().message != c["undefined"].str()) {
                ++bad;
                std::fputs(std::format("  TEMPLATE {}: got {} want undefined {}\n", c["name"].str(), r ? *r : r.error().message,
                                       c["undefined"].str()).c_str(), stderr);
            }
        } else {
            CHECK(!r);
        }
    }
    CHECK_EQ(bad, 0);
}

TEST(templates_load_the_app_directory) {
    auto set = Templates::load_directory(std::string(ASTRALA_TEXTLIB_FIXTURES) + "/../../../../resources/templates");
    REQUIRE(set);
    for (const char* n : {"base.html", "error.html", "login.html", "invite.html", "agent_page.html", "embed.html", "app.html"})
        CHECK(set->contains(n));
    auto missing = set->render("nope.html", Json::object());
    REQUIRE(!missing);
    CHECK_EQ(missing.error().code, std::string("not_found"));
}

TEST(templates_syntax_errors_and_limits) {
    auto bad = [](std::string src) {
        auto s = Templates::from_sources({{"t.html", std::move(src)}});
        return s ? std::string("ok") : s.error().code + ": " + s.error().message;
    };
    CHECK(bad("{% if x %}a").starts_with("template_syntax: t.html line 1: Unexpected end of template"));
    CHECK(bad("{% endif %}").starts_with("template_syntax"));
    CHECK(bad("{% set x = 1 %}").find("Encountered unknown tag 'set'.") != std::string::npos);
    CHECK(bad("{{ x | nosuch }}").find("No filter named 'nosuch'.") != std::string::npos);
    CHECK(bad("{{ x ").starts_with("template_syntax"));
    CHECK(bad("{# x").starts_with("template_syntax"));
    CHECK(bad("{{ 'abc }}").starts_with("template_syntax"));
    CHECK(bad("{% block a %}{% endblock b %}").find("mismatching name") != std::string::npos);
    CHECK(bad("{{ 99999999999999999999999 }}").starts_with("template_syntax"));
    std::string deep;
    for (int i = 0; i < 200; ++i) deep += "{% if a %}";
    CHECK(bad(deep).starts_with("template_syntax"));
    std::string deep_expr(500, '(');
    CHECK(bad("{{ " + deep_expr + " }}").starts_with("template_syntax"));
    std::string nots;
    for (int i = 0; i < 500; ++i) nots += "not ";
    CHECK(bad("{{ " + nots + "a }}").starts_with("template_syntax"));
    CHECK(bad(std::string(kTemplateMaxBytes + 1, 'x')).starts_with("limit"));
    // include cycles and too much output stop with an error
    auto cyc = Templates::from_sources({{"a.html", "{% include 'b.html' %}"}, {"b.html", "{% include 'a.html' %}"}});
    REQUIRE(cyc);
    auto r = cyc->render("a.html", Json::object());
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("limit"));
    auto ext = Templates::from_sources({{"a.html", "{% extends 'a.html' %}"}});
    REQUIRE(ext);
    CHECK(!ext->render("a.html", Json::object()));
    auto big = Templates::from_sources({{"a.html", "{% for x in l %}{% for y in l %}{{ s }}{% endfor %}{% endfor %}"}});
    REQUIRE(big);
    Json ctx = Json::object();
    Json l = Json::array();
    for (int i = 0; i < 1000; ++i) l.push_back(i);
    ctx.set("l", l);
    ctx.set("s", std::string(100, 'x'));
    auto out = big->render("a.html", ctx);
    REQUIRE(!out);
    CHECK_EQ(out.error().code, std::string("limit"));
}

TEST(templates_non_strict_undefined) {
    TemplateOptions o;
    o.strict_undefined = false;
    auto set = Templates::from_sources({{"t.html", "[{{ nope }}|{% if nope %}y{% else %}n{% endif %}|{% for x in nope %}x{% endfor %}]"}}, o);
    REQUIRE(set);
    auto r = set->render("t.html", Json::object());
    REQUIRE(r);
    CHECK_EQ(*r, std::string("[|n|]"));
}

TEST(templates_mutation_loop) {
    const Json fx = load_fixture("templates.json");
    auto base = sources_of(fx);
    REQUIRE(!base.empty());
    const Json ctx = fx["cases"].items().front()["ctx"];
    const char alphabet[] = "{}%#-+|'\". ()[]=!<>ifendforblockextendsincludeorandnotx\n\xff";
    std::uint64_t s = 0x7e3a1b2c9d4fULL;
    auto rnd = [&](std::size_t n) {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return static_cast<std::size_t>((s * 2685821657736338717ull) % n);
    };
    std::size_t parsed = 0;
    for (int it = 0; it < 3000; ++it) {
        auto src = base;
        auto& victim = src[rnd(src.size())].second;
        for (std::size_t e = 0, edits = 1 + rnd(6); e < edits && !victim.empty(); ++e) {
            const std::size_t at = rnd(victim.size());
            switch (rnd(3)) {
                case 0: victim.insert(at, 1, alphabet[rnd(sizeof(alphabet) - 1)]); break;
                case 1: victim.erase(at, 1 + rnd(8)); break;
                default: victim[at] = alphabet[rnd(sizeof(alphabet) - 1)]; break;
            }
        }
        auto set = Templates::from_sources(src);
        if (!set) continue;
        ++parsed;
        for (const auto& [name, _] : src) (void)set->render(name, ctx);
    }
    std::fputs(std::format("  template mutation loop: 3000 mutated sets, {} parsed\n", parsed).c_str(), stderr);
    CHECK(parsed > 100);
}

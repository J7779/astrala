// The `template` helper program driven through proc::Helper (the core's client side), as
// cpp/src/feat_modelsx/template.cpp does through HelperHost::once("template"). Messages as cpp/helpers/template.py.
#include <filesystem>
#include <format>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/proc/helper.hpp"
#include "test.hpp"

using astrala::Json;

namespace {

astrala::proc::HelperConfig config() {
    astrala::proc::HelperConfig c;
    c.name = "template";
#if ASTRALA_WINDOWS
    // the build path has no drive letter when the build ran in a container ("/b/helpers/template.exe")
    c.argv = {std::filesystem::absolute(std::filesystem::path(ASTRALA_TEMPLATE_HELPER)).string()};
#else
    c.argv = {ASTRALA_TEMPLATE_HELPER};
#endif
    c.start_timeout = std::chrono::milliseconds(10'000);
    return c;
}

astrala::Result<Json> render_once(Json params) {
    astrala::proc::Helper h(config());
    return h.call("render", std::move(params));
}

Json obj(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

}   // namespace

TEST(jinja_helper_renders) {
    auto r = render_once(obj(R"({"template":"{% for m in messages %}[{{ m.role }}:{{ m.content }}]{% endfor %}{{ bos_token }}{{ eos_token }}{{ add_generation_prompt }}{{ tools }}{{ flag }}",)"
                             R"("messages":[{"role":"user","content":"hé"}],"bos_token":"<B>","add_generation_prompt":false,"extra":{"flag":"X"}})"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->find("text")->str(), std::string("[user:hé]<B></s>FalseNoneX"));
}

TEST(jinja_helper_sample_conversation) {
    auto r = render_once(obj(R"({"template":"{{ messages | length }}{{ messages[3].content }}{{ add_generation_prompt }}"})"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->find("text")->str(), std::string("4And of Italy?True"));
}

TEST(jinja_helper_errors) {
    auto e1 = render_once(obj(R"({"template":"  \n "})"));
    REQUIRE(!e1.has_value());
    CHECK_EQ(e1.error().code, std::string("template"));
    CHECK_EQ(e1.error().message, std::string("The template is empty."));
    auto e2 = render_once(Json::object({{"template", Json(std::string(200'001, 'a'))}}));
    REQUIRE(!e2.has_value());
    CHECK_EQ(e2.error().message, std::string("The template is too long."));
    auto e3 = render_once(obj(R"({"template":"{{ raise_exception('No tools here') }}"})"));
    REQUIRE(!e3.has_value());
    CHECK_EQ(e3.error().code, std::string("template"));
    CHECK_EQ(e3.error().message, std::string("Template error: No tools here"));
    auto e4 = render_once(obj(R"({"template":"{% for i in range(999999) %}xxxxxxxxxx{% endfor %}"})"));
    REQUIRE(!e4.has_value());
    CHECK_EQ(e4.error().message, std::string("The rendered prompt is too long."));
    auto e5 = render_once(obj(R"({"template":"{% macro f(n) %}{{ f(n + 1) }}{% endmacro %}{{ f(0) }}"})"));
    REQUIRE(!e5.has_value());
    CHECK_EQ(e5.error().message, std::string("Template error: nested too deeply."));
    auto e6 = render_once(obj(R"({"template":"{{ 'x' * 2000000 }}"})"));
    REQUIRE(!e6.has_value());
    CHECK_EQ(e6.error().message, std::string("Template error: the template repeats a value too many times"));
}

TEST(jinja_helper_one_render_per_process) {
    astrala::proc::Helper h(config());
    auto a = h.call("render", obj(R"({"template":"a"})"));
    REQUIRE(a.has_value());
    auto b = h.call("render", obj(R"({"template":"b"})"));
    REQUIRE(!b.has_value());
    CHECK_EQ(b.error().code, std::string("bad_request"));
    CHECK_EQ(b.error().message, std::string("This helper renders one template per process."));
    auto c = h.call("nope", Json::object());
    REQUIRE(!c.has_value());
    CHECK_EQ(c.error().code, std::string("unknown_method"));
}

// The hostile templates feat_modelsx checks through the real host (cpp/tests/feat_modelsx/fixtures/templates.json,
// written from astrala/modelsx.py render_template): same text, same refusal message; the two cases Python's process
// limits stop end this helper's process too (the host then reports its own "stopped" text).
TEST(jinja_helper_feat_modelsx_fixtures) {
    auto raw = astrala::fs::read_file(std::string(ASTRALA_JINJA_FIXTURES) + "/../../feat_modelsx/fixtures/templates.json");
    REQUIRE(raw.has_value());
    auto all = Json::parse(*raw);
    REQUIRE(all.has_value());
    int n = 0;
    for (const auto& [name, c] : all->members()) {
        ++n;
        auto r = render_once(Json::object({{"template", Json(c.find("template")->str())}}));
        if (const Json* text = c.find("text")) {
            if (!r) ::astrala::test::report("render", std::format("{}: {}", name, r.error().message), std::source_location::current());
            else CHECK_EQ(r->find("text")->str(), text->str());
            continue;
        }
        REQUIRE(!r.has_value());
        std::string want = c.find("error")->str();
        if (want.starts_with("The template needed more than")) {
            CHECK(r.error().code != std::string("template"));   // the process ended
            continue;
        }
        if (r.error().message != want)
            ::astrala::test::report("message", std::format("{}: C++ [{}] vs Python [{}]", name, r.error().message, want), std::source_location::current());
    }
    CHECK(n >= 20);
}

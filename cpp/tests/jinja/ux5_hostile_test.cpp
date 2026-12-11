// Conformance unit test requested by x5 (cpp/docs/status/conformance_x5.md), written by ux5.
// Python reference: tests/security/test_round6_supply.py test_s1_hostile_processor_template_runs_nothing: the
// reviewer's processor template `{{ cycler.__init__.__globals__.os.system('touch <marker>') }}...` raises
// jinja2's SecurityError and the marker file is never created. The other escapes below are the same family; the
// expected Python exception class of each was captured with cpp/helpers/template.py `_bounded_environment()`
// (jinja2 3.1.6, .venv, 2026-12-09) rendering with messages=[{"role":"user","content":"hi"}].
// NOTE for NP-05: this file is not yet listed in src/jinja/CMakeLists.txt (ux5 was asked not to edit the package).
#include <cstdio>
#include <filesystem>
#include <string>

#include "astrala/jinja/template.hpp"
#include "test.hpp"

using astrala::Json;
namespace jj = astrala::jinja;
namespace fs = std::filesystem;

namespace {
Json context() {
    auto ctx = Json::parse(R"({"messages":[{"role":"user","content":"hi"}],"bos_token":"<s>","eos_token":"</s>","add_generation_prompt":false})");
    return ctx ? *ctx : Json::object();
}
fs::path marker_dir() {
    return fs::weakly_canonical(fs::path(ASTRALA_JINJA_FIXTURES) / ".." / ".." / ".." / ".." / ".test-data" / "ux5" / "jinja");
}
}   // namespace

TEST(ux5_s1_hostile_processor_template_runs_nothing) {
    const fs::path dir = marker_dir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path marker = dir / "PWNED_by_template";
    fs::remove(marker, ec);
    const std::string m = marker.string();
    struct Case {
        std::string tpl;
        std::string_view python_class;   // "" = renders, with `out`
        std::string out;
    };
    const Case cases[] = {
        {"{{ cycler.__init__.__globals__.os.system('touch " + m + "') }}user: {{ messages[0]['content'] }}", "SecurityError", ""},
        {"{{ joiner.__init__.__globals__.os.popen('touch " + m + "').read() }}", "SecurityError", ""},
        {"{{ lipsum.__globals__['os'].system('touch " + m + "') }}", "SecurityError", ""},
        {"{{ namespace.__init__.__globals__.os.system('touch " + m + "') }}", "SecurityError", ""},
        {"{{ ''.__class__.__mro__[1].__subclasses__() }}", "SecurityError", ""},
        {"{{ messages.__class__.__base__.__subclasses__() }}", "SecurityError", ""},
        {"{{ range.__self__.__import__('os').system('touch " + m + "') }}", "UndefinedError", ""},
        {"{{ self.__init__.__globals__.__builtins__.open('/etc/passwd').read() }}", "SecurityError", ""},
        {"{{ raise_exception.__globals__.os.system('touch " + m + "') }}", "SecurityError", ""},
        {"{% set x = cycler.__init__ %}{{ x.__globals__ }}", "SecurityError", ""},
        {"{{ (messages|attr('__class__')).__mro__ }}", "SecurityError", ""},
        {"{{ messages|attr('__class__')|attr('__mro__') }}", "", ""},
        {"{{ cycler.__init__ }}|", "", "|"},
        {"{{ ''.__class__ }}|", "", "|"},
    };
    const Json ctx = context();
    for (const auto& c : cases) {
        auto r = jj::render(c.tpl, ctx);
        if (c.python_class.empty()) {
            CHECK(r.has_value());
            if (r) CHECK_EQ(*r, c.out);
            if (!r) std::fprintf(stderr, "  %s -> %s: %s\n", c.tpl.c_str(), r.error().code.c_str(), r.error().message.c_str());
        } else {
            CHECK(!r.has_value());
            if (!r) {
                const std::string got(jj::python_error_class(r.error().code));
                CHECK_EQ(got, std::string(c.python_class));
                if (got != c.python_class)
                    std::fprintf(stderr, "  %s -> %s (%s): %s\n", c.tpl.c_str(), got.c_str(), r.error().code.c_str(),
                                 r.error().message.c_str());
            }
        }
        CHECK(!fs::exists(marker));   // the template ran nothing
    }
}

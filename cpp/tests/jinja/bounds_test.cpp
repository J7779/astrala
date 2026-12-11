// Safety bounds of astrala_jinja: each limit in jinja::Limits refuses with its documented code, and generated
// malformed templates never crash (run under ASan+UBSan in cpp/build-np05-asan).
#include <chrono>
#include <format>
#include <string>

#include "astrala/base/json.hpp"
#include "astrala/jinja/template.hpp"
#include "test.hpp"

using astrala::Json;
namespace jj = astrala::jinja;

namespace {

Json chat() {
    auto j = Json::parse(R"({"messages":[{"role":"user","content":"hi"}],"add_generation_prompt":true,"x":5})");
    return j ? *j : Json();
}

std::string code_of(std::string_view tpl, const jj::Options& o = {}) {
    auto r = jj::render(tpl, chat(), o);
    return r ? std::string("ok") : r.error().code;
}

std::string repeat(std::string_view s, std::size_t n) {
    std::string out;
    for (std::size_t i = 0; i < n; ++i) out += s;
    return out;
}

}   // namespace

TEST(jinja_bound_source_size) {
    jj::Options o;
    std::string big(o.limits.max_source_chars, 'a');
    CHECK_EQ(code_of(big), std::string("ok"));
    big.push_back('a');
    auto r = jj::render(big, chat());
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("limit"));
    CHECK_EQ(r.error().message, std::string("The template is too long."));
    // counted in code points, as Python's len()
    std::string wide;
    for (std::size_t i = 0; i < o.limits.max_source_chars; ++i) wide += "\xc3\xa9";
    CHECK_EQ(code_of(wide), std::string("ok"));
    CHECK_EQ(code_of("\xff\xfe"), std::string("encoding"));
    CHECK_EQ(code_of("a\xed\xa0\x80"), std::string("encoding"));   // a surrogate encoded in UTF-8
}

TEST(jinja_bound_nesting) {
    CHECK_EQ(code_of(repeat("{% if true %}", 150) + "x" + repeat("{% endif %}", 150)), std::string("ok"));
    CHECK_EQ(code_of(repeat("{% if true %}", 5000) + "x" + repeat("{% endif %}", 5000)), std::string("recursion"));
    CHECK_EQ(code_of("{{ " + repeat("(", 60000) + "1" + repeat(")", 60000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ " + repeat("[", 60000) + repeat("]", 60000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ " + repeat("-", 100000) + "1 }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ " + repeat("not ", 30000) + "1 }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ 1" + repeat("|string", 20000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ x" + repeat(".a", 50000) + " }}"), std::string("recursion"));
    jj::Options tight;
    tight.limits.max_nesting = 10;
    CHECK_EQ(code_of(repeat("{% for i in [1] %}", 11) + repeat("{% endfor %}", 11), tight), std::string("recursion"));
    CHECK_EQ(code_of(repeat("{% for i in [1] %}", 4) + repeat("{% endfor %}", 4), tight), std::string("ok"));
}

TEST(jinja_bound_recursion) {
    auto r = jj::render("{% macro f(n) %}{{ f(n + 1) }}{% endmacro %}{{ f(0) }}", chat());
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("recursion"));
    CHECK_EQ(r.error().message, std::string("Template error: nested too deeply."));
    CHECK_EQ(code_of("{% for i in [[[[1]]]] recursive %}{% if i is iterable %}{{ loop(i) }}{% endif %}{% endfor %}"), std::string("ok"));
    CHECK_EQ(code_of("{% set l = [1] %}{% for i in l recursive %}{{ loop(l) }}{% endfor %}"), std::string("recursion"));
    CHECK_EQ(code_of("{% macro m() %}{{ caller() }}{% endmacro %}{% macro c() %}{% call m() %}{{ c() }}{% endcall %}{% endmacro %}{{ c() }}"),
             std::string("recursion"));
    jj::Options tight;
    tight.limits.max_call_depth = 5;
    CHECK_EQ(code_of("{% macro f(n) %}{% if n %}{{ f(n - 1) }}{% endif %}{% endmacro %}{{ f(4) }}", tight), std::string("ok"));
    CHECK_EQ(code_of("{% macro f(n) %}{% if n %}{{ f(n - 1) }}{% endif %}{% endmacro %}{{ f(6) }}", tight), std::string("recursion"));
}

TEST(jinja_bound_steps_and_time) {
    jj::Options o;
    o.limits.max_steps = 100'000;
    CHECK_EQ(code_of("{% for i in range(999999) %}{% endfor %}", o), std::string("limit"));
    CHECK_EQ(code_of("{% for i in range(1000) %}{% endfor %}", o), std::string("ok"));
    auto t0 = std::chrono::steady_clock::now();
    jj::Options slow;
    slow.limits.max_time = std::chrono::milliseconds(300);
    auto r = jj::render("{% for i in range(999999) %}{% for j in range(999999) %}{% endfor %}{% endfor %}", chat(), slow);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("limit"));
    CHECK(ms < 3000);
    // the default limits stop the same template (steps or time, whichever first)
    CHECK_EQ(code_of("{% for i in range(999999) %}{% for j in range(999999) %}{% endfor %}{% endfor %}"), std::string("limit"));
    // a while-true through recursive loops is caught by depth
    CHECK_EQ(code_of("{% for i in range(10**9) %}x{% endfor %}"), std::string("security"));
}

TEST(jinja_bound_output) {
    auto r = jj::render("{% for i in range(999999) %}xxxxxxxxxx{% endfor %}", chat());
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("too_long"));
    CHECK_EQ(r.error().message, std::string("The rendered prompt is too long."));
    jj::Options o;
    o.limits.max_output_chars = 10;
    CHECK_EQ(code_of("0123456789", o), std::string("ok"));
    CHECK_EQ(code_of("0123456789a", o), std::string("too_long"));
    CHECK_EQ(code_of("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", o), std::string("ok"));   // code points
    // a macro's buffered output is not the prompt; only what reaches the top level counts
    CHECK_EQ(code_of("{% macro m() %}0123456789abc{% endmacro %}{{ m() | length }}", o), std::string("ok"));
}

TEST(jinja_bound_memory) {
    // template.py's Bounded checks do not cover '~'; the C++ value budget does
    auto r = jj::render("{% set ns = namespace(s='x') %}{% for i in range(40) %}{% set ns.s = ns.s ~ ns.s %}{% endfor %}{{ ns.s|length }}", chat());
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("limit"));
    CHECK_EQ(code_of("{% set ns = namespace(l=[1]) %}{% for i in range(40) %}{% set ns.l = ns.l + ns.l %}{% endfor %}"), std::string("security"));
    jj::Options o;
    o.limits.max_value_bytes = 1 << 20;
    CHECK_EQ(code_of("{% set ns = namespace(s='') %}{% for i in range(100000) %}{% set ns.s = ns.s ~ 'abcdefghij' %}{% endfor %}", o), std::string("limit"));
    jj::Options unbounded;
    unbounded.bounded = false;
    CHECK_EQ(code_of("{{ 'x'.center(60000000) }}"), std::string("security"));
    CHECK_EQ(code_of("{{ 'x'.center(600000000) }}", unbounded), std::string("limit"));
    CHECK_EQ(code_of("{{ '{:>99999999}'.format(1) }}"), std::string("limit"));
}

TEST(jinja_bound_bounded_environment) {
    CHECK_EQ(code_of("{{ 'x' * 1000001 }}"), std::string("security"));
    CHECK_EQ(code_of("{{ 2 ** 100 }}"), std::string("security"));
    CHECK_EQ(code_of("{{ '%1000000d' % 1 }}"), std::string("security"));
    CHECK_EQ(code_of("{{ range(1000001) }}"), std::string("security"));
    CHECK_EQ(code_of("{{ x | default(2000000) }}"), std::string("security"));
    jj::Options t;
    t.bounded = false;
    CHECK_EQ(code_of("{{ range(100001) }}", t), std::string("overflow"));
    CHECK_EQ(code_of("{{ range(100000) | length }}", t), std::string("ok"));
}

TEST(jinja_bound_sandbox) {
    auto r = jj::render("{{ ''.__class__.__mro__ }}", chat());
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("security"));
    for (std::string_view t : {"{{ messages.append(1) }}", "{{ messages[0].update({}) }}", "{{ messages.pop() }}", "{{ ''.__class__() }}",
                               "{{ cycler.__init__() }}", "{{ messages.__getitem__(0) }}"}) {
        CHECK_EQ(code_of(t), std::string("security"));
    }
    for (std::string_view t : {"{% include 'x' %}", "{% import 'x' as y %}", "{% from 'x' import y %}", "{% extends 'x' %}"}) {
        CHECK_EQ(code_of(t), std::string("type"));
    }
    // nothing outside the context is reachable: no environment, files, or config objects
    for (std::string_view t : {"{{ config }}", "{{ request }}", "{{ os }}", "{{ environ }}", "{{ open }}", "{{ __builtins__ }}"}) {
        CHECK_EQ(code_of(t), std::string("ok"));
        CHECK_EQ(*jj::render(t, chat()), std::string(""));
    }
}

TEST(jinja_bound_malformed_generated) {
    // deterministic generator of hostile fragments; every render must end with a value or an Error, never a crash
    static constexpr std::string_view pieces[] = {
        "{{", "}}", "{%", "%}", "{#", "#}", "{%-", "-%}", "if", "for", "in", "endif", "endfor", "else", "elif", "set", "macro",
        "endmacro", "call", "endcall", "(", ")", "[", "]", "{", "}", ",", ":", ".", "|", "~", "+", "-", "*", "**", "/", "//", "%",
        "x", "messages", "loop", "range(3)", "'s'", "\"q", "1", "1.5", "0x", "1e", "not", "and", "or", "is", "defined", "none",
        "raw", "endraw", "\n", " ", "\xc3", "\xa9", "caller()", "namespace()", "recursive", "break", "continue", "=", "==",
        "filter", "upper", "endfilter", "with", "endwith", "block", "endblock", "\\", "'\\u12'", "'\\N{x}'", "_", "__class__"};
    std::uint64_t seed = 0x9E3779B97F4A7C15ULL;
    int rendered = 0, failed = 0;
    for (int n = 0; n < 6000; ++n) {
        std::string t;
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        std::size_t len = 1 + (seed % 40);
        for (std::size_t k = 0; k < len; ++k) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            t += pieces[seed % std::size(pieces)];
            if (seed % 3 == 0) t += " ";
        }
        jj::Options o;
        o.limits.max_time = std::chrono::milliseconds(200);
        auto r = jj::render(t, chat(), o);
        if (r) ++rendered;
        else {
            ++failed;
            CHECK(!r.error().code.empty());
            CHECK(!r.error().message.empty());
        }
    }
    CHECK(rendered > 0);
    CHECK(failed > 0);
    // truncations of real-looking templates
    std::string chatml = "{% for m in messages %}{{ '<|im_start|>' + m['role'] + '\\n' + m['content'] | trim + '<|im_end|>' }}{% if loop.last %}x{% endif %}{% endfor %}";
    for (std::size_t cut = 0; cut <= chatml.size(); ++cut) {
        auto r = jj::render(std::string_view(chatml).substr(0, cut), chat());
        CHECK(r.has_value() || !r.error().code.empty());
    }
}

TEST(jinja_bound_deep_values_and_chains) {
    // values that wrap themselves in a loop
    CHECK_EQ(code_of("{% set ns = namespace(l=[]) %}{% for i in range(5000) %}{% set ns.l = [ns.l] %}{% endfor %}x"), std::string("limit"));
    CHECK_EQ(code_of("{% set ns = namespace(l=[]) %}{% for i in range(5000) %}{% set ns.l = {'a': ns.l} %}{% endfor %}x"), std::string("limit"));
    CHECK_EQ(code_of("{% set ns = namespace(l=[1]) %}{% for i in range(5000) %}{% set ns.l = ns.l | batch(1) | list %}{% endfor %}x"), std::string("limit"));
    CHECK_EQ(code_of("{% set ns = namespace(l=[]) %}{% for i in range(500) %}{% set ns.l = [ns.l] %}{% endfor %}{{ ns.l | length }}"), std::string("ok"));
    // a linked list of namespaces built by mutation, cycles, and macros closing over their own frame: freed flat
    CHECK_EQ(code_of("{% set h = namespace(n=none) %}{% set ns = namespace(cur=h) %}{% for i in range(200000) %}{% set n = namespace(n=none) %}"
                     "{% set c = ns.cur %}{% set c.n = n %}{% set ns.cur = n %}{% endfor %}x"),
             std::string("ok"));
    CHECK_EQ(code_of("{% set ns = namespace() %}{% set ns.me = ns %}{% macro m() %}{{ m }}{% endmacro %}{% for i in range(3) %}{% set ns.l = loop %}{% endfor %}x"),
             std::string("ok"));
    // long left-deep chains in the source
    CHECK_EQ(code_of("{{ 1" + repeat(" + 1", 150) + " }}"), std::string("ok"));
    CHECK_EQ(code_of("{{ 1" + repeat(" + 1", 20000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ x" + repeat(".a", 20000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ x" + repeat("[0]", 20000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ x" + repeat("()", 20000) + " }}"), std::string("recursion"));
    CHECK_EQ(code_of("{{ x is defined is defined }}"), std::string("syntax"));   // jinja2: "You cannot chain multiple tests with is"
    CHECK_EQ(code_of("{% filter upper" + repeat("|lower", 20000) + " %}x{% endfilter %}"), std::string("recursion"));
}

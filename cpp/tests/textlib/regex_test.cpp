// Regex engine tests: API behaviour (Python re semantics), refusals, hostile inputs, linear-time bounds and the
// fixed-seed mutation loop (CPP_COMMON). The differential corpus against Python is in regex_fixture_test.cpp.
#include <chrono>
#include <cstdint>
#include <string>

#include "astrala/textlib/regex.hpp"
#include "test.hpp"

using namespace astrala::textlib;

namespace {

std::string span(std::string_view pat, std::string_view text, unsigned flags = 0) {
    auto rx = Regex::compile(pat, {flags});
    if (!rx) return "ERR " + rx.error().message;
    auto m = rx->search(text);
    if (!m) return "LIMIT";
    if (!m->has_value()) return "none";
    return std::format("{}-{}", (*m)->start(), (*m)->end());
}

std::string code_of(std::string_view pat, RegexOptions o = {}) {
    auto rx = Regex::compile(pat, o);
    return rx ? std::string("ok") : rx.error().code;
}

long long ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

struct Rng {   // xorshift64*, fixed seed: deterministic
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 2685821657736338717ull;
    }
    std::size_t below(std::size_t n) { return static_cast<std::size_t>(next() % n); }
};

}   // namespace

TEST(regex_basic_semantics) {
    CHECK_EQ(span("abc", "xxabcxx"), std::string("2-5"));
    CHECK_EQ(span("a|ab", "ab"), std::string("0-1"));                 // leftmost-first, not longest
    CHECK_EQ(span("^/api/me(/|$)", "/api/me/x"), std::string("0-8"));
    CHECK_EQ(span("x*", "abc"), std::string("0-0"));
    CHECK_EQ(span("a$", "a\n"), std::string("0-1"));                   // $ before a final newline
    CHECK_EQ(span("a\\Z", "a\n"), std::string("none"));
    CHECK_EQ(span("(?m)^b", "a\nb"), std::string("2-3"));
    CHECK_EQ(span("^b", "a\nb"), std::string("none"));
    CHECK_EQ(span(".", "\n"), std::string("none"));
    CHECK_EQ(span(".", "\n", kDotAll), std::string("0-1"));
    CHECK_EQ(span("(?i)straße", "STRAẞE"), std::string("0-8"));
    CHECK_EQ(span("(?i)k", "\xE2\x84\xAA"), std::string("0-3"));       // KELVIN SIGN folds to k
    CHECK_EQ(span("(?ai)k", "\xE2\x84\xAA"), std::string("none"));     // not with ASCII
    CHECK_EQ(span("\\w+", "héllo wörld"), std::string("0-6"));
    CHECK_EQ(span("(?a)\\w+", "héllo"), std::string("0-1"));
    CHECK_EQ(span("\\d+", "x\xD9\xA3\xD9\xA4"), std::string("1-5"));   // Arabic-Indic digits are \d (str patterns)
    CHECK_EQ(span("\\bfoo\\b", "a foo."), std::string("2-5"));
    CHECK_EQ(span("a{2,3}?", "aaaa"), std::string("0-2"));
    CHECK_EQ(span("(?x) a b # comment", "ab"), std::string("0-2"));
}

TEST(regex_groups_and_names) {
    auto rx = Regex::compile("(?P<user>[a-z]+)@(?P<host>[a-z.]+)(:(\\d+))?");
    REQUIRE(rx);
    CHECK_EQ(rx->groups(), std::size_t{4});
    CHECK(rx->group_index("host") == std::optional<std::size_t>(2));
    auto m = rx->search("mail bob@example.org now");
    REQUIRE(m && m->has_value());
    CHECK((*m)->group("user") == std::optional<std::string_view>("bob"));
    CHECK((*m)->group(2) == std::optional<std::string_view>("example.org"));
    CHECK(!(*m)->matched(3));
    CHECK_EQ((*m)->start(3), Match::npos);
    CHECK(!(*m)->group("nope").has_value());
    // repeated group keeps the last iteration; an empty last iteration is kept as Python does
    auto r2 = Regex::compile("(a*)*");
    REQUIRE(r2);
    auto m2 = r2->search("a");
    REQUIRE(m2 && m2->has_value());
    CHECK_EQ((*m2)->start(1), std::size_t{1});
}

TEST(regex_pos_endpos_like_python) {
    auto rx = Regex::compile("^a|\\bb");
    REQUIRE(rx);
    auto m = rx->search("ab b", 1);   // ^ does not match at pos; \b looks at the character before pos
    REQUIRE(m);
    REQUIRE(m->has_value());
    CHECK_EQ((*m)->start(), std::size_t{3});
    auto e = Regex::compile("a$");
    REQUIRE(e);
    auto m2 = e->search("aaa", 0, 2);   // endpos truncates: $ matches at 2
    REQUIRE(m2 && m2->has_value());
    CHECK_EQ((*m2)->start(), std::size_t{1});
    auto m3 = e->search("aaa", 3, 2);   // pos > endpos: no match
    REQUIRE(m3);
    CHECK(!m3->has_value());
    auto f = Regex::compile("a|ab");
    REQUIRE(f);
    auto fm = f->fullmatch("ab");
    REQUIRE(fm && fm->has_value());
    CHECK_EQ((*fm)->end(), std::size_t{2});
}

TEST(regex_sub_split_finditer) {
    auto rx = Regex::compile("x*");
    REQUIRE(rx);
    CHECK(rx->sub("-", "abxd") == std::string("-a-b--d-"));   // Python 3.7+ empty-match rules
    auto sp = Regex::compile("\\b")->split("a b");
    REQUIRE(sp);
    CHECK_EQ(sp->size(), std::size_t{5});
    auto g = Regex::compile("(\\w)(\\d)?");
    REQUIRE(g);
    CHECK(g->sub("[\\g<1>\\2\\g<0>]", "ab1") == std::string("[aa][b1b1]"));
    CHECK(g->sub("\\n\\t\\\\\\.", "a") == std::string("\n\t\\\\."));
    CHECK(g->sub([](const Match& m) { return std::string(m.group(1).value_or("?")) + "!"; }, "ab", 1) == std::string("a!b"));
    auto bad = g->sub("\\3", "a");
    REQUIRE(!bad);
    CHECK_EQ(bad.error().message, std::string("invalid group reference 3 at position 1"));
    auto bad2 = g->sub("\\q", "a");
    REQUIRE(!bad2);
    CHECK_EQ(bad2.error().message, std::string("bad escape \\q at position 0"));
    auto bad3 = g->sub("\\g<nope>", "a");
    REQUIRE(!bad3);
    CHECK_EQ(bad3.error().message, std::string("unknown group name 'nope'"));
    auto s2 = Regex::compile("(,)|;")->split("a,b;c", 0);
    REQUIRE(s2);
    REQUIRE(s2->size() == 5);   // Python: ['a', ',', 'b', None, 'c']
    CHECK(!(*s2)[3].has_value());   // the group did not take part at ';'
    auto lim = Regex::compile("a")->find_all("aaaa", 2);
    REQUIRE(!lim);
    CHECK_EQ(lim.error().code, std::string("limit"));
}

TEST(regex_refusals_and_errors) {
    CHECK_EQ(code_of("(a)\\1"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("(?P<a>x)(?P=a)"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("(?=a)"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("(?<!a)b"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("(?>a)"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("a++"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("\\N{DIGIT ONE}"), std::string("regex_unsupported"));
    CHECK_EQ(code_of("(?<!a)b", {0, true}), std::string("ok"));
    CHECK_EQ(code_of("(?<!ab)c", {0, true}), std::string("regex_unsupported"));   // only one character
    CHECK_EQ(code_of("(?<=a+)b", {0, true}), std::string("regex_syntax"));        // Python: not fixed width
    auto e = Regex::compile("(a)\\1");
    REQUIRE(!e);
    CHECK_EQ(e.error().message, std::string("back-references are not supported at position 3"));
    auto s = Regex::compile("a{2,1}");
    REQUIRE(!s);
    CHECK_EQ(s.error().message, std::string("min repeat greater than max repeat at position 2"));
    CHECK_EQ(code_of("\xff"), std::string("regex_syntax"));            // invalid UTF-8 pattern
    CHECK_EQ(code_of("a{4294967295}"), std::string("regex_syntax"));   // Python: OverflowError
    CHECK_EQ(code_of("a{100000}"), std::string("regex_limit"));        // Python accepts; too large here
    CHECK_EQ(code_of("(?:a{1000}){1000}"), std::string("regex_limit"));
    CHECK_EQ(code_of(std::string(kRegexMaxPatternBytes + 1, 'a')), std::string("regex_limit"));
    std::string deep;
    for (int i = 0; i < 400; ++i) deep += "(";
    deep += "a";
    for (int i = 0; i < 400; ++i) deep += ")";
    CHECK_EQ(code_of(deep), std::string("regex_limit"));
    std::string ok_deep;
    for (int i = 0; i < 100; ++i) ok_deep += "(";
    ok_deep += "a";
    for (int i = 0; i < 100; ++i) ok_deep += ")?";
    CHECK_EQ(code_of(ok_deep), std::string("ok"));
    CHECK_EQ(code_of("((((((((a*)*)*)*)*)*)*)*)"), std::string("ok"));          // nested nullable loops: 2^depth copies
    CHECK_EQ(code_of("(((((((((((((((((((a*)*)*)*)*)*)*)*)*)*)*)*)*)*)*)*)*)*)*)"), std::string("regex_limit"));
    std::string many;
    for (int i = 0; i < 600; ++i) many += "(a)";
    CHECK_EQ(code_of(many), std::string("regex_limit"));
}

TEST(regex_char_lookaround_option) {
    RegexOptions o;
    o.allow_char_lookaround = true;
    auto rx = Regex::compile(R"((?<![\d-])\d{3}-\d{2}-\d{4}(?![\d-]))", o);
    REQUIRE(rx);
    CHECK(rx->contains("ssn 123-45-6789.").value_or(false));
    CHECK(!rx->contains("1123-45-6789").value_or(true));
    CHECK(!rx->contains("123-45-67890").value_or(true));
}

TEST(regex_invalid_utf8_subject) {
    auto rx = Regex::compile("a.b");
    REQUIRE(rx);
    const std::string t = std::string("xa") + "\xff" + "b";   // an invalid byte is one character for '.'
    auto m = rx->search(t);
    REQUIRE(m && m->has_value());
    CHECK_EQ((*m)->start(), std::size_t{1});
    CHECK_EQ((*m)->end(), std::size_t{4});
    auto w = Regex::compile("\\w+");
    auto m2 = w->search(std::string("\xc3") + "\x28" + "ab");   // truncated sequence then ASCII
    REQUIRE(m2 && m2->has_value());
    CHECK_EQ((*m2)->start(), std::size_t{2});
    auto esc = Regex::compile("\\udcff");   // Python's surrogateescape code for byte 0xFF
    REQUIRE(esc);
    CHECK(esc->contains("a\xff").value_or(false));
    CHECK_EQ(char_offset("h\xC3\xA9llo", 3), std::size_t{2});
    CHECK_EQ(char_offset("\xff\xfe", 2), std::size_t{2});
}

TEST(regex_catastrophic_patterns_are_linear) {
    struct Case {
        const char* pattern;
        std::string text;
    };
    const std::string as(100'000, 'a');
    const Case cases[] = {
        {"(a+)+$", as + "!"},
        {"(a|aa)+$", as + "!"},
        {"(.*a){20}", std::string(5'000, 'a')},
        {"(a*)*b", as},
        {"(?:a?){30}a{30}", std::string(30, 'a')},
        {"(\\w+\\s?)+$", std::string(50'000, 'x') + "!"},
        {"^(([a-z])+.)+[A-Z]([a-z])+$", std::string(50'000, 'a') + "!"},
        {"(x+x+)+y", std::string(50'000, 'x')},
    };
    for (const auto& c : cases) {
        auto rx = Regex::compile(c.pattern);
        REQUIRE(rx);
        const auto t0 = std::chrono::steady_clock::now();
        auto r = rx->search(c.text);
        CHECK(r.has_value());
        auto all = rx->find_all(c.text);
        CHECK(all.has_value());
        const auto ms = ms_since(t0);
        std::fputs(std::format("  {:<32} on {:>7} bytes: {} ms\n", c.pattern, c.text.size(), ms).c_str(), stderr);
        CHECK(ms < 5000);
    }
}

TEST(regex_step_budget_is_the_deadline) {
    auto rx = Regex::compile("(a|aa)+$");
    REQUIRE(rx);
    MatchLimits lim;
    lim.step_budget = 10'000;
    auto r = rx->search(std::string(100'000, 'a') + "!", 0, Match::npos, lim);
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("limit"));
    auto ok = rx->search("aaa", 0, Match::npos, lim);
    CHECK(ok.has_value());
}

TEST(regex_huge_counted_repetition_and_nesting_run) {
    auto rx = Regex::compile("\\d{1,40000}x");   // Python accepts this; 80000 instructions here
    REQUIRE(rx);
    const auto t0 = std::chrono::steady_clock::now();
    auto r = rx->search(std::string(3'000, '1'));
    CHECK(r.has_value() && !r->has_value());
    CHECK(ms_since(t0) < 30'000);
}

TEST(regex_mutation_loop) {
    // Fixed-seed mutations of valid patterns and texts: compile and match must return a value or an error.
    const std::string seeds[] = {
        "^/api/(?P<id>[^/]+)/x$", "(a|b)*c{1,3}?", "[^\\W\\d_]+\\s*(?i:k)", "(?x) a b # c\n|d", "\\bfoo\\B.\\Z",
        "(?m)^\\w+$", "[a-z\\d.-]{2,}@\\w+", "(?:(a)|b|)+", "\\x41\\u00e9\\U0001F600\\0\\101", "(?s).*?(?#c)$",
    };
    const std::string texts[] = {"", "abc", "/api/x/x", "a\nb\n", "\xff\xfe\xc3", "héllo wörld ẞ", "aaaaaaaaaab"};
    const char alphabet[] = "()[]{}?*+|^$\\.-:,=<>!#Pxadsw0123456789aAbB \n\xc3\xa9\xff";
    Rng rng{0x5eed1234abcdULL};
    std::size_t compiled = 0, refused = 0;
    for (int it = 0; it < 6000; ++it) {
        std::string p = seeds[rng.below(std::size(seeds))];
        const std::size_t edits = 1 + rng.below(4);
        for (std::size_t e = 0; e < edits; ++e) {
            const std::size_t at = p.empty() ? 0 : rng.below(p.size() + 1);
            switch (rng.below(3)) {
                case 0: p.insert(at, 1, alphabet[rng.below(sizeof(alphabet) - 1)]); break;
                case 1: if (at < p.size()) p.erase(at, 1); break;
                default: if (at < p.size()) p[at] = alphabet[rng.below(sizeof(alphabet) - 1)]; break;
            }
        }
        RegexOptions o;
        o.flags = (rng.below(2) ? kIgnoreCase : 0u) | (rng.below(4) == 0 ? kVerbose : 0u) | (rng.below(5) == 0 ? kAscii : 0u);
        o.allow_char_lookaround = rng.below(2) == 0;
        auto rx = Regex::compile(p, o);
        if (!rx) {
            ++refused;
            CHECK(!rx.error().message.empty());
            continue;
        }
        ++compiled;
        std::string t = texts[rng.below(std::size(texts))];
        if (!t.empty() && rng.below(2)) t[rng.below(t.size())] = alphabet[rng.below(sizeof(alphabet) - 1)];
        MatchLimits lim;
        lim.step_budget = 5'000'000;
        (void)rx->search(t, 0, Match::npos, lim);
        (void)rx->fullmatch(t, 0, Match::npos, lim);
        (void)rx->find_all(t, 1000, lim);
        (void)rx->sub("<\\g<0>>", t, 0, lim);
        (void)rx->split(t, 0, lim);
    }
    std::fputs(std::format("  mutation loop: 6000 patterns, {} compiled, {} refused\n", compiled, refused).c_str(), stderr);
    CHECK(compiled > 1000);
}

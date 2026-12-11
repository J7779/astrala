// Differential tests against Python `re`: fixtures/regex_cases.json, policy_corpus.json and regex_problem.json were
// produced by gen_fixtures.py with the project's Python (positions there are code-point indices).
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "astrala/base/json.hpp"
#include "astrala/base/text.hpp"
#include "astrala/textlib/regex.hpp"
#include "test.hpp"

using namespace astrala::textlib;
using astrala::Json;

namespace {

Json load(std::string_view name) {
    std::ifstream in(std::string(ASTRALA_TEXTLIB_FIXTURES) + "/" + std::string(name), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    astrala::Json::ParseOptions po;
    auto j = Json::parse(ss.str(), po);
    if (!j) {
        std::fputs(std::format("cannot read fixture {}: {}\n", name, j.error().message).c_str(), stderr);
        return Json();
    }
    return std::move(*j);
}

std::size_t byte_of(std::string_view s, std::size_t chars) {
    std::size_t p = 0;
    for (std::size_t i = 0; i < chars && p < s.size(); ++i) {
        p += 1;
        while (p < s.size() && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) ++p;
    }
    return p;
}

// "[[s,e],...]" of a match in code points, or "null".
std::string show(std::string_view text, const std::optional<Match>& m) {
    if (!m) return "null";
    std::string out = "[";
    for (std::size_t g = 0; g <= m->groups(); ++g) {
        if (g) out += ",";
        if (!m->matched(g)) out += "[-1,-1]";
        else out += std::format("[{},{}]", char_offset(text, m->start(g)), char_offset(text, m->end(g)));
    }
    return out + "]";
}
std::string show(const Json& spans) {
    if (spans.is_null()) return "null";
    std::string out = "[";
    bool first = true;
    for (const auto& s : spans.items()) {
        if (!first) out += ",";
        first = false;
        out += std::format("[{},{}]", s[std::size_t{0}].int_or(-9), s[std::size_t{1}].int_or(-9));
    }
    return out + "]";
}

// Known divergence (documented in cpp/docs/status/textlib.md): _sre resets group marks on backtracking with its
// LASTMARK_SAVE/RESTORE scheme, which in a few patterns with a nullable repeat nested inside an alternation inside
// another repeat leaves a subgroup unset where the Pike VM keeps the empty capture (or the reverse). Group 0 (the
// match itself) agrees; only those subgroups differ. For these patterns only group 0 is compared.
constexpr std::string_view kKnownCaptureDivergence[] = {"((\\Bı?)*|(k{1,3}?))+"};

std::string group0(const std::string& spans) {   // "[[a,b],..." -> "[[a,b]]"
    if (spans == "null") return spans;
    return spans.substr(0, spans.find(']') + 1) + "]";
}

int mismatches = 0;
void mismatch(std::string_view what, const Json& c, std::string_view text, std::string_view got, std::string_view want) {
    ++mismatches;
    if (mismatches <= 25)
        std::fputs(std::format("  MISMATCH {} pattern={} flags={} text={} got={} want={}\n", what, Json(c["p"]).dump(),
                               c["f"].int_or(0), Json(std::string(text)).dump(), got, want).c_str(), stderr);
}

}   // namespace

TEST(regex_matches_python_on_fixture_corpus) {
    const Json cases = load("regex_cases.json");
    REQUIRE(cases.size() > 1000);
    mismatches = 0;
    std::size_t compared = 0;
    for (const auto& c : cases.items()) {
        RegexOptions opt;
        opt.flags = static_cast<unsigned>(c["f"].int_or(0));
        opt.allow_char_lookaround = c["look"].bool_or(false);
        if (std::getenv("TEXTLIB_TRACE")) std::fputs(std::format("TRACE {} {}\n", Json(c["p"]).dump(), c["f"].int_or(0)).c_str(), stderr);
        auto rx = Regex::compile(c["p"].str(), opt);
        if (c.contains("unsupported")) {
            if (rx || rx.error().code != "regex_unsupported") mismatch("unsupported", c, "", rx ? "compiled" : rx.error().message, "regex_unsupported");
            continue;
        }
        if (c.contains("err")) {
            if (rx) mismatch("error", c, "", "compiled", c["err"].str());
            else if (rx.error().message != c["err"].str()) mismatch("error-text", c, "", rx.error().message, c["err"].str());
            continue;
        }
        if (!rx) {
            mismatch("compile", c, "", rx.error().message, "ok");
            continue;
        }
        const auto& texts = c["t"].items();
        const auto& res = c["r"].items();
        for (std::size_t i = 0; i < texts.size(); ++i) {
            const std::string& t = texts[i].str();
            const Json& r = res[i];
            ++compared;
            auto s = rx->search(t);
            auto m = rx->match(t);
            auto f = rx->fullmatch(t);
            REQUIRE(s && m && f);
            const bool g0_only = std::ranges::find(kKnownCaptureDivergence, c["p"].str()) != std::end(kKnownCaptureDivergence);
            auto cmp = [&](std::string a) { return g0_only ? group0(a) : a; };
            if (cmp(show(t, *s)) != cmp(show(r["s"]))) mismatch("search", c, t, show(t, *s), show(r["s"]));
            if (cmp(show(t, *m)) != cmp(show(r["m"]))) mismatch("match", c, t, show(t, *m), show(r["m"]));
            if (cmp(show(t, *f)) != cmp(show(r["f"]))) mismatch("fullmatch", c, t, show(t, *f), show(r["f"]));
            if (r.contains("pos")) {
                const std::size_t n = astrala::text::utf8_length(t);
                auto ps = rx->search(t, byte_of(t, 1), byte_of(t, n - 1));
                REQUIRE(ps);
                if (show(t, *ps) != show(r["pos"])) mismatch("search(pos,endpos)", c, t, show(t, *ps), show(r["pos"]));
            }
            auto all = rx->find_all(t);
            REQUIRE(all);
            std::string got = "[", want = show(r["a"]);
            for (std::size_t k = 0; k < all->size() && k < 200; ++k)
                got += std::format("{}[{},{}]", k ? "," : "", char_offset(t, (*all)[k].start()), char_offset(t, (*all)[k].end()));
            got += "]";
            if (got != want) mismatch("finditer", c, t, got, want);
            if (g0_only) continue;
            auto sub = rx->sub(c["tmpl"].str(), t);
            if (!sub) mismatch("sub", c, t, sub.error().message, r["sub"].str());
            else if (*sub != r["sub"].str()) mismatch("sub", c, t, Json(*sub).dump(), r["sub"].dump());
            auto sp = rx->split(t);
            REQUIRE(sp);
            Json spj = Json::array();
            for (const auto& piece : *sp) spj.push_back(piece ? Json(*piece) : Json());
            if (spj.dump() != r["sp"].dump()) mismatch("split", c, t, spj.dump(), r["sp"].dump());
        }
    }
    std::fputs(std::format("  regex corpus: {} patterns, {} texts compared, {} mismatches\n", cases.size(), compared, mismatches).c_str(), stderr);
    CHECK_EQ(mismatches, 0);
}

TEST(regex_accepts_every_policy_pattern_and_agrees_on_paths) {
    const Json corpus = load("policy_corpus.json");
    const auto& paths = corpus["paths"].items();
    REQUIRE(paths.size() > 100);
    REQUIRE(corpus["patterns"].size() >= 50);
    std::size_t checked = 0;
    for (const auto& p : corpus["patterns"].items()) {
        auto rx = Regex::compile(p["p"].str());
        REQUIRE(rx);
        std::vector<std::int64_t> hits;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            auto r = rx->search(paths[i].str());
            REQUIRE(r);
            if (r->has_value()) hits.push_back(static_cast<std::int64_t>(i));
            ++checked;
        }
        std::vector<std::int64_t> want;
        for (const auto& h : p["hits"].items()) want.push_back(h.int_or(-1));
        if (hits != want) std::fputs(std::format("  POLICY MISMATCH {} {}\n", p["file"].str(), p["p"].str()).c_str(), stderr);
        CHECK(hits == want);
    }
    std::fputs(std::format("  policy corpus: {} patterns x {} paths = {} searches\n", corpus["patterns"].size(), paths.size(), checked).c_str(), stderr);
}

TEST(regex_problem_matches_studio) {
    const Json cases = load("regex_problem.json");
    REQUIRE(cases.size() > 50);
    int bad = 0;
    for (const auto& c : cases.items()) {
        const auto got = regex_problem(c["p"].str());
        const std::string g = got ? *got : "None";
        std::string w = c["problem"].is_null() ? "None" : c["problem"].str();
        // Python accepts these, this engine refuses them (documented); the texts differ by design.
        const bool ours = got && got->starts_with("This pattern uses a feature that is not supported") && w == "None";
        if (g != w && !ours) {
            ++bad;
            std::fputs(std::format("  regex_problem({}) = {} want {}\n", Json(c["p"]).dump(), g, w).c_str(), stderr);
        }
    }
    CHECK_EQ(bad, 0);
}

TEST(regex_patterns_python_cannot_finish_run_fast_here) {
    // Patterns where Python's backtracking took > 0.5 s on the fixture texts: here every call must be quick.
    const Json slow = load("regex_python_slow.json");
    for (const auto& c : slow.items()) {
        auto rx = Regex::compile(c["p"].str(), {static_cast<unsigned>(c["f"].int_or(0))});
        REQUIRE(rx);
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& t : c["t"].items()) {
            CHECK(rx->search(t.str()).has_value());
            CHECK(rx->find_all(t.str()).has_value());
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(ms < 2000);
    }
}

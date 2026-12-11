// difflib / fnmatch / glob / shlex against fixtures produced by Python 3.14 (gen_fixtures.py).
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>

#include "astrala/base/json.hpp"
#include "astrala/textlib/diff.hpp"
#include "astrala/textlib/glob.hpp"
#include "astrala/textlib/shlex.hpp"
#include "test.hpp"

using namespace astrala::textlib;
using astrala::Json;

namespace {

Json fixture(std::string_view name) {
    std::ifstream in(std::string(ASTRALA_TEXTLIB_FIXTURES) + "/" + std::string(name), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    auto j = Json::parse(ss.str());
    return j ? std::move(*j) : Json();
}

std::vector<std::string_view> views(const Json& arr) {
    std::vector<std::string_view> v;
    for (const auto& x : arr.items()) v.push_back(x.str());
    return v;
}

Json ops_json(const std::vector<Opcode>& ops) {
    Json out = Json::array();
    for (const auto& o : ops) {
        Json row = Json::array();
        row.push_back(std::string(diff_tag_name(o.tag)));
        for (const auto x : {o.i1, o.i2, o.j1, o.j2}) row.push_back(static_cast<long long>(x));
        out.push_back(std::move(row));
    }
    return out;
}

Json strings_json(const std::vector<std::string>& v) {
    Json out = Json::array();
    for (const auto& s : v) out.push_back(s);
    return out;
}

}   // namespace

TEST(diff_matches_difflib) {
    const Json fx = fixture("diff.json");
    REQUIRE(fx["pairs"].size() > 30);
    int bad = 0;
    for (const auto& c : fx["pairs"].items()) {
        const auto a = views(c["a"]);
        const auto b = views(c["b"]);
        const SequenceMatcher sm(a, b, false);
        if (!(ops_json(sm.opcodes()) == c["opcodes"])) ++bad, std::fputs("  opcodes differ\n", stderr);
        Json grouped = Json::array();
        for (const auto& g : sm.grouped_opcodes(3)) grouped.push_back(ops_json(g));
        if (!(grouped == c["grouped"])) ++bad, std::fputs("  grouped opcodes differ\n", stderr);
        if (!(ops_json(SequenceMatcher(a, b).opcodes()) == c["opcodes_autojunk"])) ++bad, std::fputs("  autojunk opcodes differ\n", stderr);
        if (!(strings_json(unified_diff(a, b, "a/f.py", "b/f.py", "", "", 3, "")) == c["unified"])) ++bad, std::fputs("  unified differs\n", stderr);
        if (!(strings_json(unified_diff(a, b, "x", "y", "d1", "d2", 1, "\n")) == c["unified_nl"])) ++bad, std::fputs("  unified (n=1) differs\n", stderr);
    }
    CHECK_EQ(bad, 0);
    for (const auto& c : fx["splitlines"].items()) {
        const std::string& t = c["t"].str();
        auto sv = [](const std::vector<std::string_view>& v) {
            Json o = Json::array();
            for (const auto x : v) o.push_back(std::string(x));
            return o;
        };
        CHECK(sv(split_lines(t)) == c["str"]);
        CHECK(sv(split_lines(t, true)) == c["str_keep"]);
        CHECK(sv(split_lines(t, true, true)) == c["bytes_keep"]);
    }
}

TEST(fnmatch_matches_python) {
    const Json fx = fixture("fnmatch.json");
    REQUIRE(fx.size() > 1000);
    int bad = 0;
    for (const auto& c : fx.items()) {
        const bool got = fnmatchcase(c[std::size_t{0}].str(), c[std::size_t{1}].str());
        if (got != c[std::size_t{2}].bool_or(false)) {
            ++bad;
            if (bad < 20) std::fputs(std::format("  fnmatchcase({}, {}) = {}\n", c[std::size_t{0}].dump(), c[std::size_t{1}].dump(), got).c_str(), stderr);
        }
    }
    CHECK_EQ(bad, 0);
    CHECK(fnmatch("README.md", "*.md"));
    CHECK(!FnPattern::compile(std::string(kGlobMaxPatternBytes + 1, '*')).has_value());
}

TEST(shlex_matches_python) {
    const Json fx = fixture("shlex.json");
    int bad = 0;
    for (const auto& c : fx["split"].items()) {
        auto r = shlex_split(c["s"].str(), c["comments"].bool_or(false));
        const bool ok = c.contains("ok") ? (r && strings_json(*r) == c["ok"]) : (!r && r.error().message == c["err"].str());
        if (!ok) {
            ++bad;
            if (bad < 20) std::fputs(std::format("  shlex.split({}) = {}\n", c["s"].dump(), r ? strings_json(*r).dump() : r.error().message).c_str(), stderr);
        }
    }
    CHECK_EQ(bad, 0);
    for (const auto& q : fx["quote"].items()) CHECK_EQ(shlex_quote(q[std::size_t{0}].str()), q[std::size_t{1}].str());
    const std::vector<std::string> words{"git", "commit", "-m", "it's done"};
    CHECK_EQ(shlex_join(words), std::string("git commit -m 'it'\"'\"'s done'"));
    CHECK(!shlex_split(std::string(kShlexMaxInputBytes + 1, 'a')).has_value());
}

TEST(glob_matches_pathlib) {
    namespace fs = std::filesystem;
    const Json fx = fixture("glob.json");
    const fs::path base = fs::path(ASTRALA_TEXTLIB_SCRATCH) / std::format("globtree-{}", getpid());
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base);
    for (const auto& e : fx["tree"].items()) {
        const fs::path p = base / e[std::size_t{0}].str();
        const std::string kind = e[std::size_t{1}].str();
        if (kind == "d") fs::create_directory(p);
        else if (kind == "f") std::ofstream(p) << "x";
        else fs::create_directory_symlink(kind.substr(2), p, ec);
    }
    // Windows: symlinks need Developer Mode or an administrator (Wine only pretends to make them); without the link the
    // cases whose answer goes through it are skipped, everything else is still checked.
    const bool have_link = fs::exists(fs::symlink_status(base / "link"));
    int skipped = 0;
    int bad = 0;
    for (const auto& c : fx["cases"].items()) {
        std::multiset<std::string> got;
        auto st = glob(base, c["p"].str(), [&](const fs::path& p) {
            got.insert(p.generic_string().substr(base.generic_string().size()));   // '/' on every system, as the fixture
            return true;
        });
        REQUIRE(st);
        std::multiset<std::string> want;
        for (const auto& w : c["r"].items()) want.insert(w.str());
        if (!have_link && std::ranges::any_of(want, [](const std::string& w) { return w.starts_with("/link"); })) {
            ++skipped;
            continue;
        }
        if (got != want) {
            ++bad;
            std::string g;
            for (const auto& x : got) g += "'" + x + "' ";
            std::fputs(std::format("  glob({}) = {}\n", c["p"].str(), g).c_str(), stderr);
        }
    }
    CHECK_EQ(bad, 0);
    if (skipped > 0) std::fputs(std::format("  skipped {} glob cases: symbolic links cannot be made here\n", skipped).c_str(), stderr);
#if !ASTRALA_WINDOWS
    CHECK(have_link);   // macOS and Linux always make them
#endif
    CHECK(!glob(base, "",[](const fs::path&) { return true; }).has_value());
    CHECK(!glob(base, "/etc/*", [](const fs::path&) { return true; }).has_value());
    int n = 0;
    CHECK(glob(base, "**", [&](const fs::path&) { return ++n < 3; }).has_value());
    CHECK_EQ(n, 3);
    fs::remove_all(base, ec);
}

#include <thread>

#include "astrala/textlib/regex.hpp"
#include "astrala/textlib/template.hpp"

TEST(shared_regex_and_templates_are_thread_safe) {
    // One compiled Regex / Templates used from several threads at once (run under -fsanitize=thread once).
    auto rx = Regex::compile("(?i)(?P<w>\\w+)@(\\w+)\\.com");
    REQUIRE(rx);
    auto tpl = Templates::from_sources({{"t.html", "{% for x in items %}<{{ x }}>{% endfor %}{{ d|tojson }}"}});
    REQUIRE(tpl);
    Json ctx = Json::object();
    ctx.set("items", Json(Json::Array{Json("a&b"), Json(1)}));
    ctx.set("d", Json::object({{"k", Json("<v>")}}));
    std::atomic<int> failures{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&] {
                for (int i = 0; i < 200; ++i) {
                    auto m = rx->search("mail Bob@Example.com now");
                    if (!m || !m->has_value() || (*m)->group("w") != std::optional<std::string_view>("Bob")) ++failures;
                    if (regex_problem("(a)+").value_or("") != "A repeated group ((\xE2\x80\xA6)+, (\xE2\x80\xA6)*, (\xE2\x80\xA6){n}) is not allowed in a topic pattern.") ++failures;
                    auto r = tpl->render("t.html", ctx);
                    if (!r || *r != "<a&amp;b><1>{\"k\": \"\\u003cv\\u003e\"}") ++failures;
                }
            });
        }
    }
    CHECK_EQ(failures.load(), 0);
}

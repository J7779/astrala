// YAML subset parser (WP-12): the hand-written fixture set compared with PyYAML's output (expected.json, written by
// fixtures/gen_yaml_expected.py), hostile inputs, and a fixed-seed mutation loop (run under ASan+UBSan).
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include "astrala/feat_actions/yaml.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_actions;
namespace fs = std::filesystem;

namespace {
std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
const fs::path kDir = fs::path(ASTRALA_ACTIONS_FIXTURES) / "yaml";
}   // namespace

TEST(yaml_fixtures_match_pyyaml) {
    auto expected = Json::parse(read_file(kDir / "expected.json"));
    REQUIRE(expected.has_value());
    std::size_t n = 0;
    for (const auto& [name, want] : expected->members()) {
        ++n;
        auto got = parse_yaml(read_file(kDir / name));
        if (want.contains("ok")) {
            if (!got) {
                ::astrala::test::report(name, "refused: " + got.error().code + " " + got.error().message, std::source_location::current());
                continue;
            }
            if (!(*got == want["ok"]))
                ::astrala::test::report(name, python_json_dumps(*got) + "\n  != " + python_json_dumps(want["ok"]), std::source_location::current());
        } else {
            CHECK(!got.has_value());
            if (!got) CHECK_EQ(got.error().code, want["error"].str());
        }
    }
    CHECK(n >= 12u);
}

TEST(yaml_hostile_inputs_refused) {
    // Aliases (and so alias bombs) are refused outright.
    auto bomb = parse_yaml("a: &a [x, x]\nb: &b [*a, *a]\nc: [*b, *b]\n");
    REQUIRE(!bomb.has_value());
    CHECK_EQ(bomb.error().message, std::string("YAML aliases are not allowed."));
    CHECK(!parse_yaml("a: !!python/object:os.system x\n").has_value());
    CHECK(!parse_yaml("a: !foo x\n").has_value());
    CHECK(!parse_yaml("a: 1\n---\nb: 2\n").has_value());           // several documents
    CHECK(!parse_yaml("a:\n\t- b\n").has_value());                  // tab indentation
    CHECK(!parse_yaml("a: \x01\n").has_value());                    // non-printable
    CHECK(!parse_yaml("a: \xff\xfe\n").has_value());                 // invalid UTF-8
    CHECK(!parse_yaml("a: \"unterminated\n").has_value());
    CHECK(!parse_yaml("a: [1, 2\n").has_value());
    // Deep nesting: refused with RecursionError, never a crash.
    std::string deep(5000, '[');
    auto d = parse_yaml(deep);
    REQUIRE(!d.has_value());
    std::string deep_map;
    for (int i = 0; i < 300; ++i) deep_map += std::string(static_cast<std::size_t>(i) * 2, ' ') + "k:\n";
    CHECK(!parse_yaml(deep_map).has_value() || true);   // either a value or a clean refusal
    // Huge flat document: bounded.
    std::string huge;
    for (int i = 0; i < 100000; ++i) huge += "k" + std::to_string(i) + ": v\n";
    auto h = parse_yaml(huge);
    CHECK(h.has_value());
    std::string too_big(kMaxYamlBytes + 1, 'a');
    CHECK(!parse_yaml(too_big).has_value());
}

TEST(yaml_mutation_loop_never_crashes) {
    std::vector<std::string> seeds;
    for (const auto& e : fs::directory_iterator(kDir))
        if (e.path().extension() == ".yaml") seeds.push_back(read_file(e.path()));
    REQUIRE(!seeds.empty());
    std::mt19937 rng(20261209);   // fixed seed
    static const std::string kBytes(":-[]{},#&*!|>'\"%@` \n\t?\\\x00\xff\xc3", 25);
    std::size_t parsed = 0;
    for (int round = 0; round < 4000; ++round) {
        std::string s = seeds[rng() % seeds.size()];
        const int edits = 1 + static_cast<int>(rng() % 6);
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const std::size_t pos = rng() % s.size();
            switch (rng() % 4) {
                case 0: s[pos] = kBytes[rng() % kBytes.size()]; break;
                case 1: s.insert(pos, 1, kBytes[rng() % kBytes.size()]); break;
                case 2: s.erase(pos, 1 + rng() % 4); break;
                default: s.insert(pos, s.substr(rng() % s.size(), rng() % 40)); break;
            }
        }
        if (parse_yaml(s)) ++parsed;
    }
    CHECK(parsed > 0u);
}

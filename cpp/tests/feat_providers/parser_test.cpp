// Ports tests/unit/test_parser.py (TagParser, parse_arguments) plus chunking, stop strings, hostile input and a
// fixed-seed mutation loop (run under ASan).
#include <random>

#include "astrala/feat_providers/parser.hpp"
#include "test.hpp"

using astrala::Json;
namespace app = astrala::app;
namespace fp = astrala::feat_providers;

namespace {

Json tools() {
    Json t = Json::array();
    t.push_back(Json::parse(R"({"type":"function","function":{"name":"grep","parameters":{"type":"object","properties":{"n":{"type":"integer"}}}}})").value());
    return t;
}

struct Out {
    std::string reasoning, text;
    std::vector<app::ProviderEvent> calls;
};

Out run(fp::TagParser& p, std::string_view text, std::size_t size) {
    std::vector<app::ProviderEvent> evs;
    for (std::size_t i = 0; i < text.size(); i += size) {
        auto e = p.feed(text.substr(i, size));
        evs.insert(evs.end(), e.begin(), e.end());
    }
    auto f = p.flush();
    evs.insert(evs.end(), f.begin(), f.end());
    Out o;
    for (const auto& e : evs) {
        if (e.kind == app::ProviderEvent::Kind::reasoning) o.reasoning += e.text;
        if (e.kind == app::ProviderEvent::Kind::text) o.text += e.text;
        if (e.kind == app::ProviderEvent::Kind::tool_call) o.calls.push_back(e);
    }
    return o;
}

}   // namespace

TEST(parser_tag_parser_survives_any_chunking) {
    const std::string text = R"(<think>step one</think>Answer <tool_call>{"name": "grep", "arguments": {"pattern": "x"}}</tool_call> tail)";
    for (std::size_t size : {1UZ, 2UZ, 3UZ, 5UZ, 7UZ, 11UZ, 1000UZ}) {
        fp::TagParser p(tools());
        const Out o = run(p, text, size);
        CHECK_EQ(o.reasoning, std::string("step one"));
        CHECK_EQ(o.text, std::string("Answer  tail"));
        REQUIRE(o.calls.size() == 1);
        CHECK_EQ(o.calls[0].call_name, std::string("grep"));
        CHECK(o.calls[0].arguments == Json::object({{"pattern", "x"}}));
        CHECK(o.calls[0].call_id.starts_with("call_"));
        CHECK_EQ(p.tool_calls(), 1U);
    }
}

TEST(parser_starts_in_think_and_xml_function_calls) {
    fp::TagParser p(tools(), true);
    auto evs = p.feed("thinking...</think>done");
    auto f = p.flush();
    evs.insert(evs.end(), f.begin(), f.end());
    REQUIRE(evs.size() == 2);
    CHECK(evs[0].kind == app::ProviderEvent::Kind::reasoning);
    CHECK(evs[1].kind == app::ProviderEvent::Kind::text);
    for (std::size_t size : {1UZ, 4UZ, 1000UZ}) {
        fp::TagParser x(tools());
        const Out o = run(x, "<tool_call>\n<function=grep>\n<parameter=n>\n5\n</parameter>\n</function>\n</tool_call>", size);
        REQUIRE(o.calls.size() == 1);
        CHECK(o.calls[0].arguments == Json::object({{"n", 5}}));
    }
}

TEST(parser_parse_arguments) {
    CHECK(app::parse_arguments(Json(R"({"a": 1})")) == Json::object({{"a", 1}}));
    CHECK(app::parse_arguments(Json::object({{"a", 1}})) == Json::object({{"a", 1}}));
    CHECK(app::parse_arguments(Json("")) == Json::object());
    CHECK(app::parse_arguments(Json(R"("{\"a\": 2}")")) == Json::object({{"a", 2}}));
    CHECK(app::parse_arguments(Json("{broken")).contains("_raw"));
}

TEST(parser_stop_cutter_across_chunks) {
    fp::StopCutter c({"</end>", "STOP"});
    std::string out;
    for (const char* piece : {"hello </e", "nd> more"}) out += c.feed(piece);
    out += c.flush();
    CHECK_EQ(out, std::string("hello "));
    CHECK(c.hit());
    fp::StopCutter d({"STOP"});
    std::string o2 = d.feed("no ST");
    o2 += d.feed("OPPER");   // "STOPPER" contains STOP
    CHECK_EQ(o2 + d.flush(), std::string("no "));
    fp::StopCutter e({"zz"});
    std::string o3 = e.feed("abc z");
    o3 += e.flush();
    CHECK_EQ(o3, std::string("abc z"));
    CHECK(!e.hit());
}

TEST(parser_hostile_unclosed_and_huge_tags_are_bounded) {
    fp::TagParser p(tools());
    std::string big = "<tool_call>";
    big += std::string(fp::kMaxTagBuffer + 1024, 'x');
    const Out o = run(p, big, 64 * 1024);
    CHECK(o.calls.empty());
    CHECK(o.text.size() + o.reasoning.size() >= fp::kMaxTagBuffer);
    fp::TagParser q(tools());
    const Out o2 = run(q, "<think>never closed", 3);
    CHECK_EQ(o2.reasoning, std::string("never closed"));
    fp::TagParser r(tools());
    const Out o3 = run(r, R"(<tool_call>{"name": "nope", "arguments": 5}</tool_call>)", 2);
    CHECK(o3.calls.size() <= 1U);
    for (const auto& c : o3.calls) CHECK(c.arguments.is_object());
}

TEST(parser_mutation_loop) {
    const std::string seed = R"(<think>a</think>b<tool_call>{"name": "grep", "arguments": {"n": 1}}</tool_call><tool_call><function=grep><parameter=n>2</parameter></function></tool_call>c)";
    std::mt19937_64 rng(0x5EED0405);
    constexpr int kIterations = 20000;
    for (int i = 0; i < kIterations; ++i) {
        std::string s = seed;
        const int edits = 1 + static_cast<int>(rng() % 6);
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 3) {
            case 0: s[at] = static_cast<char>(rng()); break;
            case 1: s.erase(at, 1 + rng() % 8); break;
            default: s.insert(at, seed.substr(rng() % seed.size(), 1 + rng() % 12)); break;
            }
        }
        fp::TagParser p(tools(), (rng() & 1U) != 0);
        const Out o = run(p, s, 1 + rng() % 9);
        for (const auto& c : o.calls) CHECK(c.arguments.is_object());
    }
}

// The private copies in src/feat_agent/util.cpp (parse_arguments, new_call_id, GenerationStats::to_json, the provider
// part of a model id) against feat_providers' definitions of the app/provider.hpp functions, on one fixture, so they
// cannot drift until the lead moves them to the core. Compiled only when feat_providers is in the build.
#include <regex>

#include "astrala/app/provider.hpp"
#include "../../src/feat_agent/internal.hpp"
#include "test.hpp"

using namespace astrala;

#if defined(ASTRALA_HAVE_PROVIDERS)
TEST(private_copies_match_feat_providers) {
    const Json fixture = Json::parse(R"([
        {"path": "."}, {}, null, "", "  ", 0, 1, true, false, [], [1, 2], "{\"a\": 1}", "{\"a\": ", "not json",
        "\"{\\\"b\\\": 2}\"", "\"plain text\"", "[1, 2]", "42", "null", "true", "{\"nested\": {\"x\": [1, {\"y\": null}]}}",
        "éè", "{\"k\": \" \"}", 3.5, {"a": {"b": [null]}}
    ])").value();
    for (const auto& raw : fixture.items()) {
        const Json mine = feat_agent::detail::parse_arguments(raw);
        const Json theirs = app::parse_arguments(raw);
        if (mine.dump() != theirs.dump()) std::fprintf(stderr, "parse_arguments(%s): %s vs %s\n", raw.dump().c_str(), mine.dump().c_str(), theirs.dump().c_str());
        CHECK_EQ(mine.dump(), theirs.dump());
    }
    const std::regex id_shape("call_[0-9a-f]{12}");
    for (int i = 0; i < 20; ++i) {
        const std::string a = feat_agent::detail::new_call_id(), b = app::new_call_id();
        CHECK(std::regex_match(a, id_shape));
        CHECK_EQ(a.size(), b.size());
        CHECK_EQ(a.substr(0, 5), b.substr(0, 5));
    }
    std::vector<app::GenerationStats> stats(4);
    stats[1].prompt_tokens = 12;
    stats[1].output_tokens = 3;
    stats[1].tps = 41.25;
    stats[1].finish_reason = "stop";
    stats[2].cached_tokens = 0;
    stats[2].ttft = 0.5;
    stats[2].elapsed = 2.0;
    stats[2].prompt_tps = 1000.0;
    stats[2].cancelled = true;
    stats[3].finish_reason = "tool_calls";
    stats[3].output_tokens = 0;
    for (const auto& s : stats) CHECK_EQ(feat_agent::detail::stats_json(s).dump(), s.to_json().dump());
    for (std::string_view id : {"fake::m", "ollama::llama3:8b", "lmstudio::a::b", "x::", "mlx::org/model"}) {
        auto parsed = app::parse_model_id(id);
        REQUIRE(parsed.has_value());
        CHECK_EQ(feat_agent::detail::provider_of(id), parsed->provider);
    }
}
#endif

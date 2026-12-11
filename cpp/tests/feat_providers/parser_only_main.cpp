// test_feat_providers_parser: the parser tests linked against astrala_feat_providers_parser ALONE (no HTTP providers,
// no netclient from this package), proving what feat_agent / feat_helpers can use: TagParser, StopCutter and the
// provider.hpp free functions (new_call_id, parse_model_id, format_model_id, parse_arguments, GenerationStats /
// ProviderEvent::to_json).
#include "astrala/app/provider.hpp"
#include "test.hpp"

TEST(parser_lib_provides_the_contract_free_functions) {
    using astrala::Json;
    namespace app = astrala::app;
    const std::string id = app::new_call_id();
    CHECK(id.starts_with("call_"));
    CHECK_EQ(id.size(), 17U);
    auto m = app::parse_model_id("ollama::qwen3:8b");
    REQUIRE(m.has_value());
    CHECK_EQ(app::format_model_id(*m), std::string("ollama::qwen3:8b"));
    CHECK(!app::parse_model_id("nocolons").has_value());
    CHECK(app::parse_arguments(Json(R"({"a": 1})")) == Json::object({{"a", 1}}));
    app::GenerationStats st;
    st.prompt_tokens = 3;
    CHECK(st.to_json()["finish_reason"].is_null());
}

ASTRALA_TEST_MAIN

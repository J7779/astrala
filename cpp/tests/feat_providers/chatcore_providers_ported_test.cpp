// Port of tests/unit/test_chatcore_providers.py (astrala/providers/openai_compat.py build_payload / _reduced /
// ollama_payload / request_features, astrala/parser.py StopCutter) onto astrala::feat_providers. Builder port-u2.
#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/feat_providers/parser.hpp"
#include "test.hpp"

using astrala::Json;
namespace fp = astrala::feat_providers;

namespace {

Json J(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

Json msgs() { return J(R"([{"role":"user","content":"hi"},{"role":"assistant","content":"Sure:"}])"); }
Json rf() { return J(R"({"type":"json_schema","json_schema":{"name":"p","schema":{"type":"object"}}})"); }

std::set<std::string> features(std::string_view kind) {
    fp::OpenAICompatProvider::Options o;
    o.id = "x";
    o.kind = std::string(kind);
    o.label = "X";
    o.base_url = "http://x";
    const fp::OpenAICompatProvider p(std::move(o));
    return p.request_features("m");
}

}   // namespace

TEST(chatcore_openai_compatible_shapes) {
    Json p = fp::build_payload("lmstudio", "m", msgs(), Json(),
                               J(R"({"seed":3,"stop":["x"],"response_format":{"type":"json_object"}})"));
    CHECK(p["seed"] == Json(3));
    CHECK(p["stop"] == J(R"(["x"])"));
    CHECK(p["response_format"]["type"] == Json("json_schema"));
    Json params = Json::object({{"response_format", rf()}, {"grammar", "root ::= x"}});
    p = fp::build_payload("custom", "m", msgs(), Json(), params);
    CHECK(p["response_format"] == rf());
    CHECK(!p.contains("grammar"));
    params = Json::object({{"seed", 1}, {"stop", J(R"(["s"])")}, {"response_format", rf()}});
    const Json kept = fp::reduced_payload(fp::build_payload("custom", "m", msgs(), Json(), params));
    CHECK(kept["seed"] == Json(1));
    CHECK(kept["stop"] == J(R"(["s"])"));
    CHECK(kept["response_format"] == rf());
}

TEST(chatcore_llamacpp_shapes) {
    Json params = Json::object({{"seed", 9}, {"stop", J(R"(["a"])")}, {"response_format", rf()}, {"grammar", "root ::= x"}});
    Json p = fp::build_payload("llamacpp", "m", msgs(), Json(), params);
    CHECK(p["seed"] == Json(9));
    CHECK(p["stop"] == J(R"(["a"])"));
    CHECK(p["grammar"] == Json("root ::= x"));
    CHECK(!p.contains("response_format"));
    params = Json::object({{"response_format", rf()}, {"continue_final", true}, {"reasoning", "high"}});
    p = fp::build_payload("llamacpp", "m", msgs(), Json(), params);
    CHECK(p["response_format"] == rf());
    CHECK(p["chat_template_kwargs"]["enable_thinking"] == Json(false));
    CHECK(!p.contains("reasoning_effort"));
    params = Json::object({{"reasoning_plan", J(R"({"send":true,"enable_thinking":true})")}, {"continue_final", true}});
    p = fp::build_payload("llamacpp", "m", msgs(), Json(), params);
    CHECK(p["chat_template_kwargs"]["enable_thinking"] == Json(false));
}

TEST(chatcore_ollama_native_shape) {
    Json params = Json::object({{"seed", 4}, {"stop", J(R"(["q"])")}, {"response_format", rf()}});
    Json p = fp::ollama_payload("m", msgs(), Json(), params);
    CHECK(p["options"]["seed"] == Json(4));
    CHECK(p["options"]["stop"] == J(R"(["q"])"));
    CHECK(p["format"] == J(R"({"type":"object"})"));
    CHECK(fp::ollama_payload("m", msgs(), Json(), J(R"({"response_format":{"type":"json_object"}})"))["format"] == Json("json"));
    params = Json::object({{"reasoning_plan", J(R"({"send":true,"enable_thinking":true})")}, {"continue_final", true}});
    p = fp::ollama_payload("m", msgs(), Json(), params);
    CHECK(p["think"] == Json(false));
    REQUIRE(p["messages"].is_array() && p["messages"].size() == 2U);
    CHECK(p["messages"][1] == J(R"({"role":"assistant","content":"Sure:"})"));
}

TEST(chatcore_declared_features) {
    CHECK(features("ollama").contains("prefill"));
    const auto lm = features("lmstudio");
    CHECK(!lm.contains("prefill"));
    CHECK(!lm.contains("grammar"));
    CHECK(lm.contains("seed") && lm.contains("stop") && lm.contains("json_schema"));
}

TEST(chatcore_stop_cutter) {
    fp::StopCutter c({"</end>", "##"});
    std::string out = c.feed("abc</e");
    out += c.feed("nd>tail");
    CHECK_EQ(out, std::string("abc"));
    CHECK(c.hit());
    CHECK_EQ(c.feed("more"), std::string());
    CHECK_EQ(c.flush(), std::string());
    fp::StopCutter d({"##"});
    CHECK_EQ(d.feed("a#"), std::string("a"));
    CHECK_EQ(d.feed("b"), std::string("#b"));
    CHECK_EQ(d.flush(), std::string());
    fp::StopCutter e({"xyz"});
    CHECK_EQ(e.feed("ax"), std::string("a"));
    CHECK_EQ(e.flush(), std::string("x"));
}

// tests/unit/test_audioin.py test_openai_part_refuses_paths_outside_media: the parts of it that
// audio_part_shapes_and_refusals (stream_test.cpp) does not repeat.
TEST(audioin_openai_part_refuses_non_audio_data_urls) {
    CHECK(fp::audio_part("data:audio/wav;base64,UklGRg==", "").value()["input_audio"]["format"] == Json("wav"));
    CHECK(!fp::audio_part("data:text/html;base64,PGh0bWw+", ""));
    Json audio = Json::array();
    audio.push_back("/tmp/x.wav");   // outside any media root
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", "x"}, {"audio", audio}}));
    const Json out = fp::to_openai_messages(msgs, true, false, "");
    CHECK(out[0]["content"] == J(R"([{"type":"text","text":"x"}])"));
}

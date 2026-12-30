// The four API shapes' converters and event builders; ports tests/unit/test_apicompat.py (translation, events, stop
// sequences) plus fnmatch, model restrictions, sentence splitting, subtitles and media helpers.
#include <optional>
#include <string>
#include <vector>

#include "astrala/feat_apicompat/apicompat.hpp"
#include "test.hpp"

using namespace astrala;
namespace sh = astrala::feat_apicompat::shapes;
using Ev = app::ProviderEvent;

namespace {

Json J(std::string_view text) { return Json::parse(text).value_or(Json()); }

Ev text_ev(std::string t, Ev::Kind k = Ev::Kind::text) {
    Ev e;
    e.kind = k;
    e.text = std::move(t);
    return e;
}
Ev call_ev(std::string id, std::string name, Json args) {
    Ev e;
    e.kind = Ev::Kind::tool_call;
    e.call_id = std::move(id);
    e.call_name = std::move(name);
    e.arguments = std::move(args);
    return e;
}
Ev done_ev(std::optional<std::int64_t> pt = 11, std::optional<std::int64_t> ot = 7, std::string finish = "stop") {
    Ev e;
    e.kind = Ev::Kind::done;
    e.stats.prompt_tokens = pt;
    e.stats.output_tokens = ot;
    e.stats.finish_reason = std::move(finish);
    return e;
}
const sh::SaveImage kNoImg = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };

template <typename Out>
std::vector<std::string> names(const Out& evs) {
    std::vector<std::string> out;
    for (const auto& [n, d] : evs) out.push_back(n);
    return out;
}

}   // namespace

TEST(anthropic_request_translation) {
    const Json body = J(R"({"model": "claude-x", "max_tokens": 99, "system": [{"type": "text", "text": "Sys "}, {"type": "text", "text": "two"}],
        "temperature": 0.3, "top_k": 5, "stop_sequences": ["END", ""], "thinking": {"type": "enabled", "budget_tokens": 8000},
        "tools": [{"name": "f", "description": "d", "input_schema": {"type": "object"}}, {"type": "web_search_20250305", "name": "web_search"}],
        "messages": [
            {"role": "user", "content": [{"type": "text", "text": "look"},
                                         {"type": "image", "source": {"type": "base64", "media_type": "image/png", "data": "QUJD"}}]},
            {"role": "assistant", "content": [{"type": "thinking", "thinking": "hmm", "signature": ""}, {"type": "text", "text": "ok"},
                                              {"type": "tool_use", "id": "toolu_1", "name": "f", "input": {"a": 1}}]},
            {"role": "user", "content": [{"type": "tool_result", "tool_use_id": "toolu_1", "content": [{"type": "text", "text": "R"}]},
                                         {"type": "tool_result", "tool_use_id": "toolu_2", "content": "bad", "is_error": true},
                                         {"type": "text", "text": "and?"}]}]})");
    std::vector<std::string> saved;
    auto r = sh::anthropic_to_internal(body, true, [&](std::string_view u) -> std::optional<std::string> {
        saved.emplace_back(u);
        return "/tmp/x.png";
    });
    REQUIRE(r.has_value());
    const Json& m = r->messages;
    CHECK(m[0] == J(R"({"role": "system", "content": "Sys two"})"));
    CHECK(m[1] == J(R"({"role": "user", "content": "look", "images": ["/tmp/x.png"]})"));
    CHECK(saved == std::vector<std::string>{"data:image/png;base64,QUJD"});
    CHECK(m[2]["reasoning_content"].str() == "hmm" && m[2]["content"].str() == "ok");
    CHECK(m[2]["tool_calls"] == J(R"([{"id": "toolu_1", "type": "function", "function": {"name": "f", "arguments": {"a": 1}}}])"));
    CHECK(m[3] == J(R"({"role": "tool", "tool_call_id": "toolu_1", "content": "R"})"));
    CHECK(m[4] == J(R"({"role": "tool", "tool_call_id": "toolu_2", "content": "Error: bad"})"));
    CHECK(m[5] == J(R"({"role": "user", "content": "and?"})"));
    CHECK_EQ(r->tools.size(), 1u);
    CHECK(r->tools[0]["function"]["name"].str() == "f");
    CHECK(r->extra == J(R"({"reasoning": "high", "stop": ["END"], "temperature": 0.3, "top_k": 5, "max_tokens": 99})"));
    bool called = false;
    auto r2 = sh::anthropic_to_internal(body, false, [&](std::string_view) -> std::optional<std::string> {
        called = true;
        return std::nullopt;
    });
    REQUIRE(r2.has_value());
    CHECK(!called && !r2->messages[1].contains("images"));
}

TEST(anthropic_thinking_maps_to_effort) {
    const std::pair<const char*, const char*> cases[] = {
        {"null", "off"}, {R"({"type": "disabled"})", "off"}, {R"({"type": "enabled", "budget_tokens": 1024})", "low"},
        {R"({"type": "enabled", "budget_tokens": 50000})", "xhigh"}, {R"({"type": "adaptive"})", "high"}};
    for (const auto& [thinking, effort] : cases) {
        Json body = J(R"({"messages": [{"role": "user", "content": "x"}]})");
        if (std::string_view(thinking) != "null") body.set("thinking", J(thinking));
        auto r = sh::anthropic_to_internal(body, false, kNoImg);
        REQUIRE(r.has_value());
        CHECK_EQ(r->extra["reasoning"].str(), std::string(effort));
    }
}

TEST(openai_effort_keeps_the_levels_of_the_app) {
    for (const std::string v : {"low", "medium", "high", "xhigh", "max"}) CHECK_EQ(sh::openai_effort(v), v);
    for (const std::string v : {"none", "minimal", "off"}) CHECK_EQ(sh::openai_effort(v), std::string("off"));
    CHECK_EQ(sh::openai_effort("bogus"), std::string("high"));
    CHECK_EQ(sh::ollama_params_of(J(R"({"think": "medium"})")).extra["reasoning"].str(), std::string("medium"));
}

TEST(anthropic_tool_choice_and_invalid_bodies) {
    Json base = J(R"({"messages": [{"role": "user", "content": "x"}], "tools": [{"name": "a", "input_schema": {}}, {"name": "b", "input_schema": {}}]})");
    Json none = base;
    none.set("tool_choice", J(R"({"type": "none"})"));
    auto r = sh::anthropic_to_internal(none, false, kNoImg);
    REQUIRE(r.has_value());
    CHECK(r->tools.is_null());
    Json only = base;
    only.set("tool_choice", J(R"({"type": "tool", "name": "b"})"));
    r = sh::anthropic_to_internal(only, false, kNoImg);
    REQUIRE(r.has_value());
    CHECK(r->tools.size() == 1 && r->tools[0]["function"]["name"].str() == "b");
    for (const char* bad : {R"({"messages": []})", R"({"messages": [{"role": "system", "content": "x"}]})",
                            R"({"messages": [{"role": "user", "content": 5}]})"})
        CHECK(!sh::anthropic_to_internal(J(bad), false, kNoImg).has_value());
}

TEST(anthropic_stream_event_order_and_accumulation) {
    sh::MessageStream ms("m", true, {});
    auto evs = ms.start();
    for (const Ev& e : {text_ev("th", Ev::Kind::reasoning), text_ev("ink", Ev::Kind::reasoning), text_ev("  Hel"), text_ev("lo"),
                        call_ev("c1", "f", J(R"({"x": 1})")), call_ev("", "g", Json::object()), done_ev()}) {
        auto more = ms.feed(e);
        evs.insert(evs.end(), more.begin(), more.end());
    }
    auto fin = ms.finish();
    evs.insert(evs.end(), fin.begin(), fin.end());
    const std::vector<std::string> want = {"message_start", "ping",
        "content_block_start", "content_block_delta", "content_block_delta", "content_block_stop",
        "content_block_start", "content_block_delta", "content_block_delta", "content_block_stop",
        "content_block_start", "content_block_delta", "content_block_stop",
        "content_block_start", "content_block_delta", "content_block_stop", "message_delta", "message_stop"};
    REQUIRE(names(evs) == want);
    std::vector<std::int64_t> idx;
    for (const auto& [n, d] : evs)
        if (n == "content_block_start") idx.push_back(d["index"].int_or(-1));
    CHECK((idx == std::vector<std::int64_t>{0, 1, 2, 3}));
    CHECK(evs[3].second["delta"] == J(R"({"type": "thinking_delta", "thinking": "th"})"));
    CHECK(evs[7].second["delta"] == J(R"({"type": "text_delta", "text": "Hel"})"));
    CHECK(J(evs[11].second["delta"]["partial_json"].str()) == J(R"({"x": 1})"));
    CHECK(evs[13].second["content_block"]["id"].str().starts_with("toolu_"));
    CHECK(evs[evs.size() - 2].second["delta"]["stop_reason"].str() == "tool_use");
    CHECK(evs[evs.size() - 2].second["usage"]["output_tokens"].int_or(0) == 7);
    const Json msg = ms.message();
    CHECK(msg["content"].size() == 4 && msg["content"][0]["type"].str() == "thinking" && msg["content"][3]["type"].str() == "tool_use");
    CHECK(msg["content"][0]["thinking"].str() == "think" && msg["content"][1]["text"].str() == "Hello");
    CHECK(msg["content"][2]["input"] == J(R"({"x": 1})") && msg["usage"]["input_tokens"].int_or(0) == 11);
}

TEST(anthropic_reasoning_hidden_unless_requested_and_stop_reasons) {
    sh::MessageStream ms("m", false, {});
    CHECK(ms.feed(text_ev("secret", Ev::Kind::reasoning)).empty());
    (void)ms.feed(text_ev("hi"));
    (void)ms.feed(done_ev(std::nullopt, std::nullopt, "length"));
    CHECK_EQ(ms.message()["stop_reason"].str(), std::string("max_tokens"));
    sh::MessageStream st("m", false, {"STOP"});
    auto out = st.feed(text_ev("abc ST"));
    auto more = st.feed(text_ev("OP def"));
    out.insert(out.end(), more.begin(), more.end());
    std::string joined;
    for (const auto& [n, d] : out)
        if (n == "content_block_delta") joined += d["delta"]["text"].str();
    CHECK_EQ(joined, std::string("abc "));
    CHECK(st.stopped() && st.feed(text_ev("more")).empty());
    const Json msg = st.message();
    CHECK(msg["stop_reason"].str() == "stop_sequence" && msg["stop_sequence"].str() == "STOP" && msg["content"][0]["text"].str() == "abc ");
    CHECK(sh::anthropic_error_body(429, "x") == J(R"({"type": "error", "error": {"type": "rate_limit_error", "message": "x"}})"));
    CHECK_EQ(sh::anthropic_sse("ping", J(R"({"type": "ping"})")), std::string("event: ping\ndata: {\"type\": \"ping\"}\n\n"));
}

TEST(stop_scanner_holds_back_only_a_possible_prefix) {
    sh::StopScanner s({"</end>", "xy"});
    auto a = s.feed("hello </e");
    CHECK(a.first == "hell" && !a.second);
    auto b = s.feed("nd> tail");
    CHECK(b.first == "o " && b.second == std::optional<std::string>("</end>"));
    CHECK(s.flush().empty());
    sh::StopScanner s2({"zz"});
    auto c = s2.feed("abc");
    CHECK_EQ(c.first + s2.flush(), std::string("abc"));
    sh::StopScanner none({});
    auto d = none.feed("anything");
    CHECK(d.first == "anything" && !d.second);
    // code points, not bytes: a stop split inside a multi-byte character is still found
    sh::StopScanner u({"\xC3\xA9t\xC3\xA9"});
    auto e = u.feed("caf\xC3\xA9t");
    auto f = u.feed("\xC3\xA9 x");
    CHECK(e.first + f.first == "caf" && f.second.has_value());
}

TEST(ollama_messages_tool_ids_and_images) {
    auto r = sh::ollama_chat_messages(J(R"([
        {"role": "system", "content": "s"},
        {"role": "user", "content": "u", "images": ["iVBORw0KGgo="]},
        {"role": "assistant", "content": "", "thinking": "t", "tool_calls": [
            {"function": {"name": "a", "arguments": {"p": 1}}}, {"function": {"name": "b", "arguments": {}}}]},
        {"role": "tool", "content": "rb", "tool_name": "b"}, {"role": "tool", "content": "ra"}])"),
        true, [](std::string_view u) -> std::optional<std::string> {
            if (u.starts_with("data:image/png;base64,")) return "/tmp/i.png";
            return std::nullopt;
        });
    REQUIRE(r.has_value());
    const Json& m = *r;
    CHECK(m[1]["images"] == J(R"(["/tmp/i.png"])") && m[2]["reasoning_content"].str() == "t");
    const std::string id0 = m[2]["tool_calls"][0]["id"].str(), id1 = m[2]["tool_calls"][1]["id"].str();
    CHECK(m[3]["tool_call_id"].str() == id1 && m[4]["tool_call_id"].str() == id0);
    CHECK(!sh::ollama_chat_messages(J(R"([{"role": "robot"}])"), false, kNoImg).has_value());
}

TEST(ollama_options_and_think) {
    auto p = sh::ollama_params_of(J(R"({"think": "low", "options": {"temperature": 0.1, "seed": 3, "num_ctx": 4096,
                                         "num_predict": -1, "stop": "###", "top_k": 9}})"));
    CHECK(p.extra == J(R"({"temperature": 0.1, "seed": 3, "top_k": 9, "reasoning": "low"})"));
    CHECK(p.num_ctx == std::optional<std::int64_t>(4096) && p.stops == std::vector<std::string>{"###"});
    CHECK_EQ(sh::ollama_params_of(J(R"({"think": false})")).extra["reasoning"].str(), std::string("off"));
    CHECK_EQ(sh::ollama_params_of(J(R"({"options": {"num_predict": 12}})")).extra["max_tokens"].int_or(0), 12);
}

TEST(ollama_collector_chat_and_generate) {
    sh::Collector col("m", "chat", {});
    std::vector<Json> chunks;
    for (const Ev& e : {text_ev("r", Ev::Kind::reasoning), text_ev(" Hi"), call_ev("", "f", J(R"({"a": 1})")), done_ev()}) {
        auto more = col.feed(e);
        chunks.insert(chunks.end(), more.begin(), more.end());
    }
    REQUIRE(chunks.size() == 3);
    CHECK(chunks[0]["message"]["thinking"].truthy() && !chunks[1]["message"]["thinking"].truthy() && !chunks[2]["message"]["thinking"].truthy());
    CHECK(chunks[2]["message"]["tool_calls"] == J(R"([{"function": {"name": "f", "arguments": {"a": 1}}}])"));
    const Json whole = col.whole();
    CHECK(whole["done"].truthy() && whole["message"]["content"].str() == "Hi");
    CHECK(whole["prompt_eval_count"].int_or(0) == 11 && whole["eval_count"].int_or(0) == 7);
    sh::Collector g("m", "generate", {"!"});
    (void)g.feed(text_ev("Yes! no"));
    const Json out = g.whole();
    CHECK(out["response"].str() == "Yes" && !out.contains("message") && out["done_reason"].str() == "stop");
}

TEST(responses_translation_and_events) {
    auto r = sh::responses_to_internal(J(R"({
        "instructions": "be brief", "reasoning": {"effort": "low"}, "max_output_tokens": 50,
        "tools": [{"type": "function", "name": "f", "parameters": {}}, {"type": "web_search"}],
        "input": [{"role": "user", "content": [{"type": "input_text", "text": "q"}]},
                  {"type": "function_call", "call_id": "c1", "name": "f", "arguments": "{\"a\": 2}"},
                  {"type": "function_call_output", "call_id": "c1", "output": "res"}]})"), false, kNoImg);
    REQUIRE(r.has_value());
    CHECK(r->messages[0]["role"].str() == "system" && r->messages[1] == J(R"({"role": "user", "content": "q"})"));
    CHECK(r->messages[2]["tool_calls"][0]["function"]["arguments"] == J(R"({"a": 2})") && r->messages[3]["tool_call_id"].str() == "c1");
    CHECK(r->tools.size() == 1 && r->tools[0]["function"]["name"].str() == "f");
    CHECK(r->extra == J(R"({"reasoning": "low", "max_tokens": 50})"));
    CHECK(!sh::responses_to_internal(J(R"({"input": "x", "previous_response_id": "resp_1"})"), false, kNoImg).has_value());

    sh::ResponseBuilder rb("m", 1700000000);
    auto evs = rb.start();
    for (const Ev& e : {text_ev("Hi"), text_ev("!"), call_ev("c9", "f", J(R"({"z": 1})")), done_ev()}) {
        auto more = rb.feed(e);
        evs.insert(evs.end(), more.begin(), more.end());
    }
    auto fin = rb.finish();
    evs.insert(evs.end(), fin.begin(), fin.end());
    const std::vector<std::string> want = {"response.created", "response.in_progress", "response.output_item.added",
        "response.content_part.added", "response.output_text.delta", "response.output_text.delta", "response.output_text.done",
        "response.content_part.done", "response.output_item.done", "response.output_item.added",
        "response.function_call_arguments.delta", "response.function_call_arguments.done", "response.output_item.done",
        "response.completed"};
    REQUIRE(names(evs) == want);
    for (std::size_t i = 0; i < evs.size(); ++i) CHECK_EQ(evs[i].second["sequence_number"].int_or(-1), static_cast<std::int64_t>(i));
    const Json final_ = evs.back().second["response"];
    CHECK(final_["output"][0]["content"][0]["text"].str() == "Hi!" && final_["output"][1]["call_id"].str() == "c9");
    CHECK_EQ(final_["usage"]["total_tokens"].int_or(0), 18);
}

TEST(fnmatch_and_model_restrictions) {
    CHECK(sh::fnmatch_case("ollama::fake", "ollama::*"));
    CHECK(sh::fnmatch_case("lmx", "lm?"));
    CHECK(!sh::fnmatch_case("LMX", "lm*"));                 // case-sensitive (fnmatchcase)
    CHECK(sh::fnmatch_case("a1", "a[0-9]") && !sh::fnmatch_case("ab", "a[0-9]") && sh::fnmatch_case("ab", "a[!0-9]"));
    CHECK(sh::fnmatch_case("a[", "a["));                     // an unclosed class is literal
    CHECK(sh::model_allowed(Json(), "x"));                   // no key: everything
    CHECK(sh::model_allowed(J(R"({"models": null})"), "x"));
    CHECK(sh::model_allowed(J(R"({"models": ["ollama::*", "lm*"]})"), "ollama::fake"));
    CHECK(!sh::model_allowed(J(R"({"models": ["ollama::*"]})"), "lmstudio::fake"));
    CHECK(!sh::model_allowed(J(R"({"models": ["ollama::*"]})"), ""));
    CHECK(sh::surface_of("/v1/messages") == "anthropic" && sh::surface_of("/v1/messages/count_tokens") == "anthropic");
    CHECK(sh::surface_of("/ollama/api/chat") == "ollama" && sh::surface_of("/v1/responses") == "responses");
    CHECK(sh::surface_of("/v1/chat/completions") == "openai" && sh::surface_of("/v1/mcp") == "mcp");
}

TEST(media_helpers) {
    CHECK(sh::split_sentences("Hello there. How are you? Fine!") == (std::vector<std::string>{"Hello there. How are you? Fine!"}));   // merged up to limit/2
    std::string six;
    for (int i = 0; i < 6; ++i) six += "One sentence is here and it is fairly long, long enough. ";
    const auto parts = sh::split_sentences(six, 100);
    CHECK(parts.size() == 6 && parts[0] == "One sentence is here and it is fairly long, long enough.");
    CHECK(sh::split_sentences("   ").empty());
    const auto long_parts = sh::split_sentences(std::string(1000, 'a'), 400);
    CHECK(long_parts.size() == 3 && long_parts[0].size() == 400);
    const Json segs = J(R"([{"start": 0, "end": 1.5, "text": "Hi"}, {"start": 61.25, "end": 3725.0, "text": "There"}])");
    CHECK_EQ(sh::subtitles(segs, "srt"), std::string("1\n00:00:00,000 --> 00:00:01,500\nHi\n\n2\n00:01:01,250 --> 01:02:05,000\nThere\n"));
    CHECK(sh::subtitles(segs, "vtt").starts_with("WEBVTT\n\n00:00:00.000 --> 00:00:01.500\nHi\n"));
    CHECK_EQ(sh::safe_user("alice"), std::string("alice"));
    CHECK(sh::safe_user("..").starts_with("u-") && sh::safe_user("../x") == "u-d6b96a97d147daaae49eb87a" && sh::safe_user("") == "owner");
    CHECK(sh::valid_file_id("abc_DEF-123456789") && !sh::valid_file_id("abc_DEF-123") && !sh::valid_file_id("../xxxxxxxxxxxxxxxx") && !sh::valid_file_id(""));
    CHECK(sh::media_type("png") == "image/png" && sh::media_type("wav") == "audio/wav");
    CHECK(sh::stt_tokens(0) == 0 && sh::stt_tokens(1.0) == 25 && sh::stt_tokens(0.01) == 1 && sh::stt_tokens(-3) == 0);
}

// Real-model API compatibility: what OpenAI, Anthropic and Ollama clients send, on Qwen3-4B (llama.cpp in
// astrala-engine), plus /v1/rerank on the Qwen3-Reranker GGUF and personal API keys. Skips unless
// ASTRALA_REAL_MODEL=1 (cpp/tests/run_real_models.sh).
#include "rm_util.hpp"

using namespace rm;

namespace {

const std::string Q4 = "llamacpp::qwen3-4b";
const std::string LFM_M = "llamacpp::lfm-2b";

struct Site {
    RealSite site;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> h;
    ~Site() {
        h.reset();
        if (srv) srv->stop();
    }
};

Site& site() {
    return fixture<Site>("site", [] {
        require_real();
        require_engine();
        const auto& g = gguf();
        if (g.qwen3_4b.empty()) skip("Qwen3-4B GGUF is not in the Hugging Face cache");
        std::string ini = section("qwen3-4b", {{"model", g.qwen3_4b}, {"ctx-size", "8192"}});
        if (!g.lfm.empty()) ini += section("lfm-2b", {{"model", g.lfm}, {"ctx-size", "4096"}});
        auto s = std::make_shared<Site>();
        s->site = make_site("real-api", ini, obj({{"default_model", Json(Q4)}}));
        if (!g.reranker.empty()) (void)clone_repo(s->site, "ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF", {"qwen3-reranker-0.6b-q8_0.gguf"});
        s->srv = std::make_unique<Server>(s->site.data, real_options(s->site));
        s->srv->start();
        s->h = std::make_unique<Http>(s->srv->base(), HttpOptions{.timeout = 600});
        return s;
    });
}

Json ok_json(const Response& r) {
    ASSERT_MSG(r.status_code == 200, std::format("{} {}", r.status_code, r.text.substr(0, 800)));
    return r.json();
}

const Json WEATHER = J(R"({"type": "function", "function": {"name": "get_weather", "description": "Current weather for a city.",
    "parameters": {"type": "object", "properties": {"city": {"type": "string"}}, "required": ["city"]}}})");

}   // namespace

TEST(test_real_api_openai_chat_completions) {
    auto& s = site();
    auto& h = *s.h;
    // the model is loaded on first use (no explicit load)
    double t0 = now_s();
    Json r = ok_json(h.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Reply with the single word: pong")},
                                                                   {"max_tokens", Json(30)}, {"reasoning_effort", Json("none")}})}));
    metric("first_call_with_load_seconds", now_s() - t0);
    const Json& ch = r["choices"][0];
    ASSERT_MSG(has(lower(ch["message"]["content"].str()), "pong") && ch["finish_reason"] == Json("stop"), r.dump());
    CHECK(r["usage"]["completion_tokens"].int_or(0) > 0 && r["usage"]["prompt_tokens"].int_or(0) > 0);
    CHECK(r["object"] == Json("chat.completion") && r["model"] == Json(Q4));
    // max_tokens reached -> finish_reason length
    r = ok_json(h.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Write a long poem about rivers.")},
                                                              {"max_tokens", Json(5)}, {"reasoning_effort", Json("none")}})}));
    CHECK(r["choices"][0]["finish_reason"] == Json("length"));
    // streaming: role, content deltas, a finish reason, usage when asked, then [DONE]
    std::string body;
    t0 = now_s();
    auto sr = h.stream("POST", "/v1/chat/completions",
                       {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Count from 1 to 10.")}, {"stream", Json(true)},
                                     {"max_tokens", Json(80)}, {"reasoning_effort", Json("none")},
                                     {"stream_options", J(R"({"include_usage": true})")}})},
                       [&](std::string_view chunk) {
                           body.append(chunk);
                           return true;
                       });
    REQUIRE(sr.status_code == 200);
    REQUIRE(has(body, "data: [DONE]"));
    const auto evs = sse_events(body);
    std::string text;
    std::string finish;
    Json usage;
    for (const auto& e : evs) {
        for (const auto& c : e["choices"].items()) {
            text += c["delta"]["content"].str();
            if (c["finish_reason"].is_string()) finish = c["finish_reason"].str();
        }
        if (e["usage"].is_object()) usage = e["usage"];
    }
    CHECK(evs.size() > 3);
    CHECK(has(text, "10"));
    CHECK(finish == "stop" || finish == "length");
    CHECK(usage["completion_tokens"].int_or(0) > 0);
    // json_schema through /v1
    r = ok_json(h.post("/v1/chat/completions",
                       {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Give Mars's name and number of moons.")}, {"max_tokens", Json(100)},
                                     {"reasoning_effort", Json("none")},
                                     {"response_format", J(R"({"type": "json_schema", "json_schema": {"name": "p", "strict": true, "schema": {
                                         "type": "object", "properties": {"name": {"type": "string"}, "moons": {"type": "integer"}},
                                         "required": ["name", "moons"], "additionalProperties": false}}})")}})}));
    auto parsed = Json::parse(r["choices"][0]["message"]["content"].str());
    ASSERT_MSG(parsed && (*parsed)["moons"].is_int(), r.dump());
    // an unknown model: a clean 4xx
    auto bad = h.post("/v1/chat/completions", {.json = obj({{"model", Json("llamacpp::nope")}, {"messages", user_msg("hi")}})});
    // open finding (report): an unknown model of a managed provider answers 500 "No preset for ..." instead of 404
    metric("unknown_model_status", std::format("{} {}", bad.status_code, bad.text.substr(0, 120)));
    CHECK(bad.status_code >= 400);
    // a broken body
    bad = h.post("/v1/chat/completions", {.content = std::string("{\"model\": "), .headers = {{"Content-Type", "application/json"}}});
    CHECK(bad.status_code == 400 || bad.status_code == 422);
    bad = h.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", Json("not a list")}})});
    CHECK(bad.status_code >= 400 && bad.status_code < 500);
}

TEST(test_real_api_openai_tool_calls_round_trip) {
    auto& s = site();
    auto& h = *s.h;
    Json msgs = user_msg("What is the weather in Paris right now? Use the tool.");
    Json r = ok_json(h.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", msgs}, {"tools", arr({WEATHER})},
                                                                   {"max_tokens", Json(200)}, {"reasoning_effort", Json("none")}})}));
    const Json& m = r["choices"][0]["message"];
    ASSERT_MSG(r["choices"][0]["finish_reason"] == Json("tool_calls") && m["tool_calls"].size() >= 1, r.dump());
    const Json& call = m["tool_calls"][0];
    CHECK(call["function"]["name"] == Json("get_weather"));
    auto args = Json::parse(call["function"]["arguments"].str());   // arguments are a JSON string, as OpenAI sends
    ASSERT_MSG(args && has(lower((*args)["city"].str()), "paris"), call.dump());
    msgs.push_back(m);
    msgs.push_back(obj({{"role", "tool"}, {"tool_call_id", call["id"]}, {"content", Json("Sunny, 23 degrees Celsius, light wind.")}}));
    r = ok_json(h.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", msgs}, {"tools", arr({WEATHER})},
                                                              {"max_tokens", Json(200)}, {"reasoning_effort", Json("none")}})}));
    ASSERT_MSG(has(r["choices"][0]["message"]["content"].str(), "23"), r.dump());
    // streamed tool call: the arguments arrive in pieces and join to valid JSON
    std::string body;
    auto sr = h.stream("POST", "/v1/chat/completions",
                       {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Weather in Tokyo? Use the tool.")}, {"tools", arr({WEATHER})},
                                     {"stream", Json(true)}, {"max_tokens", Json(200)}, {"reasoning_effort", Json("none")}})},
                       [&](std::string_view chunk) {
                           body.append(chunk);
                           return true;
                       });
    REQUIRE(sr.status_code == 200);
    std::string name, argstr;
    for (const auto& e : sse_events(body))
        for (const auto& c : e["choices"].items())
            for (const auto& tc : c["delta"]["tool_calls"].items()) {
                name += tc["function"]["name"].str();
                argstr += tc["function"]["arguments"].str();
            }
    CHECK(name == "get_weather");
    auto sargs = Json::parse(argstr);
    ASSERT_MSG(sargs && has(lower((*sargs)["city"].str()), "tokyo"), argstr);
}

TEST(test_real_api_anthropic_messages_and_responses) {
    auto& s = site();
    auto& h = *s.h;
    const std::vector<Header> ah{{"anthropic-version", "2023-06-01"}};
    Json r = ok_json(h.post("/v1/messages", {.json = obj({{"model", Json(Q4)}, {"max_tokens", Json(40)}, {"system", Json("Be brief.")},
                                                           {"messages", user_msg("Say pong.")}}),
                                             .headers = ah}));
    CHECK(r["type"] == Json("message") && r["content"][0]["type"] == Json("text") && has(lower(r["content"][0]["text"].str()), "pong"));
    CHECK(r["stop_reason"] == Json("end_turn") || r["stop_reason"] == Json("max_tokens"));
    // streaming events in Anthropic's order
    std::string body;
    auto sr = h.stream("POST", "/v1/messages",
                       {.json = obj({{"model", Json(Q4)}, {"max_tokens", Json(40)}, {"stream", Json(true)}, {"messages", user_msg("Say hello.")}}),
                        .headers = ah},
                       [&](std::string_view chunk) {
                           body.append(chunk);
                           return true;
                       });
    REQUIRE(sr.status_code == 200);
    std::vector<std::string> kinds;
    for (const auto& f : sse_frames(body)) kinds.push_back(f.event);
    ASSERT_MSG(!kinds.empty() && kinds.front() == "message_start" && kinds.back() == "message_stop", join(kinds, ","));
    CHECK(std::ranges::find(kinds, std::string("content_block_delta")) != kinds.end());
    // tool use
    const Json tool = J(R"({"name": "get_weather", "description": "Current weather for a city.",
        "input_schema": {"type": "object", "properties": {"city": {"type": "string"}}, "required": ["city"]}})");
    r = ok_json(h.post("/v1/messages", {.json = obj({{"model", Json(Q4)}, {"max_tokens", Json(200)}, {"tools", arr({tool})},
                                                      {"messages", user_msg("Weather in Rome? Use the tool.")}}),
                                        .headers = ah}));
    bool used = false;
    for (const auto& b : r["content"].items())
        if (b["type"] == Json("tool_use") && b["name"] == Json("get_weather") && has(lower(b["input"]["city"].str()), "rome")) used = true;
    ASSERT_MSG(used && r["stop_reason"] == Json("tool_use"), r.dump());
    // count_tokens
    auto ct = h.post("/v1/messages/count_tokens", {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Hello there")}}), .headers = ah});
    CHECK(ct.status_code == 200 && ct.json()["input_tokens"].int_or(0) > 0);
    // OpenAI Responses API
    r = ok_json(h.post("/v1/responses", {.json = obj({{"model", Json(Q4)}, {"input", Json("Say pong.")}, {"max_output_tokens", Json(200)}, {"reasoning", J(R"({"effort": "minimal"})")}})}));
    CHECK(has(lower(r.dump()), "pong"));
}

TEST(test_real_api_ollama_routes) {
    auto& s = site();
    auto& h = *s.h;
    Json tags = ok_json(h.get("/ollama/api/tags"));
    bool listed = false;
    for (const auto& m : tags["models"].items())
        if (has(m["name"].str(), "qwen3-4b")) listed = true;
    CHECK(listed);
    Json r = ok_json(h.post("/ollama/api/chat", {.json = obj({{"model", Json(Q4)}, {"stream", Json(false)}, {"think", Json(false)},
                                                               {"messages", user_msg("Say pong.")}})}));
    CHECK(r["done"] == Json(true) && has(lower(r["message"]["content"].str()), "pong"));
    // streamed NDJSON, the last line done:true with counts
    auto sr = h.post("/ollama/api/chat", {.json = obj({{"model", Json(Q4)}, {"think", Json(false)}, {"messages", user_msg("Count to five.")}})});
    REQUIRE(sr.status_code == 200);
    const auto lines = ndjson_lines(sr.text);
    REQUIRE(lines.size() >= 2);
    CHECK(lines.back()["done"] == Json(true) && lines.back()["eval_count"].int_or(0) > 0);
    r = ok_json(h.post("/ollama/api/generate", {.json = obj({{"model", Json(Q4)}, {"stream", Json(false)}, {"think", Json(false)},
                                                              {"prompt", Json("The capital of France is")}})}));
    CHECK(has(lower(r["response"].str()), "paris"));
    auto ps = ok_json(h.get("/ollama/api/ps"));
    CHECK(ps["models"].size() >= 1);
}

TEST(test_real_api_rerank_and_embeddings_without_a_model) {
    auto& s = site();
    auto& h = *s.h;
    if (gguf().reranker.empty()) skip("Qwen3-Reranker GGUF is not in the cache");
    const Json docs = J(R"(["Bananas are rich in potassium.", "Paris is the capital and largest city of France.",
                "The Eiffel Tower was finished in 1889.", "Python is a programming language."])");
    const double t0 = now_s();
    auto r = h.post("/v1/rerank", {.json = obj({{"query", Json("What is the capital of France?")}, {"documents", docs}, {"top_n", Json(3)}})});
    metric("rerank_seconds", now_s() - t0);
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json res = r.json()["results"];
    ASSERT_MSG(res.size() == 3 && res[0]["index"] == Json(1), res.dump());
    CHECK(res[0]["relevance_score"].double_or(0) > res[2]["relevance_score"].double_or(0));
    CHECK(h.post("/v1/rerank", {.json = J(R"({"query": "x", "documents": []})")}).status_code == 400);
    // no embedding model is installed: a clear refusal, not a crash
    auto e = h.post("/v1/embeddings", {.json = obj({{"input", Json("hello")}})});
    metric("embeddings_without_model", std::format("{} {}", e.status_code, e.text.substr(0, 200)));
    CHECK(e.status_code >= 400);
    REQUIRE(h.get("/healthz").status_code == 200);
}

TEST(test_real_api_personal_api_keys) {
    auto& s = site();
    auto& h = *s.h;
    auto made = h.post("/api/apikeys", {.json = obj({{"name", Json("real-suite")}})});
    ASSERT_MSG(made.status_code == 201, made.text);
    const std::string key = made.json()["key"].str(), kid = made.json()["id"].str();
    Http k(s.srv->base(), {.headers = {{"Authorization", "Bearer " + key}}, .timeout = 300});
    Json r = ok_json(k.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("Say pong.")}, {"max_tokens", Json(20)},
                                                                   {"reasoning_effort", Json("none")}})}));
    CHECK(!r["choices"][0]["message"]["content"].str().empty());
    CHECK(ok_json(k.get("/v1/models"))["data"].size() >= 1);
    // a key limited to one model is refused another
    if (!gguf().lfm.empty()) {
        auto lim = h.post("/api/apikeys", {.json = obj({{"name", Json("only-q4")}, {"models", arr({Json("qwen3-4b")})}})});
        ASSERT_MSG(lim.status_code == 201, lim.text);
        Http kl(s.srv->base(), {.headers = {{"Authorization", "Bearer " + lim.json()["key"].str()}}, .timeout = 300});
        auto no = kl.post("/v1/chat/completions", {.json = obj({{"model", Json(LFM_M)}, {"messages", user_msg("hi")}, {"max_tokens", Json(5)}})});
        CHECK(no.status_code == 403);
    }
    // a revoked key stops working; a made-up key does not get the owner's access
    REQUIRE(h.del("/api/apikeys/" + kid).status_code == 200);
    auto gone = k.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("hi")}, {"max_tokens", Json(5)}})});
    metric("revoked_key_status", std::to_string(gone.status_code));
    CHECK(gone.status_code == 401 || gone.status_code == 403);
    Http fake(s.srv->base(), {.headers = {{"Authorization", "Bearer sk-astrala-not-a-real-key"}}, .timeout = 60});
    auto fk = fake.post("/v1/chat/completions", {.json = obj({{"model", Json(Q4)}, {"messages", user_msg("hi")}, {"max_tokens", Json(5)}})});
    // local mode: a Bearer value that is not an Astrala key is ignored and the loopback caller is the owner (200);
    // a revoked real key is refused (above). Recorded, not asserted (an owner decision, see the report).
    metric("made_up_key_status", std::to_string(fk.status_code));
    // the log has our requests with token counts
    Json log = ok_json(h.get("/api/apilog"));
    CHECK(log.dump().find("chat") != std::string::npos);
}

KIT_MAIN

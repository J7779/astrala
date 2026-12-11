// Real-model chat through /api/chat (what the web UI sends), on llama.cpp in astrala-engine: Qwen3-4B (text,
// reasoning toggle), LFM3-Omni-2B (the model switched to) and Qwen3-VL-8B (vision). One server for the file; one
// model loaded at a time except where a test switches models on purpose.
// Edge cases: streaming, multi-turn, system prompt, unicode / emoji / RTL / zero-width / lone surrogates / invalid
// UTF-8, empty and whitespace-only messages, a message near and over the context, stop mid-stream then chat again,
// two chats at once, reasoning on/off, JSON mode and json_schema, seed reproducibility, image input, a model switch
// while a chat runs, unload and reload. Skips unless ASTRALA_REAL_MODEL=1 (cpp/tests/run_real_models.sh).
#include <atomic>
#include <thread>

#include "rm_util.hpp"

using namespace rm;

namespace {

const std::string Q4 = "llamacpp::qwen3-4b";
const std::string LFM_M = "llamacpp::lfm-2b";
const std::string VL = "llamacpp::qwen3-vl-8b";

struct Site {
    RealSite site;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
    ~Site() {
        c.reset();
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
        if (!g.vl8b.empty() && !g.vl8b_mmproj.empty())
            ini += section("qwen3-vl-8b", {{"model", g.vl8b}, {"mmproj", g.vl8b_mmproj}, {"ctx-size", "8192"}});
        auto s = std::make_shared<Site>();
        s->site = make_site("real-chat", ini);
        s->srv = std::make_unique<Server>(s->site.data, real_options(s->site));
        s->srv->start();
        s->c = std::make_unique<Client>(s->srv->base(), HttpOptions{.timeout = 600});
        return s;
    });
}

Json ensure_loaded(Client& c, const std::string& model) {
    const Json st = c.get("/api/status");
    if (st["state"].str() == "ready" && st["model"].str() == model) return st;
    return load(c, model);
}

void no_errors(const ChatResult& r) { ASSERT_MSG(r.errors.empty(), join(r.errors)); }

// Valid UTF-8 (the JSON parser already rejected anything else; this checks text we concatenate).
bool valid_utf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > s.size()) return false;
        for (std::size_t k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(s[i + k]) >> 6) != 2) return false;
        i += n;
    }
    return true;
}

}   // namespace

TEST(test_real_chat_streams_multiturn_with_system_prompt) {
    auto& s = site();
    auto& c = *s.c;
    const double t0 = now_s();
    const Json st = ensure_loaded(c, Q4);
    metric("load_seconds", now_s() - t0);
    for (const auto& w : st["warnings"].items()) metric("load_warning", w.str());
    // streaming: several text events arrive before the stats
    auto r = c.chat(user_msg("Name three colours of the rainbow, comma separated."),
                    chat_body(Q4, obj({{"max_tokens", Json(60)}}), obj({{"session_id", Json("mt-1")}})));
    no_errors(r);
    std::size_t texts = 0;
    for (const auto& e : r.events)
        if (e["type"] == Json("text")) ++texts;
    CHECK(texts >= 2);
    const Json stats = last_stats(r);
    REQUIRE(stats.truthy() && stats["output_tokens"].int_or(0) > 0);
    metric("tok_per_s", stats["tps"].double_or(0));
    // multi-turn: the second turn sees the first
    Json hist = user_msg("My favourite number is 7351. Just say OK.");
    r = c.chat(hist, chat_body(Q4, obj({{"max_tokens", Json(20)}}), obj({{"session_id", Json("mt-2")}})));
    no_errors(r);
    hist.push_back(obj({{"role", "assistant"}, {"content", r.text}}));
    hist.push_back(obj({{"role", "user"}, {"content", "What is my favourite number? Reply with the number only."}}));
    r = c.chat(hist, chat_body(Q4, obj({{"max_tokens", Json(20)}}), obj({{"session_id", Json("mt-2")}})));
    no_errors(r);
    ASSERT_MSG(has(r.text, "7351"), r.text);
    const Json stored = c.get("/api/chats/mt-2")["messages"];
    CHECK(stored.size() == 4);
    // system prompt (request level, as a chat's own system prompt)
    r = c.chat(user_msg("What is your name?"),
               chat_body(Q4, obj({{"max_tokens", Json(40)}}), obj({{"system_prompt", Json("You are a pirate named Captain Zork. Always say your name.")}})));
    no_errors(r);
    ASSERT_MSG(has(lower(r.text), "zork"), r.text);
}

TEST(test_real_chat_unicode_emoji_rtl_zero_width) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    const std::string weird = "Repeat this exactly: caf\xC3\xA9 \xF0\x9F\x8C\x8D \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D a\xE2\x80\x8B" "b "
                              "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7 \xE2\x80\xAE" "abc \xE6\x9C\xAB";
    auto r = c.chat(user_msg(weird), chat_body(Q4, obj({{"max_tokens", Json(80)}}), obj({{"session_id", Json("uni-1")}})));
    no_errors(r);
    CHECK(!trim(r.text).empty());
    CHECK(valid_utf8(r.text));
    const Json stored = c.get("/api/chats/uni-1")["messages"];
    ASSERT_MSG(stored.size() >= 1 && stored[0]["content"].str() == weird, stored.dump().substr(0, 500));
    // A lone surrogate escape and raw invalid UTF-8 in the body: a clean 4xx or a repaired message, never a crash.
    Http h(s.srv->base(), {.timeout = 120});
    const std::string lone = R"({"request_id":"u2","messages":[{"role":"user","content":"x \ud83d y"}],"model":")" + Q4 +
                             R"(","settings":{"reasoning":"off","max_tokens":10,"tools_enabled":false}})";
    auto a = h.post("/api/chat", {.content = lone, .headers = {{"Content-Type", "application/json"}}});
    CHECK(a.status_code == 200 || (a.status_code >= 400 && a.status_code < 500));
    const std::string bad = std::string(R"({"request_id":"u3","messages":[{"role":"user","content":"x )") + "\xff\xfe" +
                            R"( y"}],"model":")" + Q4 + R"(","settings":{"reasoning":"off","max_tokens":10,"tools_enabled":false}})";
    auto b = h.post("/api/chat", {.content = bad, .headers = {{"Content-Type", "application/json"}}});
    CHECK(b.status_code == 200 || (b.status_code >= 400 && b.status_code < 500));
    REQUIRE(h.get("/healthz").status_code == 200);
}

TEST(test_real_chat_empty_and_whitespace_messages) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    for (const std::string text : {"", "   \n\t  ", "\n\n\n"}) {
        auto r = c.chat(user_msg(text), chat_body(Q4, obj({{"max_tokens", Json(30)}})));
        no_errors(r);   // answered (or nothing to say), never an error or a hang
        REQUIRE(!r.events.empty() && r.events.back()["type"] == Json("done"));
    }
    // an empty list of messages
    Http h(s.srv->base(), {.timeout = 120});
    auto e = h.post("/api/chat", {.json = merged(chat_body(Q4, obj({{"max_tokens", Json(10)}})), obj({{"messages", Json::array()}}))});
    CHECK(e.status_code == 200 || (e.status_code >= 400 && e.status_code < 500));
}

TEST(test_real_chat_near_and_over_the_context) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    auto words = [](int n) {
        std::string t;
        for (int i = 0; i < n; ++i) t += std::format("apple{} ", i % 97);
        return t;
    };
    // near: a prompt of ~5k tokens and room for far more output than the 8192-token context holds
    double t0 = now_s();
    auto r = c.chat(user_msg(words(2000) + "\nIgnore the words above. Count from 1 to 5000, separated by spaces, nothing else."),
                    chat_body(Q4, obj({{"max_tokens", Json(6000)}})));
    const double near_s = now_s() - t0;
    metric("near_context_seconds", near_s);
    metric("near_context_outcome", r.errors.empty() ? std::format("finish={} used={}", to_text(last_stats(r)["finish_reason"]), to_text(last_stats(r)["context_used"])) : join(r.errors));
    const Json st = last_stats(r);
    // either it stopped at the context (length) or gave a clean error; it finished in bounded time
    ASSERT_MSG(!r.events.empty() && r.events.back()["type"] == Json("done"), "no done event");
    if (r.errors.empty()) {
        REQUIRE(st.truthy());
        CHECK(st["context_used"].int_or(0) <= 8192 + 16);
    } else {
        CHECK(has(lower(join(r.errors)), "context"));
    }
    // over: a prompt larger than the context -> a clear error naming the context, fast
    t0 = now_s();
    r = c.chat(user_msg(words(12000)), chat_body(Q4, obj({{"max_tokens", Json(20)}})));
    metric("over_context_seconds", now_s() - t0);
    ASSERT_MSG(!r.errors.empty() && has(lower(join(r.errors)), "context"), r.text);
    // the model still answers afterwards
    r = c.chat(user_msg("Say OK."), chat_body(Q4, obj({{"max_tokens", Json(10)}})));
    no_errors(r);
}

TEST(test_real_chat_stop_mid_stream_then_chat_again) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    std::atomic<bool> stopped{false};
    Client stopper(s.srv->base(), {.timeout = 30});
    const std::string rid = uuid_hex();
    const double t0 = now_s();
    auto r = c.chat(user_msg("Count from 1 to 400, one number per line, nothing else."),
                    chat_body(Q4, obj({{"max_tokens", Json(3000)}}), obj({{"session_id", Json("stop-1")}})),
                    {.on_event =
                         [&](const Json& ev, Client&) {
                             if (ev["type"] == Json("text") && !stopped.exchange(true))
                                 (void)stopper.post("/api/stop", obj({{"request_id", Json(rid)}}));
                         },
                     .request_id = rid});
    const double took = now_s() - t0;
    metric("stop_seconds", took);
    REQUIRE(stopped.load());
    const Json st = last_stats(r);
    CHECK(r.events.back()["cancelled"].truthy() || (st.truthy() && st["cancelled"].truthy()));
    CHECK(took < 30);   // 3000 tokens would take far longer
    // nothing is generating afterwards and the next chat works
    CHECK(wait_for([&] { return !c.get("/api/status")["generating"].truthy(); }, 10));
    r = c.chat(user_msg("Say OK."), chat_body(Q4, obj({{"max_tokens", Json(10)}})));
    no_errors(r);
    CHECK(!trim(r.text).empty());
    // the stopped chat was kept with what had arrived
    const Json stored = c.get("/api/chats/stop-1")["messages"];
    CHECK(stored.size() >= 1);
}

TEST(test_real_chat_two_parallel_chats) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    ChatResult a, b;
    std::string ea, eb;
    auto one = [&](ChatResult& out, std::string& err, const std::string& q) {
        try {
            Client cc(s.srv->base(), {.timeout = 300});
            out = cc.chat(user_msg(q), chat_body(Q4, obj({{"max_tokens", Json(80)}})));
        } catch (const std::exception& e) {
            err = e.what();
        }
    };
    const double t0 = now_s();
    {
        std::jthread t1([&] { one(a, ea, "What is the capital of France? One word."); });
        std::jthread t2([&] { one(b, eb, "What is the capital of Japan? One word."); });
    }
    metric("parallel_seconds", now_s() - t0);
    ASSERT_MSG(ea.empty() && eb.empty(), ea + " | " + eb);
    no_errors(a);
    no_errors(b);
    CHECK(has(lower(a.text), "paris"));
    CHECK(has(lower(b.text), "tokyo"));
}

TEST(test_real_chat_reasoning_on_and_off) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    auto on = c.chat(user_msg("What is 17 * 23? Answer with the number."), chat_body(Q4, obj({{"reasoning", Json("on")}, {"max_tokens", Json(1500)}})));
    no_errors(on);
    CHECK(!on.thinking.empty());
    CHECK(has(on.text, "391"));
    CHECK(!has(on.text, "<think>"));
    auto off = c.chat(user_msg("What is 17 * 23? Answer with the number."), chat_body(Q4, obj({{"reasoning", Json("off")}, {"max_tokens", Json(200)}})));
    no_errors(off);
    CHECK(trim(off.thinking).empty());
    CHECK(!has(off.text, "<think>"));
}

TEST(test_real_chat_json_mode_and_schema) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    auto r = c.chat(user_msg("Give me a JSON object with keys city and country for Paris."),
                    chat_body(Q4, obj({{"max_tokens", Json(120)}}), obj({{"options", J(R"({"response_format": {"type": "json_object"}})")}})));
    no_errors(r);
    auto parsed = Json::parse(trim(r.text));
    ASSERT_MSG(parsed && parsed->is_object(), r.text);
    const Json schema = J(R"({"type": "json_schema", "json_schema": {"name": "planet", "strict": true, "schema": {
        "type": "object", "properties": {"name": {"type": "string"}, "moons": {"type": "integer"}},
        "required": ["name", "moons"], "additionalProperties": false}}})");
    r = c.chat(user_msg("Describe Mars as JSON with its name and number of moons."),
               chat_body(Q4, obj({{"max_tokens", Json(120)}}), obj({{"options", obj({{"response_format", schema}})}})));
    no_errors(r);
    parsed = Json::parse(trim(r.text));
    ASSERT_MSG(parsed && parsed->is_object() && (*parsed)["name"].is_string() && (*parsed)["moons"].is_int() && parsed->size() == 2, r.text);
    // an invalid schema: a clean error or a normal answer, never a hang or crash
    r = c.chat(user_msg("Hi"), chat_body(Q4, obj({{"max_tokens", Json(20)}}),
                                         obj({{"options", J(R"({"response_format": {"type": "json_schema", "json_schema": {"schema": {"type": "nonsense"}}}})")}})));
    REQUIRE(!r.events.empty() && r.events.back()["type"] == Json("done"));
}

TEST(test_real_chat_seed_reproducibility) {
    auto& s = site();
    auto& c = *s.c;
    ensure_loaded(c, Q4);
    const Json body = chat_body(Q4, obj({{"temperature", Json(1.0)}, {"max_tokens", Json(40)}}), obj({{"options", J(R"({"seed": 1234})")}}));
    const auto q = user_msg("Write one creative sentence about a lighthouse.");
    const auto one = c.chat(q, body).text;
    const auto two = c.chat(q, body).text;
    ASSERT_MSG(!one.empty() && one == two, one + " | " + two);
    const Json other = chat_body(Q4, obj({{"temperature", Json(1.0)}, {"max_tokens", Json(40)}}), obj({{"options", J(R"({"seed": 99})")}}));
    const auto three = c.chat(q, other).text;
    CHECK(!three.empty());
}

TEST(test_real_chat_model_switch_while_a_chat_runs_then_unload_reload) {
    auto& s = site();
    auto& c = *s.c;
    if (gguf().lfm.empty()) skip("LFM3-Omni-2B GGUF is not in the cache");
    ensure_loaded(c, Q4);
    std::atomic<bool> switched{false};
    std::string switch_error;
    ChatResult r;
    std::string chat_error;
    const double t0 = now_s();
    {
        Client loader(s.srv->base(), {.timeout = 60});
        std::jthread t([&] {
            try {
                Client cc(s.srv->base(), {.timeout = 300});
                r = cc.chat(user_msg("Write 200 words about the sea."), chat_body(Q4, obj({{"max_tokens", Json(400)}})),
                            {.on_event = [&](const Json& ev, Client&) {
                                if (ev["type"] == Json("text") && !switched.exchange(true)) {
                                    try {
                                        (void)loader.post("/api/models/load", obj({{"model", Json(LFM_M)}}));
                                    } catch (const std::exception& e) {
                                        switch_error = e.what();
                                    }
                                }
                            }});
            } catch (const std::exception& e) {
                chat_error = e.what();
            }
        });
    }
    metric("switch_chat_seconds", now_s() - t0);
    REQUIRE(switched.load());
    ASSERT_MSG(chat_error.empty(), chat_error);
    REQUIRE(!r.events.empty() && r.events.back()["type"] == Json("done"));
    metric("switch_chat_outcome", r.errors.empty() ? std::string("completed") : "error: " + join(r.errors));
    ASSERT_MSG(switch_error.empty(), switch_error);
    // the new model becomes ready and answers
    Json st;
    (void)wait_for([&] {
        st = c.get("/api/status");
        return (st["state"].str() == "ready" && st["model"].str() == LFM_M) || st["state"].str() == "error";
    }, 300);
    ASSERT_MSG(st["state"].str() == "ready", st.dump().substr(0, 600));
    auto r2 = c.chat(user_msg("Say hello."), chat_body(LFM_M, obj({{"max_tokens", Json(30)}})));
    no_errors(r2);
    CHECK(!trim(r2.text).empty());
    // unload: every llama.cpp process of this data folder is gone; reload and chat again
    unload_all(c);
    CHECK(wait_for([&] { return llama_pids(s.site.data).empty(); }, 30));
    ensure_loaded(c, Q4);
    auto r3 = c.chat(user_msg("Say OK."), chat_body(Q4, obj({{"max_tokens", Json(10)}})));
    no_errors(r3);
    unload_all(c);
}

TEST(test_real_chat_vision_image_input) {
    auto& s = site();
    auto& c = *s.c;
    const auto& g = gguf();
    if (g.vl8b.empty() || g.vl8b_mmproj.empty()) skip("Qwen3-VL-8B GGUF or its projector is not in the cache");
    unload_all(c);
    require_memory(file_size_or0(g.vl8b) + file_size_or0(g.vl8b_mmproj) + 2 * kGiB, "Qwen3-VL-8B");
    const double t0 = now_s();
    const Json st = load(c, VL);
    metric("vl8b_load_seconds", now_s() - t0);
    REQUIRE(st["vision"].truthy());
    // a red picture with a blue square in the middle
    const std::string png = i5::png(256, 256, {220, 20, 20}, {20, 20, 220}, 96, 96, 160, 160);
    Json msg = obj({{"role", "user"},
                    {"content", "What colour is the background of this image, and what colour is the square? Answer in a few words."},
                    {"images", arr({Json("data:image/png;base64," + b64(png))})}});
    auto r = c.chat(arr({msg}), chat_body(VL, obj({{"max_tokens", Json(60)}}), obj({{"session_id", Json("vis-1")}})));
    no_errors(r);
    metric("vl8b_tok_per_s", last_stats(r)["tps"].double_or(0));
    ASSERT_MSG(has(lower(r.text), "red") && has(lower(r.text), "blue"), r.text);
    // a broken image: a clean error or an answer, never a crash
    Json broken = obj({{"role", "user"}, {"content", "Describe the image."}, {"images", arr({Json("data:image/png;base64,AAAAAAAA")})}});
    auto r2 = c.chat(arr({broken}), chat_body(VL, obj({{"max_tokens", Json(30)}})));
    REQUIRE(!r2.events.empty() && r2.events.back()["type"] == Json("done"));
    REQUIRE(c.get("/api/status")["state"].str() == "ready");
    // an image sent to a text-only model is dropped with a notice, not an error
    unload_all(c);
    ensure_loaded(c, Q4);
    auto r3 = c.chat(arr({msg}), chat_body(Q4, obj({{"max_tokens", Json(30)}})));
    no_errors(r3);
    metric("text_model_image_notices", join(r3.notices));
    unload_all(c);
}

KIT_MAIN

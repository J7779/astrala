// The /v1, Anthropic, Ollama and Responses routes over real HTTP with the real auth package (local mode: keys are
// optional but checked) and fake models: key surface / model / rpm / daily-token limits on every shape, cross-origin
// refusal, the request log (no secrets, no prompts, no anonymous 4xx), the key and log admin routes, speech and
// transcription accounting, embeddings, and hostile multipart uploads (fixed-seed mutation loop).
#if ASTRALA_WINDOWS
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

#include <format>
#include <random>
#include <tuple>

#include "astrala/base/encoding.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "fakes.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_auth();
astrala::app::FeatureSet astrala_features_apicompat();

using namespace astrala;
using namespace apitest;
using testing::HttpReply;
using testing::TestApp;
using testing::TestAppOptions;

namespace {

struct World {
    std::unique_ptr<TestApp> app;
    std::shared_ptr<FakeModels> models = std::make_shared<FakeModels>();
    std::shared_ptr<FakeSpeech> speech = std::make_shared<FakeSpeech>();

    explicit World(std::string mode = "local", bool with_auth = true, bool with_speech = true) {
        TestAppOptions o;
        o.mode = mode;
        o.name = "apicompat";
        o.scratch = ASTRALA_APP_SCRATCH;
        if (with_auth) o.features.push_back(&astrala_feature_auth());
        for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
        app = std::make_unique<TestApp>(std::move(o));
        if (!app->ok()) return;
        (void)app->services().provide<feat_apicompat::Models>(models);
        if (with_speech) (void)app->services().provide<feat_apicompat::SpeechEngine>(speech);
        (void)app->services().set_embeddings(std::make_shared<FakeEmbeddings>());
    }
    app::Services& svc() { return app->services(); }
    // A personal key of the owner with the given limits: (raw key, info).
    std::pair<std::string, Json> key(const Json& limits) {
        auto core = svc().find<feat_auth::AuthCore>();
        if (!core) return {};
        auto made = core->users().create_api_key("owner", Json("test"), Json(), limits);
        if (!made) return {};
        return *made;
    }
    Json log_rows() {
        auto rows = svc().db().query("SELECT * FROM api_requests ORDER BY id");
        if (!rows) return Json::array();
        return db::to_json(*rows, db::BlobPolicy::null).value_or(Json::array());
    }
    HttpReply send(std::string_view method, std::string_view target, std::string_view body, std::string_view head = {}) {
        std::string h(head);
        if (!body.empty() && h.find("Content-Type") == std::string::npos) h += "Content-Type: application/json\r\n";
        return testing::http_request(app->port(), method, target, body, h);
    }
};

Json J(std::string_view t) { return Json::parse(t).value_or(Json()); }
std::string hdr_key(const std::string& k) { return "x-api-key: " + k + "\r\n"; }

constexpr std::string_view kChat = R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}]})";
constexpr std::string_view kMsgs = R"({"model": "fake::m", "max_tokens": 20, "messages": [{"role": "user", "content": "hi"}]})";
constexpr std::string_view kResp = R"({"model": "fake::m", "input": "hi"})";
constexpr std::string_view kOChat = R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}], "stream": false})";
constexpr std::string_view kOGen = R"({"model": "fake::m", "prompt": "hi", "stream": false})";

}   // namespace

TEST(v1_shapes_answer_with_a_local_owner) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/chat/completions", kChat);
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.json()["choices"][0]["message"]["content"].str(), std::string("Hello from fake"));
    CHECK_EQ(r.json()["usage"]["total_tokens"].int_or(0), 8);
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "stream": true, "messages": [{"role": "user", "content": "hi"}]})");
    CHECK(r.status == 200 && r.header("content-type").starts_with("text/event-stream") && r.body.ends_with("data: [DONE]\n\n"));
    r = w.send("POST", "/v1/messages", kMsgs);
    CHECK(r.status == 200 && r.json()["type"].str() == "message" && r.json()["content"][0]["text"].str() == "Hello from fake");
    r = w.send("POST", "/v1/responses", kResp);
    CHECK(r.status == 200 && r.json()["object"].str() == "response" && r.json()["status"].str() == "completed");
    r = w.send("POST", "/ollama/api/chat", kOChat);
    CHECK(r.status == 200 && r.json()["message"]["content"].str() == "Hello from fake" && r.json()["done"].truthy());
    r = w.send("POST", "/ollama/api/generate", kOGen);
    CHECK(r.status == 200 && r.json()["response"].str() == "Hello from fake");
    r = w.send("GET", "/ollama/", {});
    CHECK(r.status == 200 && r.body == "Ollama is running");
    r = w.send("POST", "/v1/chat/completions", R"({"model": "nope::x", "messages": []})");
    CHECK(r.status == 404 && r.json()["detail"].str() == "Unknown model: nope::x");
    // tool calls come back in each shape's own form
    r = w.send("POST", "/v1/messages", R"({"model": "fake::m", "max_tokens": 9, "messages": [{"role": "user", "content": "use a tool"}]})");
    CHECK(r.json()["stop_reason"].str() == "tool_use" && r.json()["content"][0]["type"].str() == "tool_use");
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": [{"role": "user", "content": "tool please"}]})");
    CHECK(r.json()["choices"][0]["finish_reason"].str() == "tool_calls");
}

TEST(each_shape_uses_its_own_error_body) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/messages", R"({"model": "fake::m", "messages": []})");
    CHECK(r.status == 400 && r.json()["type"].str() == "error" && r.json()["error"]["type"].str() == "invalid_request_error");
    r = w.send("POST", "/v1/responses", R"({"model": "fake::m", "input": "x", "previous_response_id": "r1"})");
    CHECK(r.status == 400 && r.json()["error"]["message"].is_string());
    r = w.send("POST", "/ollama/api/chat", R"({"model": "fake::m", "messages": [{"role": "robot"}], "stream": false})");
    CHECK(r.status == 400 && r.json()["error"].is_string());
    r = w.send("POST", "/ollama/api/show", R"({"model": "nope"})");
    CHECK(r.status == 404 && r.json()["error"].is_string());
    // no internal detail: nothing that looks like a path, a stack or an exception class
    for (const auto& body : {r.body})
        CHECK(body.find('/') == std::string::npos && body.find("Exception") == std::string::npos);
}

TEST(cross_origin_browsers_never_drive_v1) {
    World w;
    REQUIRE(w.app->ok());
    const std::string evil = "Origin: http://evil.example\r\n";
    for (auto [path, body] : {std::pair{"/v1/chat/completions", kChat}, std::pair{"/v1/messages", kMsgs}, std::pair{"/v1/responses", kResp},
                              std::pair{"/ollama/api/chat", kOChat}}) {
        auto r = w.send("POST", path, body, evil);
        CHECK_EQ(r.status, 403);
        CHECK(r.body.find("Cross-origin request refused.") != std::string::npos);
    }
    CHECK_EQ(w.models->calls.load(), 0);
    CHECK_EQ(w.log_rows().size(), 0u);   // a cross-origin 4xx is not logged
}

TEST(model_restricted_key_is_refused_on_every_model_endpoint) {
    World w;
    REQUIRE(w.app->ok());
    auto [raw, info] = w.key(J(R"({"models": ["no-such-provider::*"]})"));
    REQUIRE(!raw.empty());
    const std::string h = hdr_key(raw);
    auto r = w.send("GET", "/v1/models", {}, h);
    CHECK(r.status == 200 && r.json()["data"].size() == 0);
    const std::pair<const char*, std::string_view> cases[] = {
        {"/v1/chat/completions", kChat}, {"/v1/messages", kMsgs}, {"/v1/responses", kResp}, {"/ollama/api/chat", kOChat},
        {"/ollama/api/generate", kOGen}, {"/v1/embeddings", R"({"input": "hello"})"},
        {"/v1/embeddings", R"({"input": "hello", "model": "builtin::x"})"}, {"/ollama/api/embed", R"({"model": "fake::e", "input": "x"})"},
        {"/v1/audio/speech", R"({"input": "hello"})"}, {"/v1/audio/speech", R"({"input": "hello", "model": "local::x"})"}};
    for (const auto& [path, body] : cases) {
        r = w.send("POST", path, body, h);
        CHECK_EQ(r.status, 403);
        if (r.status != 403 || r.body.find("may not use this model") == std::string::npos)
            test::report("case", std::format("{} -> {} {}", path, r.status, r.body.substr(0, 200)), std::source_location::current());
    }
    const std::string bnd = "XyZbound";
    r = w.send("POST", "/v1/audio/transcriptions", multipart(bnd, {{"file", "a.wav", tone_wav(0.5)}}),
               h + "Content-Type: multipart/form-data; boundary=" + bnd + "\r\n");
    CHECK(r.status == 403 && r.body.find("may not use this model") != std::string::npos);
    CHECK_EQ(w.models->calls.load(), 0);
    CHECK_EQ(w.speech->transcribed.load(), 0);
    // a key held to one model sees that model only
    auto [one, _] = w.key(J(R"({"models": ["fake::m"]})"));
    r = w.send("GET", "/v1/models", {}, hdr_key(one));
    CHECK(r.json()["data"].size() == 1 && r.json()["data"][0]["id"].str() == "fake::m");
    CHECK_EQ(w.send("POST", "/v1/chat/completions", kChat, hdr_key(one)).status, 200);
}

TEST(key_surfaces_rpm_and_daily_tokens) {
    World w;
    REQUIRE(w.app->ok());
    auto [ollama_only, i1] = w.key(J(R"({"surfaces": ["ollama"]})"));
    auto r = w.send("POST", "/v1/messages", kMsgs, hdr_key(ollama_only));
    CHECK(r.status == 403 && r.body.find("may not use the anthropic API") != std::string::npos);
    CHECK_EQ(w.send("POST", "/ollama/api/chat", kOChat, hdr_key(ollama_only)).status, 200);

    auto [one_rpm, i2] = w.key(J(R"({"rpm": 1})"));
    CHECK_EQ(w.send("POST", "/v1/chat/completions", kChat, hdr_key(one_rpm)).status, 200);
    r = w.send("POST", "/v1/chat/completions", kChat, hdr_key(one_rpm));
    CHECK(r.status == 429 && !r.header("retry-after").empty() && r.body.find("request limit is reached") != std::string::npos);

    auto [few, i3] = w.key(J(R"({"tokens_day": 5})"));
    CHECK_EQ(w.send("POST", "/v1/chat/completions", kChat, hdr_key(few)).status, 200);   // 8 tokens recorded
    r = w.send("POST", "/v1/responses", kResp, hdr_key(few));
    CHECK(r.status == 429 && r.body.find("daily token limit is used up") != std::string::npos);
    // usage is counted on the key
    auto row = w.svc().db().query("SELECT requests, tokens FROM api_keys WHERE id = ?", {db::Value(i3["id"].str())});
    REQUIRE(row && row->size() == 1);
    const Json k = db::to_json((*row)[0], db::BlobPolicy::null).value_or(Json());
    CHECK(k["requests"].int_or(0) == 1 && k["tokens"].int_or(0) == 8);
}

TEST(api_key_never_reaches_the_app_api) {
    World w;
    REQUIRE(w.app->ok());
    auto [raw, info] = w.key(Json::object());
    for (auto [m, path] : {std::pair{"GET", "/api/apikeys"}, std::pair{"POST", "/api/apikeys"}, std::pair{"GET", "/api/apilog"},
                           std::pair{"GET", "/api/media/status"}}) {
        auto r = w.send(m, path, std::string_view(m) == "POST" ? R"({"name": "x"})" : "", hdr_key(raw));
        CHECK_EQ(r.status, 403);
    }
}

TEST(request_log_keeps_no_secrets_or_prompts) {
    World w;
    REQUIRE(w.app->ok());
    auto [raw, info] = w.key(Json::object());
    const std::string secret_prompt = R"({"model": "fake::m", "messages": [{"role": "user", "content": "PROMPT-SECRET-4242"}]})";
    CHECK_EQ(w.send("POST", "/v1/chat/completions", secret_prompt, hdr_key(raw) + "User-Agent: probe/1\r\n").status, 200);
    CHECK_EQ(w.send("POST", "/v1/messages", R"({"model": "fake::m", "messages": []})", hdr_key(raw)).status, 400);
    const Json rows = w.log_rows();
    REQUIRE(rows.size() == 2);
    const std::string all = rows.dump();
    CHECK(all.find("PROMPT-SECRET-4242") == std::string::npos);
    CHECK(all.find(raw) == std::string::npos);
    CHECK(rows[0]["key_id"].str() == info["id"].str() && rows[0]["surface"].str() == "openai" && rows[0]["model"].str() == "fake::m");
    CHECK(rows[0]["prompt_tokens"].int_or(0) == 5 && rows[0]["output_tokens"].int_or(0) == 3 && rows[0]["user_agent"].str() == "probe/1");
    CHECK(rows[1]["status"].int_or(0) == 400 && rows[1]["surface"].str() == "anthropic" && rows[1]["error"].str().size() <= 200);
    // the owner reads it back through /api/apilog
    auto r = w.send("GET", "/api/apilog?surface=anthropic", {});
    CHECK(r.status == 200 && r.json()["items"].size() == 1);
    r = w.send("GET", "/api/apilog/usage", {});
    CHECK(r.status == 200 && r.json()["by_key"].size() >= 1);
}

TEST(nobody_is_refused_and_not_logged_and_big_anonymous_bodies_are_capped) {
    World w("server");
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/chat/completions", kChat);
    CHECK(r.status == 401 && r.body.find("Send a personal API key") != std::string::npos);
    r = w.send("POST", "/v1/messages", kMsgs);
    CHECK(r.status == 401 && r.json()["type"].str() == "error");
    const std::string big = R"({"model": "fake::m", "messages": [{"role": "user", "content": ")" + std::string(3 * 1024 * 1024, 'a') + "\"}]}";
    r = w.send("POST", "/v1/chat/completions", big);
    CHECK_EQ(r.status, 413);
    CHECK_EQ(w.log_rows().size(), 0u);
    CHECK_EQ(w.models->calls.load(), 0);
}

TEST(key_admin_routes) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/api/apikeys", R"({"name": "ci", "rpm": 5, "models": "fake::*, x*", "surfaces": ["ollama", "anthropic"]})");
    REQUIRE(r.status == 201);
    const Json made = r.json();
    CHECK(made["key"].is_string() && made["models"] == J(R"(["fake::*", "x*"])"));   // {"key", **info}: the secret shown once
    CHECK(made["surfaces"] == J(R"(["anthropic", "ollama"])") && !made.contains("key_hash"));
    const std::string id = made["id"].str();
    REQUIRE(!id.empty());
    for (const char* bad : {R"({"rpm": 0.5})", R"({"rpm": true})", R"({"tokens_day": -1})", R"({"surfaces": ["ftp"]})", R"({"models": [1]})"})
        CHECK_EQ(w.send("POST", "/api/apikeys", bad).status, 400);
    r = w.send("PATCH", "/api/apikeys/" + id, R"({"name": "renamed", "rpm": null, "surfaces": []})");
    CHECK(r.status == 200 && r.json()["name"].str() == "renamed" && r.json()["rpm"].is_null() && r.json()["surfaces"].is_null());
    CHECK_EQ(w.send("PATCH", "/api/apikeys/k_nope", R"({"name": "x"})").status, 404);
    r = w.send("GET", "/api/apikeys", {});
    CHECK(r.status == 200 && r.json()["keys"].size() == 1 && r.json()["surfaces"].is_array());
    r = w.send("PUT", "/api/apikeys/aliases", R"({"aliases": {"claude-*": "fake::m"}})");
    CHECK_EQ(r.status, 200);
    r = w.send("POST", "/v1/messages", R"({"model": "claude-3", "max_tokens": 5, "messages": [{"role": "user", "content": "hi"}]})");
    CHECK(r.status == 200 && r.json()["model"].str() == "fake::m");
    CHECK_EQ(w.send("PUT", "/api/apikeys/aliases", R"({"aliases": "nope"})").status, 400);
    CHECK_EQ(w.send("DELETE", "/api/apikeys/" + id, {}).status, 200);
    CHECK_EQ(w.send("DELETE", "/api/apikeys/" + id, {}).status, 404);
    // a revoked key is refused, not ignored
    CHECK_EQ(w.send("POST", "/ollama/api/chat", kOChat, hdr_key(made["key"].str())).status, 401);
}

TEST(speech_is_returned_and_never_kept) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/audio/speech", R"({"input": "Hello world", "voice": "bf_x"})");
    CHECK(r.status == 200 && r.body.starts_with("RIFF") && r.header("content-type") == "audio/wav");
    CHECK_EQ(w.speech->last_voice, std::string("bf_x"));
    CHECK(r.header("x-content-type-options") == "nosniff");
    std::error_code ec;
    CHECK(!std::filesystem::exists(w.svc().paths().data + "/media", ec) ||
          std::filesystem::is_empty(w.svc().paths().data + "/media", ec));
    CHECK_EQ(w.send("POST", "/v1/audio/speech", R"({"input": "   "})").status, 400);
    CHECK_EQ(w.send("POST", "/v1/audio/speech", R"({"input": 5})").status, 400);
    CHECK_EQ(w.send("POST", "/v1/audio/speech", R"({"input": "x", "speed": "fast"})").status, 400);
    CHECK_EQ(w.send("POST", "/v1/audio/speech", R"({"input": "x", "response_format": "mp3"})").status, 400);   // local: wav/pcm
    CHECK_EQ(w.send("POST", "/v1/audio/speech", "{\"input\": \"" + std::string(8001, 'a') + "\"}").status, 400);
    // charged by characters to the configured model id
    const Json rows = w.log_rows();
    REQUIRE(rows.size() >= 1);
    CHECK(rows[0]["output_tokens"].int_or(0) == 11);
}

TEST(speech_without_an_engine_says_so) {
    World w("local", true, false);
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/audio/speech", R"({"input": "Hello"})");
    CHECK(r.status == 503 && r.body.find("No text-to-speech model is set up") != std::string::npos);
    const std::string bnd = "b0und";
    r = w.send("POST", "/v1/audio/transcriptions", multipart(bnd, {{"file", "a.wav", tone_wav(0.3)}}),
               "Content-Type: multipart/form-data; boundary=" + bnd + "\r\n");
    CHECK(r.status == 503 && r.body.find("No speech-to-text model is set up") != std::string::npos);
}

TEST(transcription_is_capped_charged_and_formatted) {
    World w;
    REQUIRE(w.app->ok());
    const std::string bnd = "Bnd123";
    const std::string ct = "Content-Type: multipart/form-data; boundary=" + bnd + "\r\n";
    auto post = [&](const std::vector<std::tuple<std::string, std::string, std::string>>& parts) {
        return w.send("POST", "/v1/audio/transcriptions", multipart(bnd, parts), ct);
    };
    auto r = post({{"file", "a.wav", tone_wav(2.0)}, {"response_format", "", "verbose_json"}});
    REQUIRE(r.status == 200);
    CHECK(r.json()["text"].str() == "fake words" && r.json()["duration"].double_or(0) == 2.0 && r.json()["segments"][0]["id"].int_or(-1) == 0);
    const Json rows = w.log_rows();
    REQUIRE(rows.size() == 1);
    CHECK_EQ(rows[0]["prompt_tokens"].int_or(0), 50);   // 25 tokens per audio second
    r = post({{"file", "a.wav", tone_wav(1.0)}, {"response_format", "", "srt"}});
    CHECK(r.status == 200 && r.body == "1\n00:00:00,000 --> 00:00:01,000\nfake words\n" && r.header("content-type").starts_with("application/x-subrip"));
    r = post({{"file", "a.wav", tone_wav(1.0)}, {"response_format", "", "text"}});
    CHECK(r.status == 200 && r.body == "fake words");
    CHECK_EQ(post({{"file", "a.wav", tone_wav(1.0)}, {"response_format", "", "xml"}}).status, 400);
    CHECK_EQ(post({{"model", "", "x"}}).status, 400);   // no file
    CHECK_EQ(w.send("POST", "/v1/audio/transcriptions", "{}").status, 400);
    r = post({{"file", "a.wav", "this is not audio at all, just text pretending"}});
    CHECK_EQ(r.status, 415);
    // the cap is read from the header before any sample is decoded
    REQUIRE(w.svc().settings().update_settings(J(R"({"media_stt_max_seconds": 1})")).has_value());
    const int before = w.speech->transcribed.load();
    r = post({{"file", "a.wav", tone_wav(3.0)}});
    CHECK(r.status == 413 && r.body.find("longer than 1 s") != std::string::npos);
    CHECK_EQ(w.speech->transcribed.load(), before);
}

// Every uploaded clip is probed and decoded in the sandboxed media child, including clips longer than the child's
// default 300 s (the cap is passed to it), and a 2-hour clip is refused at the probe without the server decoding it.
TEST(long_clips_are_decoded_only_in_the_child) {
    World w;
    REQUIRE(w.app->ok());
    const std::string bnd = "Bnd123";
    const std::string ct = "Content-Type: multipart/form-data; boundary=" + bnd + "\r\n";
    REQUIRE(w.svc().settings().update_settings(J(R"({"media_stt_max_seconds": 400})")).has_value());
    auto r = w.send("POST", "/v1/audio/transcriptions", multipart(bnd, {{"file", "a.wav", tone_wav(301.0)}, {"response_format", "", "verbose_json"}}), ct);
    REQUIRE(r.status == 200);
    CHECK_EQ(r.json()["duration"].double_or(0), 301.0);
    // Two hours of 1.5 kHz 16-bit audio (21.6 MB, under the 25 MB upload limit) against the default cap (3600 s).
    REQUIRE(w.svc().settings().update_settings(J(R"({"media_stt_max_seconds": 3600})")).has_value());
    const std::string big = tone_wav(7200.0, 1500);
    const std::string body = multipart(bnd, {{"file", "a.wav", big}});
#if ASTRALA_WINDOWS   // peak working set (bytes), the ru_maxrss twin
    auto peak_rss = [] {
        PROCESS_MEMORY_COUNTERS pmc{};
        pmc.cb = sizeof pmc;
        (void)::K32GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof pmc);
        return static_cast<long long>(pmc.PeakWorkingSetSize);
    };
    const long long before_peak = peak_rss();
#else
    rusage before{};
    ::getrusage(RUSAGE_SELF, &before);
#endif
    const int calls = w.speech->transcribed.load();
    r = w.send("POST", "/v1/audio/transcriptions", body, ct);
#if ASTRALA_WINDOWS
    const long long after_peak = peak_rss();
#else
    rusage after{};
    ::getrusage(RUSAGE_SELF, &after);
#endif
    CHECK(r.status == 413 && r.body.find("longer than 3600 s") != std::string::npos);
    CHECK_EQ(w.speech->transcribed.load(), calls);
    // ru_maxrss is in bytes on macOS. Decoding that clip in this process to 16 kHz float would add about 460 MB; the
    // upload's own copies (body, temp file, the bytes sent to the child) stay well under this bound.
#if ASTRALA_WINDOWS
    const auto grew = after_peak - before_peak;
#else
    const auto grew = static_cast<long long>(after.ru_maxrss) - static_cast<long long>(before.ru_maxrss);
#endif
    CHECK(grew < 160LL * 1024 * 1024);
}

TEST(embeddings_shapes_and_errors) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/embeddings", R"({"input": ["one", "three"], "model": "fake::e"})");
    REQUIRE(r.status == 200);
    CHECK(r.json()["data"].size() == 2 && r.json()["data"][1]["index"].int_or(-1) == 1 && r.json()["model"].str() == "fake::e");
    CHECK(r.json()["usage"]["prompt_tokens"].int_or(0) == 2);
    r = w.send("POST", "/v1/embeddings", R"({"input": "x", "model": "fake::e", "encoding_format": "base64"})");
    REQUIRE(r.status == 200);
    auto raw = encoding::base64_decode(r.json()["data"][0]["embedding"].str());
    REQUIRE(raw && raw->size() == 12);
    float f = 0;
    std::memcpy(&f, raw->data() + 4, sizeof f);
    CHECK(f == -2.5F);
    r = w.send("POST", "/v1/embeddings", R"({"input": "x"})");
    CHECK(r.status == 200 && r.json()["model"].str() == "builtin::sentence-transformers/all-MiniLM-L6-v2");
    CHECK_EQ(w.send("POST", "/v1/embeddings", R"({"input": [1, 2]})").status, 400);
    CHECK_EQ(w.send("POST", "/v1/embeddings", R"({"input": []})").status, 400);
    CHECK_EQ(w.send("POST", "/v1/embeddings", R"({"input": "x", "model": "fake::missing"})").status, 404);
}

TEST(v1_input_audio_limits_and_transcripts) {
    World w;
    REQUIRE(w.app->ok());
    const std::string clip = encoding::base64_encode(tone_wav(0.5));
    auto msg = [&](int n) {
        std::string parts = R"({"type": "text", "text": "listen"})";
        for (int i = 0; i < n; ++i) parts += R"(, {"type": "input_audio", "input_audio": {"data": ")" + clip + R"(", "format": "wav"}})";
        return R"({"role": "user", "content": [)" + parts + "]}";
    };
    auto r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": [)" + msg(5) + "]}");
    CHECK(r.status == 400 && r.body.find("At most 4 audio parts per message.") != std::string::npos);
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": [)" + msg(3) + "," + msg(3) + "," + msg(3) + "]}");
    CHECK(r.status == 400 && r.body.find("At most 8 audio parts per request.") != std::string::npos);
    r = w.send("POST", "/v1/chat/completions",
               R"({"model": "fake::m", "messages": [{"role": "user", "content": [{"type": "input_audio", "input_audio": {"data": "!!"}}]}]})");
    CHECK(r.status == 400 && r.body.find("not valid base64") != std::string::npos);
    CHECK_EQ(w.models->calls.load(), 0);   // every limit before the provider is called
}

TEST(multipart_hostile_inputs_and_mutation_loop) {
    World w;
    REQUIRE(w.app->ok());
    const std::string bnd = "MuTaTe";
    const std::string ct = "Content-Type: multipart/form-data; boundary=" + bnd + "\r\n";
    // fixed hostile shapes
    const std::string cases[] = {
        "--MuTaTe\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\n\r\nRIFF",           // no closing boundary
        "--MuTaTe--\r\n",                                                                                       // empty form
        "--MuTaTe\r\nContent-Disposition: form-data; name=\"file\"; filename=\"../../etc/passwd\"\r\n\r\nx\r\n--MuTaTe--\r\n",
        "--MuTaTe\r\nContent-Disposition: form-data\r\n\r\nx\r\n--MuTaTe--\r\n",                                // no name
        std::string(4096, '-'),
        "--MuTaTe\r\n" + std::string(70000, 'H') + "\r\n\r\nx\r\n--MuTaTe--\r\n",                              // huge header line
    };
    for (const auto& body : cases) {
        auto r = w.send("POST", "/v1/audio/transcriptions", body, ct);
        CHECK(r.status == 400 || r.status == 413 || r.status == 415 || r.status == 422);
    }
    // two files: refused
    auto r = w.send("POST", "/v1/audio/transcriptions", multipart(bnd, {{"file", "a.wav", tone_wav(0.2)}, {"file", "b.wav", tone_wav(0.2)}}), ct);
    CHECK(r.status == 400);
    // mutation loop: a valid body with random byte flips, cuts and insertions; the server answers each one sanely
    const std::string base = multipart(bnd, {{"model", "", "whisper"}, {"file", "a.wav", tone_wav(0.25)}, {"response_format", "", "json"}});
    std::mt19937 rng(0xA5C0FFEE);
    int ok = 0;
    for (int i = 0; i < 300; ++i) {
        std::string b = base;
        const int edits = 1 + static_cast<int>(rng() % 6);
        for (int e = 0; e < edits && !b.empty(); ++e) {
            const std::size_t at = rng() % b.size();
            switch (rng() % 4) {
                case 0: b[at] = static_cast<char>(rng() & 0xFF); break;
                case 1: b.erase(at, 1 + rng() % 64); break;
                case 2: b.insert(at, std::string(1 + rng() % 32, static_cast<char>(rng() & 0xFF))); break;
                default: b.resize(at); break;
            }
        }
        r = w.send("POST", "/v1/audio/transcriptions", b, ct);
        const bool sane = r.status == 200 || r.status == 400 || r.status == 413 || r.status == 415 || r.status == 422;
        if (!sane) test::report("mutation", std::format("case {} -> {} {}", i, r.status, r.body.substr(0, 120)), std::source_location::current());
        ok += sane ? 1 : 0;
    }
    CHECK_EQ(ok, 300);
    CHECK_EQ(w.send("POST", "/v1/chat/completions", kChat).status, 200);   // still serving
}

TEST(access_token_mode_guards_every_v1_handler_kind) {
    TestAppOptions o;
    o.name = "apicompat-token";
    o.scratch = ASTRALA_APP_SCRATCH;
    o.token = "tok-apicompat-123456789";
    o.features.push_back(&astrala_feature_auth());
    for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
    TestApp app(std::move(o));
    REQUIRE(app.ok());
    auto models = std::make_shared<FakeModels>();
    REQUIRE(app.services().provide<feat_apicompat::Models>(models).has_value());
    REQUIRE(app.services().provide<feat_apicompat::SpeechEngine>(std::make_shared<FakeSpeech>()).has_value());
    REQUIRE(app.services().set_embeddings(std::make_shared<FakeEmbeddings>()).has_value());
    const std::string bnd = "TokB";
    const std::string form = multipart(bnd, {{"file", "a.wav", tone_wav(0.3)}});
    struct Case { const char* path; std::string body; std::string ctype; };
    const Case cases[] = {
        {"/v1/chat/completions", std::string(kChat), "application/json"},
        {"/v1/messages", std::string(kMsgs), "application/json"},
        {"/v1/responses", std::string(kResp), "application/json"},
        {"/v1/embeddings", R"({"input": "x", "model": "fake::e"})", "application/json"},
        {"/v1/audio/speech", R"({"input": "hi"})", "application/json"},
        {"/v1/audio/transcriptions", form, "multipart/form-data; boundary=" + bnd},
    };
    const std::string tok = "Authorization: Bearer tok-apicompat-123456789\r\n";
    for (const auto& c : cases) {
        auto r = testing::http_request(app.port(), "POST", c.path, c.body, "Content-Type: " + c.ctype + "\r\n");
        CHECK_EQ(r.status, 401);
        if (r.body.find("Send the access token as a Bearer token.") == std::string::npos)
            test::report("no token", std::format("{} -> {} {}", c.path, r.status, r.body.substr(0, 160)), std::source_location::current());
        r = testing::http_request(app.port(), "POST", c.path, c.body, tok + "Content-Type: " + c.ctype + "\r\n");
        if (r.status != 200) test::report("token", std::format("{} -> {} {}", c.path, r.status, r.body.substr(0, 160)), std::source_location::current());
    }
    CHECK_EQ(testing::http_request(app.port(), "GET", "/v1/models", {}).status, 401);
    CHECK_EQ(testing::http_request(app.port(), "GET", "/v1/models", {}, tok).status, 200);
    // a key alone does not replace the token; the token as x-api-key does
    auto core = app.services().find<feat_auth::AuthCore>();
    REQUIRE(core);
    auto made = core->users().create_api_key("owner", Json("t"), Json(), Json::object());
    REQUIRE(made.has_value());
    auto r = testing::http_request(app.port(), "POST", "/v1/chat/completions", kChat,
                                   "Content-Type: application/json\r\nAuthorization: Bearer " + made->first + "\r\n");
    CHECK_EQ(r.status, 401);
    r = testing::http_request(app.port(), "POST", "/v1/chat/completions", kChat,
                              "Content-Type: application/json\r\nx-api-key: tok-apicompat-123456789\r\n");
    CHECK_EQ(r.status, 200);
}

// Found by the real-model suite (test_real_api_openai_chat_completions): /v1/chat/completions dropped response_format
// and stop, so OpenAI clients asking for json_schema got free text. They reach the provider now; bad shapes are a 400.
TEST(v1_chat_passes_response_format_and_stop) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.send("POST", "/v1/chat/completions",
                    R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}], "stop": "END",
                        "response_format": {"type": "json_schema", "json_schema": {"name": "p", "schema": {"type": "object"}}}})");
    CHECK_EQ(r.status, 200);
    Json p;
    {
        std::lock_guard lock(w.models->mu);
        p = w.models->last_params;
    }
    CHECK_EQ(p["response_format"]["type"].str(), std::string("json_schema"));
    CHECK(p["response_format"]["json_schema"]["schema"].is_object());
    CHECK(p["stop"] == J(R"(["END"])"));
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}], "response_format": {"type": "json_object"}})");
    CHECK_EQ(r.status, 200);
    {
        std::lock_guard lock(w.models->mu);
        p = w.models->last_params;
    }
    CHECK_EQ(p["response_format"]["type"].str(), std::string("json_object"));
    CHECK(!p.contains("stop"));
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}], "response_format": {"type": "text"}})");
    CHECK_EQ(r.status, 200);
    {
        std::lock_guard lock(w.models->mu);
        CHECK(!w.models->last_params.contains("response_format"));
    }
    for (std::string_view bad : {R"({"type": "xml"})", R"("json")", R"({"type": "json_schema"})"}) {
        r = w.send("POST", "/v1/chat/completions",
                   std::string(R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}], "response_format": )") + std::string(bad) + "}");
        CHECK_EQ(r.status, 400);
    }
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}], "stop": [1, 2]})");
    CHECK_EQ(r.status, 400);
    // messages that are not a list are refused (they were read as no messages at all)
    r = w.send("POST", "/v1/chat/completions", R"({"model": "fake::m", "messages": "hi"})");
    CHECK_EQ(r.status, 400);
}

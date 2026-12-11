// Port of tests/integration/test_media.py (slice I4).
// Voice & images against a real server process in server mode, with the stub OpenAI-compatible backends:
// admin-only media settings, /v1 audio/image/embedding endpoints, per-account media files. No real model runs.
//
// Re-specified for the removal of local text-to-speech (the MLX speech engine went with Python): there is no
// `media_tts_model` / `media_tts_voice` setting any more (the store drops the keys), so `tts` in /api/media/status is
// unavailable with no voice, and /v1/audio/speech without a model answers 503. Speech through a remote
// OpenAI-compatible endpoint still works when the request names it (`"model": "ollama::tts-1"`), for a session and for
// a personal API key.
#include <memory>
#include <string>

#include "astrala/base/encoding.hpp"
#include "i4_util.hpp"

using namespace astrala::kit;
using namespace i4;

namespace {

struct Sm {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    ~Sm() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
               auto s = std::make_shared<Sm>();
               s->fakes = start_fakes();
               s->server = std::make_unique<ServerMode>("media-iso", s->fakes.ports);
               s->server->start();
               return s;
           }).server;
}

TEST(test_feature_loaded_and_status) {
    auto& s = sm();
    const Json st = s.admin->r("GET", "/api/status").json();
    const Json feats = st["features"].truthy() ? st["features"] : Json::object();
    const Json errors = feats["errors"].truthy() ? feats["errors"] : Json::object();
    ASSERT_MSG(contains(feats["loaded"], Json("media")) && !errors.contains("media"), dumps(feats));
    auto r = s.user_a->r("GET", "/api/media/status");
    PY_ASSERT(r.status_code == 200 && has_keys(r.json(), {"stt", "tts", "image"}));
    PY_ASSERT(status_in(s.anon->r("GET", "/api/media/status").status_code, {401, 403}));
}

TEST(test_media_settings_are_admin_only) {
    auto& s = sm();
    auto r = s.user_a->r("PUT", "/api/settings", J(R"({"media_image_model": "ollama::evil"})"));
    PY_ASSERT(r.status_code == 403);
    r = s.admin->r("PUT", "/api/settings",
                   J(R"({"media_image_model": "ollama::fake-img", "media_tts_model": "ollama::tts-1",
                        "media_stt_model": "ollama::whisper-1", "media_tts_voice": "nova"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json st = s.user_a->r("GET", "/api/media/status").json();
    PY_ASSERT(key(key(st, "image"), "available").truthy() && key(st["image"], "model") == Json("ollama::fake-img"));
    PY_ASSERT(key(key(st, "stt"), "available").truthy() && key(st["stt"], "model") == Json("ollama::whisper-1"));
    // No TTS setting any more: the old keys are not kept and do not make speech available.
    PY_ASSERT(!key(key(st, "tts"), "available").truthy() && key(st["tts"], "voice").is_null() &&
              key(st["tts"], "voices").size() == 0);
    const Json saved = s.admin->r("GET", "/api/settings").json();
    PY_ASSERT(saved["media_image_model"] == Json("ollama::fake-img") && !saved.contains("media_tts_model") &&
              !saved.contains("media_tts_voice"));
}

TEST(test_images_files_are_per_account) {
    auto& s = sm();
    (void)s.admin->r("PUT", "/api/settings", J(R"({"media_image_model": "ollama::fake-img"})"));
    auto r = s.user_a->r("POST", "/v1/images/generations", J(R"({"prompt": "a lighthouse at dusk"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string url = key(nth(key(r.json(), "data"), 0), "url").str();
    const auto at = url.find("/api/media/files/");
    if (at == std::string::npos) fail("ValueError: substring not found in " + url);
    const std::string path = url.substr(at);
    auto got = s.user_a->r("GET", path);
    PY_ASSERT(got.status_code == 200 && got.headers.value("content-type") == "image/png" &&
              got.text.substr(0, 4) == "\x89PNG");
    PY_ASSERT(s.user_b->r("GET", path).status_code == 404);   // user B cannot fetch user A's image
    PY_ASSERT(s.admin->r("GET", path).status_code == 404);    // nor can the admin through this route
    PY_ASSERT(status_in(s.anon->r("GET", path).status_code, {401, 403}));
    const Json b64 =
        s.user_b->r("POST", "/v1/images/generations", J(R"({"prompt": "x", "response_format": "b64_json"})")).json();
    auto png = astrala::encoding::base64_decode(key(nth(key(b64, "data"), 0), "b64_json").str());
    PY_ASSERT(png.has_value() && png->substr(0, 4) == "\x89PNG");
    PY_ASSERT(s.anon->r("POST", "/v1/images/generations", J(R"({"prompt": "x"})")).status_code == 401);
    PY_ASSERT(status_in(s.without_csrf(*s.user_a)->r("POST", "/v1/images/generations", J(R"({"prompt": "x"})")).status_code,
                        {401, 403}));
}

TEST(test_speech_transcription_embeddings_remote) {
    auto& s = sm();
    (void)s.admin->r("PUT", "/api/settings", J(R"({"media_stt_model": "ollama::whisper-1"})"));
    auto r = s.user_a->r("POST", "/v1/audio/speech", J(R"({"input": "Hello world", "voice": "nova", "response_format": "wav"})"));
    ASSERT_MSG(r.status_code == 503, r.text);   // no local text-to-speech, and no setting names a remote one
    r = s.user_a->r("POST", "/v1/audio/speech",
                    J(R"({"input": "Hello world", "voice": "nova", "response_format": "wav", "model": "ollama::tts-1"})"));
    PY_ASSERT(r.status_code == 200 && r.text.substr(0, 4) == "RIFF");
    bool spoke = false;
    for (const auto& b : fake::BODIES())
        if (b["path"] == Json("/v1/audio/speech") && b["model"] == Json("tts-1") && b["voice"] == Json("nova")) spoke = true;
    PY_ASSERT(spoke);
    r = s.user_a->http().post("/v1/audio/transcriptions",
                              {.data = {{"model", "whisper-1"}, {"response_format", "text"}},
                               .files = {{"file", "a.wav", fake::fake_wav(), "audio/wav"}}});
    PY_ASSERT(r.status_code == 200 && r.text.starts_with("fake transcript"));
    bool seen = false;
    for (const auto& b : fake::BODIES())
        if (b["path"] == Json("/v1/audio/transcriptions") && b["model"] == Json("whisper-1")) seen = true;
    PY_ASSERT(seen);
    r = s.user_a->r("POST", "/v1/embeddings", J(R"({"input": ["one", "three"], "model": "ollama::fake-embed"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    PY_ASSERT(key(r.json(), "data").size() == 2);
}

TEST(test_api_key_can_use_media_endpoints) {
    auto& s = sm();
    auto r = s.user_a->r("POST", "/api/me/keys", J(R"({"name": "media"})"));
    if (!status_in(r.status_code, {200, 201}))
        skip(std::format("personal API keys route not available here ({})", r.status_code));
    const Json j = r.json();
    const std::string k = j["key"].truthy() ? j["key"].str() : j["token"].str();
    auto api = s.with_key(k);
    PY_ASSERT(api->r("POST", "/v1/audio/speech", J(R"({"input": "Hi", "response_format": "wav", "model": "ollama::tts-1"})"))
                  .status_code == 200);
}

}   // namespace

KIT_MAIN

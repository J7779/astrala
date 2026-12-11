// Port of tests/integration/test_audioin_server.py: clip upload (sniffed, capped, transcribed by the stub
// speech-to-text), per-account playback and deletion, a chat turn and a /v1 request with audio for models that cannot
// hear it. The database is read with the macOS sqlite3 command (read-only URI), as the Python test reads it.
#include <unistd.h>

#include "astrala/base/encoding.hpp"
#include "i1_util.hpp"

using namespace astrala::kit;
using namespace i1;

namespace {

// wave.open(...): mono 16-bit, `seconds` of the repeating pattern 10 00 f0 ff.
std::string wav(double seconds = 1.0, int rate = 16000) {
    std::string frames;
    const int n = static_cast<int>(seconds * rate / 2);
    for (int i = 0; i < n; ++i) frames.append("\x10\x00\xf0\xff", 4);
    auto le32 = [](std::uint32_t v) { return std::string{char(v & 255), char((v >> 8) & 255), char((v >> 16) & 255), char(v >> 24)}; };
    auto le16 = [](std::uint16_t v) { return std::string{char(v & 255), char(v >> 8)}; };
    std::string h = "RIFF" + le32(36 + static_cast<std::uint32_t>(frames.size())) + "WAVEfmt " + le32(16) + le16(1) + le16(1) +
                    le32(static_cast<std::uint32_t>(rate)) + le32(static_cast<std::uint32_t>(rate * 2)) + le16(2) + le16(16) + "data" + le32(static_cast<std::uint32_t>(frames.size()));
    return h + frames;
}

struct Sm {
    Fakes fakes;
    std::unique_ptr<ServerMode> s;
    ~Sm() {
        if (s) s->stop();
        fakes.shutdown();
    }
};
ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
               auto w = std::make_shared<Sm>();
               w->fakes = start_fakes();
               w->s = std::make_unique<ServerMode>("audioin-iso", w->fakes.ports, obj({{"media_stt_model", "ollama::whisper-1"}}));
               w->s->start();
               return w;
           }).s;
}

Response upload(Api& api, const std::string& data, std::string_view name = "memo.wav") {
    return api.r("POST", "/api/audioin/clips?name=" + std::string(name), std::nullopt,
                 {.content = data, .headers = {{"Content-Type", "application/octet-stream"}}});
}

std::vector<Json> events(Api& api, const Json& body) {
    std::vector<Json> out;
    int status = 0;
    std::string raw;
    (void)api.http().stream_lines("POST", "/api/chat", {.json = body}, [&](std::string_view line) {
        raw.append(line).append("\n");
        if (line.starts_with("data: ")) out.push_back(J(line.substr(6)));
        return true;
    }, [&](const Response& head) { status = head.status_code; });
    ASSERT_MSG(status == 200, raw);
    return out;
}

Json last_body(std::string_view path, std::string_view kind = {}) {
    Json found;
    for (const auto& b : fake::BODIES())
        if (b["path"] == Json(path) && (kind.empty() || b["kind"] == Json(kind))) found = b;
    if (found.is_null()) throw std::runtime_error("IndexError: no fake body for " + std::string(path));
    return found;
}

}   // namespace

TEST(test_loaded_status_and_roles) {
    auto& s = sm();
    const Json feats = s.admin->r("GET", "/api/status").json()["features"];
    ASSERT_MSG(in_list(feats["loaded"], "audioin") && !feats["errors"].contains("audioin"), feats);
    const Json st = s.user_a->r("GET", "/api/audioin/status?model=" + std::string(FAKE)).json();
    REQUIRE(st["stt"] == Json(true) && st["native"] == Json(false) && st["max_seconds"] == Json(300));
    auto denied = [](int c) { return c == 401 || c == 403; };
    REQUIRE(denied(s.anon->r("GET", "/api/audioin/status").status_code));
    REQUIRE(denied(s.anon->r("POST", "/api/audioin/clips", std::nullopt, {.content = wav()}).status_code));
    REQUIRE(denied(s.without_csrf(*s.user_a)->r("POST", "/api/audioin/clips", std::nullopt, {.content = wav()}).status_code));
}

TEST(test_upload_sniffed_capped_transcribed_and_owned) {
    auto& s = sm();
    auto r = upload(*s.user_a, wav(1.0));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json c = r.json();
    REQUIRE(c["seconds"] == Json(1.0) && c["format"] == Json("wav") && starts(c["transcript"], "fake transcript"));
    const auto got = s.user_a->r("GET", c["url"].str());
    REQUIRE(got.status_code == 200 && hdr(got, "content-type") == "audio/wav" && got.text.starts_with("RIFF"));
    REQUIRE(hdr(got, "x-content-type-options") == "nosniff" && has(hdr(got, "content-disposition"), "inline"));
    for (Api* other : {s.user_b.get(), s.admin.get()}) {
        REQUIRE(other->r("GET", c["url"].str()).status_code == 404);
        REQUIRE(other->r("GET", "/api/audioin/clips/" + c["id"].str()).status_code == 404);
        REQUIRE(other->r("DELETE", "/api/audioin/clips/" + c["id"].str()).status_code == 404);
    }
    const int an = s.anon->r("GET", c["url"].str()).status_code;
    REQUIRE(an == 401 || an == 403);
    // the transcription was counted for the account like dictation (a reply row on the speech-to-text model)
    if (::access("/usr/bin/sqlite3", X_OK) != 0)   // the Linux build image has no sqlite3 command
        skip("needs the sqlite3 command (/usr/bin/sqlite3), which this system does not have");
    const auto q = run_command({"/usr/bin/sqlite3", "file:" + (s.data / "astrala.db").string() + "?mode=ro",
                                "SELECT COUNT(*) FROM replies WHERE model='ollama::whisper-1' AND agent_id='api'"},
                               harness_env({}));
    ASSERT_MSG(q.returncode == 0, q.output);
    REQUIRE(std::stoi(q.output) >= 1);
    // content decides, not the name
    std::string html;
    for (int i = 0; i < 4; ++i) html += "<html><script>alert(1)</script></html>";
    REQUIRE(upload(*s.user_a, html, "x.wav").status_code == 415);
    REQUIRE(upload(*s.user_a, std::string("\x1a\x45\xdf\xa3", 4) + std::string(200, '\0'), "x.webm").status_code == 415);
    REQUIRE(upload(*s.user_a, std::string(26 * 1024 * 1024, '\0')).status_code == 413);
    REQUIRE(s.user_a->r("DELETE", "/api/audioin/clips/" + c["id"].str()).status_code == 200);
    REQUIRE(s.user_a->r("GET", c["url"].str()).status_code == 404);
}

TEST(test_chat_turn_gives_a_transcript_to_a_model_that_cannot_hear) {
    auto& s = sm();
    const Json c = upload(*s.user_a, wav(0.5)).json();
    const auto ev = events(*s.user_a, obj({{"model", Json(FAKE)}, {"messages", arr({obj({{"role", "user"}, {"content", "What did I say?"},
        {"audio", arr({obj({{"id", c["id"]}, {"name", "memo.wav"}, {"seconds", 0.5}})})}})})}}));
    Json body = last_body("/api/chat");
    ASSERT_MSG(has(body["_user_text"], "<audio_transcript") && has(body["_user_text"], "fake transcript"), body);
    REQUIRE(body["_audio_parts"] == Json(0));
    std::vector<Json> tev;
    for (const auto& e : ev)
        if (e["type"] == Json("audio_input")) tev.push_back(e);
    REQUIRE(!tev.empty() && nth(tev[0]["clips"], 0)["via"] == Json("transcript"));
    // user B naming user A's clip gets nothing from it
    events(*s.user_b, obj({{"model", Json(FAKE)}, {"messages", arr({obj({{"role", "user"}, {"content", "x"}, {"audio", arr({obj({{"id", c["id"]}})})}})})}}));
    body = last_body("/api/chat");
    REQUIRE(!has(body["_user_text"], "fake transcript") && has(body["_user_text"], "no longer available"));
}

TEST(test_v1_input_audio_is_transcribed_for_a_model_that_cannot_hear) {
    auto& s = sm();
    const std::string b64 = astrala::encoding::base64_encode(wav(0.5));
    auto r = s.user_a->r("POST", "/v1/chat/completions", obj({{"model", Json(FAKE_TAGS)}, {"messages", arr({obj({{"role", "user"}, {"content", arr({
        obj({{"type", "input_audio"}, {"input_audio", obj({{"data", b64}, {"format", "wav"}})}}), obj({{"type", "text"}, {"text", "Answer it."}})})}})})}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json body = last_body("/v1/chat/completions", "lmstudio");
    REQUIRE(body["_audio_parts"] == Json(0) && has(body["_user_text"], "<audio_transcript") && has(body["_user_text"], "Answer it."));
    std::string html;
    for (int i = 0; i < 10; ++i) html += "<html>";
    auto bad = s.user_a->r("POST", "/v1/chat/completions", obj({{"model", Json(FAKE_TAGS)}, {"messages", arr({obj({{"role", "user"}, {"content", arr({
        obj({{"type", "input_audio"}, {"input_audio", obj({{"data", astrala::encoding::base64_encode(html)}, {"format", "wav"}})}})})}})})}}));
    REQUIRE(bad.status_code == 415);
    bad = s.user_a->r("POST", "/v1/chat/completions", obj({{"model", Json(FAKE_TAGS)}, {"messages", arr({obj({{"role", "user"}, {"content", arr({
        obj({{"type", "input_audio"}, {"input_audio", obj({{"data", "not base64!"}, {"format", "wav"}})}})})}})})}}));
    REQUIRE(bad.status_code == 400);
}

KIT_MAIN

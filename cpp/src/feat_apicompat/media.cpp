// Media routes: /api/media/status, /api/media/files/{fid}, /v1/audio/transcriptions, /v1/audio/speech,
// /v1/embeddings; media files on disk and their cleanup; the speech engine seam (SpeechEngine).
// Python matched: astrala/features/media.py (_guard, _check_key_model, _media_model, _record, _record_stt, routes,
// _subtitles, _default_embedding, maintenance), astrala/media.py (save_file, find_file, cleanup, Media.status,
// Media.transcribe / speech checks and texts, decode_audio's cap), astrala/store.py (save_data_url).
//
// Remote engines (OpenAI-compatible endpoints) are here; the local engines are in local_speech.cpp. Uploaded audio is
// probed in the sandboxed media child before anything decodes it.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/media/audio.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"
#include "apicompat_internal.hpp"

namespace astrala::feat_apicompat {

namespace stdfs = std::filesystem;
using app::Context;
using app::HandlerResult;
using app::http_error;

namespace {

constexpr std::string_view kExts[] = {"png", "jpg", "webp", "wav", "mp3", "webm"};
constexpr std::string_view kSpeechModels[] = {"pocket-tts", "chatterbox-turbo", "qwen3-tts-0.6b"};   // audiogen.SPEECH_MODELS
constexpr std::string_view kOpenAiVoices[] = {"alloy", "ash", "ballad", "coral", "echo", "fable", "nova", "onyx", "sage", "shimmer", "verse"};
constexpr std::int64_t kRemoteMediaTimeoutMs = 300'000;          // httpx.AsyncClient(timeout=300)
constexpr std::size_t kRemoteMaxAnswer = 8 * 1024 * 1024;         // a transcription answer (JSON)
constexpr std::size_t kRemoteMaxAudio = 256 * 1024 * 1024;        // a speech answer (audio bytes)
constexpr std::string_view kDefaultEmbedding = "builtin::sentence-transformers/all-MiniLM-L6-v2";   // embeddings.DEFAULT_MODEL

std::string media_root(std::string_view data_dir) { return std::string(data_dir) + "/media"; }

// media.Media.resolve(kind, override): an empty or "local::" choice is the local engine's (SpeechEngine); a
// "provider::model" choice is a configured, enabled remote endpoint: {"source":"remote","id","provider","model"}.
Json resolve(app::Services& svc, std::string_view kind, std::optional<std::string_view> override_) {
    std::string want;
    if (override_) want = std::string(*override_);
    else if (kind != "tts") {   // media_tts_model / media_tts_voice were removed with MLX speech (TTS has no setting)
        const Json s = svc.settings().settings()[std::format("media_{}_model", kind)];
        want = s.truthy() ? py_str(s) : std::string();
    }
    want = py_strip(want, true, true);
    if (want.empty() || want.starts_with("local::")) {
        auto eng = speech_engine(svc);
        return eng ? eng->resolve(kind, want) : Json();
    }
    const auto sep = want.find("::");
    const std::string pid = sep == std::string::npos ? want : want.substr(0, sep);
    const std::string name = sep == std::string::npos ? std::string() : want.substr(sep + 2);
    const Json cfg = svc.settings().config()["providers"][pid];
    if (name.empty() || !svc.models().provider(pid) || !cfg.is_object()) return Json();
    const std::string base = feat_providers::normalize_base(cfg["url"].string_or(""));
    if (base.empty() || (cfg.contains("enabled") && !cfg["enabled"].truthy())) return Json();
    return Json::object({{"source", "remote"}, {"id", want}, {"provider", pid}, {"model", name}});
}

// features/media._media_model
std::string media_model(app::Services& svc, std::string_view kind, std::string_view wanted) {
    const Json r = resolve(svc, kind, wanted.find("::") != std::string_view::npos ? std::optional(wanted) : std::nullopt);
    return r.truthy() ? r["id"].str() : std::string(wanted);
}

// ---- remote endpoints (media.Media.transcribe / speech, source "remote")
struct Remote {
    std::shared_ptr<const netclient::Client> client;
    std::string base;
    std::vector<netclient::Header> headers;
};

Result<Remote> remote_of(app::Services& svc, const Json& r) {
    const Json cfg = svc.settings().config()["providers"][r["provider"].str()];
    Remote out;
    out.base = feat_providers::normalize_base(cfg["url"].string_or(""));
    auto client = feat_providers::endpoint_client(out.base);
    if (!client) return std::unexpected(client.error());
    out.client = std::move(*client);
    const std::string key(cfg["api_key"].string_or(""));
    if (!key.empty()) out.headers.push_back({"Authorization", "Bearer " + key});
    return out;
}

netclient::Limits remote_limits(std::size_t max_body) {
    netclient::Limits l;
    l.max_body = max_body;
    l.truncate_oversize = false;
    l.total_timeout = std::chrono::milliseconds(kRemoteMediaTimeoutMs);
    return l;
}

// One form field of a multipart body (the names and file name are ours or sanitised; values are sent as is).
void form_part(std::string& body, std::string_view boundary, std::string_view name, std::string_view value,
               std::string_view filename = {}) {
    body += std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"", boundary, name);
    if (!filename.empty()) body += std::format("; filename=\"{}\"\r\nContent-Type: application/octet-stream", filename);
    body += "\r\n\r\n";
    body += value;
    body += "\r\n";
}

std::string safe_filename(std::string_view name) {
    std::string out;
    for (char c : name)
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') out += c;
    out = out.substr(0, 100);
    return out.empty() ? std::string("audio.wav") : out;
}

Result<Json> remote_transcribe(app::Services& svc, const Json& r, std::string_view data, std::string_view filename,
                               std::string_view language, std::string_view prompt, std::stop_token stop) {
    auto rem = remote_of(svc, r);
    if (!rem) return fail("upstream", "The transcription endpoint answered 0.", 502);
    const std::string boundary = "astrala-" + ids::uuid4_hex();
    std::string body;
    form_part(body, boundary, "model", r["model"].str());
    form_part(body, boundary, "response_format", "json");
    if (!language.empty()) form_part(body, boundary, "language", language);
    if (!prompt.empty()) form_part(body, boundary, "prompt", prompt);
    form_part(body, boundary, "file", data, safe_filename(filename));
    body += std::format("--{}--\r\n", boundary);
    netclient::Request req;
    req.method = "POST";
    req.url = rem->base + "/v1/audio/transcriptions";
    req.headers = rem->headers;
    req.headers.push_back({"Content-Type", "multipart/form-data; boundary=" + boundary});
    req.body = std::move(body);
    auto resp = rem->client->fetch(req, remote_limits(kRemoteMaxAnswer), stop);
    if (!resp) return fail("upstream", "The transcription endpoint answered 0.", 502);
    if (resp->status >= 400) return fail("upstream", std::format("The transcription endpoint answered {}.", resp->status), 502);
    Json j = Json::parse(resp->body).value_or(Json());
    if (!j.is_object()) j = Json::object({{"text", resp->body}});
    return Json::object({{"text", py_strip(j["text"].truthy() ? py_str(j["text"]) : std::string(), true, true)},
                         {"language", j["language"]}, {"segments", j["segments"].truthy() ? j["segments"] : Json::array()},
                         {"duration", j["duration"]}, {"model", r["id"]}});
}

Result<std::pair<std::string, std::string>> remote_speech(app::Services& svc, const Json& r, std::string_view text,
                                                          std::string_view voice, std::string_view fmt, double speed,
                                                          std::stop_token stop) {
    auto rem = remote_of(svc, r);
    if (!rem) return fail("upstream", "The speech endpoint answered 0.", 502);
    Json body = Json::object({{"model", r["model"]}, {"input", text}, {"voice", voice.empty() ? std::string("alloy") : std::string(voice)},
                              {"speed", speed}});
    if (!fmt.empty()) body.set("response_format", fmt);
    netclient::Request req;
    req.method = "POST";
    req.url = rem->base + "/v1/audio/speech";
    req.headers = rem->headers;
    req.headers.push_back({"Content-Type", "application/json"});
    req.body = dumps(body, false);
    auto resp = rem->client->fetch(req, remote_limits(kRemoteMaxAudio), stop);
    if (!resp) return fail("upstream", "The speech endpoint answered 0.", 502);
    if (resp->status >= 400) return fail("upstream", std::format("The speech endpoint answered {}.", resp->status), 502);
    std::string ctype = resp->header("content-type").value_or("audio/mpeg");
    ctype = ctype.substr(0, ctype.find(';'));
    if (!ctype.starts_with("audio/")) return fail("upstream", "The speech endpoint did not return audio.", 502);
    return std::pair{std::move(resp->body), ctype};
}

// media.Media.voice_for
Json voice_for(const Json& r, std::string_view wanted_in) {
    std::vector<std::string> voices;
    if (r["source"].str() == "local") {
        for (const auto& v : r["voices"].items()) voices.push_back(py_str(v));
    } else {
        for (auto v : kOpenAiVoices) voices.emplace_back(v);
        std::ranges::sort(voices);
    }
    const std::string wanted = py_strip(wanted_in, true, true);
    auto listed = [&](std::string_view v) { return std::ranges::find(voices, v) != voices.end(); };
    auto word = [](std::string_view v) {
        if (v.empty() || to_u32(v).size() > 64) return false;
        for (char32_t c : to_u32(v))
            if (!(c == '.' || c == '-' || c == '_' || (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z') || (c >= U'0' && c <= U'9')))
                return false;   // Python's \w also takes non-ASCII letters: such voice names fall back here
        return true;
    };
    if (!wanted.empty() && (listed(wanted) || (r["source"].str() == "remote" && word(wanted)))) return wanted;
    for (std::string_view pref : {"af_heart", "alba", "alloy"})
        if (listed(pref)) return std::string(pref);
    return voices.empty() ? Json() : Json(voices.front());
}

std::expected<V1Caller, app::HttpError> guard(Context& ctx, const Json* body) {
    auto caller = v1_principal(ctx, body);
    if (!caller) return std::unexpected(caller.error());
    if (auto q = account_quota(ctx, caller->principal); !q) return std::unexpected(q.error());
    return caller;
}

std::expected<void, app::HttpError> check_key_model(const Json& key, std::string_view model_id) {
    if (key.truthy() && key["models"].truthy() && !shapes::model_allowed(key, model_id))
        return std::unexpected(http_error(403, "This API key may not use this model."));
    return {};
}

double stt_cap(app::Services& svc) {
    const Json v = svc.settings().settings()["media_stt_max_seconds"];
    double cap = v.is_number() ? v.double_or(0) : (v.is_string() ? text::parse_double(v.str()).value_or(0) : 0);
    return cap > 0 ? cap : kSttMaxSecondsDefault;
}

app::GenerationStats stats_of(std::optional<std::int64_t> pt, std::optional<std::int64_t> ot, std::optional<double> elapsed) {
    app::GenerationStats s;
    s.prompt_tokens = pt;
    s.output_tokens = ot;
    s.elapsed = elapsed;
    return s;
}

// ------------------------------------------------------------------------------------------------ audio input
// media.decode_audio with the cap. Untrusted audio is never parsed or decoded in this process: the clip is probed in
// feat_audio3d's sandboxed media child (refused when longer than the cap), then decoded there to 16 kHz mono with the
// cap enforced on the header and while samples arrive; only the child's WAV is read here, by our own strict reader.
std::filesystem::path probe_work(app::Services& svc) { return std::filesystem::path(svc.paths().runtime) / "apicompat" / "probe"; }

Error too_long(double cap) { return Error{"limit", std::format("The audio is longer than {:.0f} s; send it in parts.", cap), 413}; }
Error undecodable() { return Error{"unsupported", "Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415}; }
// The child accepts caps up to one day.
double child_cap(double cap) { return std::min(cap, feat_audio3d::kProbeMaxSecondsLimit); }

Error child_error(const Error& e, double cap) {
    if (e.code == "unavailable") return e;
    if (e.code == "limit") return too_long(cap);
    return undecodable();
}

Result<double> probe_seconds(app::Services& svc, std::string_view data, double cap) {
    const std::vector<std::uint8_t> bytes(data.begin(), data.end());
    auto info = feat_audio3d::probe_audio_child(probe_work(svc), bytes, child_cap(cap));
    if (!info) return std::unexpected(child_error(info.error(), cap));
    if (info->seconds > cap) return std::unexpected(too_long(cap));
    return info->seconds;
}

Result<media::Pcm> decode_capped(app::Services& svc, std::string_view data, double cap) {
    auto seconds = probe_seconds(svc, data, cap);
    if (!seconds) return std::unexpected(seconds.error());
    const std::vector<std::uint8_t> bytes(data.begin(), data.end());
    auto wav = feat_audio3d::decode_wav_child(probe_work(svc), bytes, media::kSttRate, child_cap(cap));
    if (!wav) return std::unexpected(child_error(wav.error(), cap));
    auto pcm = media::read_wav(*wav, media::AudioLimits{.max_input_bytes = wav->size(), .max_seconds = cap + 1.0});
    if (!pcm) return std::unexpected(pcm.error().code == "limit" ? too_long(cap) : undecodable());
    if (pcm->seconds() > cap) return std::unexpected(too_long(cap));
    return pcm;
}

// ------------------------------------------------------------------------------------------------ routes
HandlerResult media_status(Context& ctx) {
    app::Services& svc = ctx.services();
    auto eng = speech_engine(svc);
    Json out = Json::object();
    for (std::string_view kind : {"stt", "tts", "image"}) {
        const Json r = resolve(svc, kind, std::nullopt);
        Json entry = Json::object({{"available", r.truthy()}, {"model", r.truthy() ? r["id"] : Json()},
                                   {"source", r.truthy() ? r["source"] : Json()}, {"loaded", eng && eng->loaded(kind)}});
        if (kind == "tts") {
            Json voices = Json::array();
            if (r.truthy() && r["source"].str() == "local") {
                if (r["voices"].is_array()) voices = r["voices"];
            } else if (r.truthy()) {
                std::vector<std::string_view> sorted(std::begin(kOpenAiVoices), std::end(kOpenAiVoices));
                std::ranges::sort(sorted);
                for (auto v : sorted) voices.push_back(v);
            }
            entry.set("voices", voices);
            entry.set("voice", r.truthy() ? voice_for(r, "") : Json());   // no media_tts_voice setting any more
        }
        out.set(kind, entry);
    }
    Json local = Json::object({{"stt", Json::array()}, {"tts", Json::array()}, {"image", Json::array()}});
    if (eng) {
        for (std::string_view kind : {"stt", "tts", "image"}) {
            const Json l = eng->local_models(kind);
            if (l.is_array()) local.set(kind, l);
        }
    }
    out.set("local", local);
    return json_reply(std::move(out));
}

HandlerResult media_file(Context& ctx) {
    auto hit = find_media_file(ctx.services().paths().data, ctx.me().id, ctx.path_param("fid"));
    if (!hit) return std::unexpected(http_error(404, "No such file"));
    app::RawReply r;
    r.content_type = hit->second;
    r.headers = {{"X-Content-Type-Options", "nosniff"}, {"Cache-Control", "private, max-age=86400"},
                 {"Content-Security-Policy", "default-src 'none'; sandbox"}};
    r.body = app::FileBody{hit->first, true};
    return r;
}

HandlerResult v1_transcriptions(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        app::Services& svc = ctx.services();
        auto caller = guard(ctx, nullptr);
        if (!caller) return std::unexpected(caller.error());
        if (!ctx.header("content-type").value_or("").starts_with("multipart/form-data"))
            return std::unexpected(http_error(400, "Send multipart/form-data with a 'file' field."));
        auto form = ctx.form({}, kSttMaxUploadMb * 1024 * 1024);
        if (!form) return std::unexpected(form.error());
        if (form->files.size() > 1 || form->fields.size() > 20)
            return std::unexpected(http_error(400, "Too many files or fields in the form."));
        auto field = [&](std::string_view name) -> std::string {
            for (const auto& [k, v] : form->fields)
                if (k == name) return v;
            return {};
        };
        const app::UploadedFile* up = nullptr;
        for (const auto& f : form->files)
            if (f.field == "file") up = &f;
        if (up == nullptr) return std::unexpected(http_error(400, "The 'file' field is required."));
        const std::string fmt = field("response_format").empty() ? std::string("json") : field("response_format");
        if (fmt != "json" && fmt != "text" && fmt != "verbose_json" && fmt != "srt" && fmt != "vtt")
            return std::unexpected(http_error(400, "response_format must be json, text, verbose_json, srt or vtt."));
        const std::string lang = from_u32(std::u32string_view(to_u32(py_strip(field("language"), true, true))).substr(0, 8));
        const std::string model = field("model");
        if (auto ok = check_key_model(caller->key, media_model(svc, "stt", model)); !ok) return std::unexpected(ok.error());
        auto eng = speech_engine(svc);
        const Json r = resolve(svc, "stt", model.find("::") != std::string::npos ? std::optional<std::string_view>(model) : std::nullopt);
        if (!r.truthy()) return std::unexpected(http_error(503, "No speech-to-text model is set up. Download one in Settings -> Voice & images."));
        auto data = fs::read_file(up->temp_path, kSttMaxUploadMb * 1024 * 1024 + 1);
        if (!data) return std::unexpected(http_error(400, "The 'file' field is required."));
        const double cap = stt_cap(svc);
        const std::string prompt = from_u32(std::u32string_view(to_u32(field("prompt"))).substr(0, 1000));
        Json result;
        if (r["source"].str() == "remote") {
            // Forwarded as sent (Python). Deliberate hardening: a probe-able clip over the cap is refused here too, and
            // when the endpoint reports no duration the probed length is charged (25 tokens per second).
            auto info_a = probe_seconds(svc, *data, cap);   // in the sandboxed child
            if (!info_a && info_a.error().code == "limit") return std::unexpected(app::to_http_error(info_a.error()));
            auto t = remote_transcribe(svc, r, *data, up->filename, lang, prompt, {});
            if (!t) return std::unexpected(app::to_http_error(t.error()));
            result = *t;
            if (!result["duration"].is_number() && info_a) result.set("duration", std::round(*info_a * 1000) / 1000);
        } else {
        if (!eng) return std::unexpected(http_error(503, "No speech-to-text model is set up. Download one in Settings -> Voice & images."));
        auto pcm = decode_capped(svc, *data, cap);
        if (!pcm) return std::unexpected(app::to_http_error(pcm.error()));
        const double seconds = std::round(pcm->seconds() * 1000) / 1000;
        if (pcm->samples.empty()) {
            result = Json::object({{"text", ""}, {"language", lang.empty() ? Json() : Json(lang)}, {"segments", Json::array()},
                                   {"duration", 0.0}});
        } else {
            auto wav = media::write_wav(*pcm);
            if (!wav) return std::unexpected(http_error(500, "Internal Server Error"));
            const std::string wav_s(wav->begin(), wav->end());
            auto t = eng->transcribe(r, wav_s, lang, prompt, {});
            if (!t) return std::unexpected(app::to_http_error(t.error()));
            result = *t;
            result.set("duration", seconds);
            if (!result["language"].truthy()) result.set("language", lang.empty() ? Json() : Json(lang));
        }
        }
        result.set("model", r["id"]);
        record_stt(svc, caller->principal, result, &info);
        const std::string text = result["text"].str();
        if (fmt == "text") {
            app::RawReply out;
            out.content_type = "text/plain; charset=utf-8";
            out.body = text;
            return out;
        }
        if (fmt == "srt" || fmt == "vtt") {
            Json segs = result["segments"].truthy() ? result["segments"]
                                                    : jarr({Json::object({{"start", 0}, {"end", result["duration"].truthy() ? result["duration"] : Json(0)},
                                                                                 {"text", text}})});
            app::RawReply out;
            out.content_type = fmt == "vtt" ? "text/vtt; charset=utf-8" : "application/x-subrip";
            out.body = shapes::subtitles(segs, fmt);
            return out;
        }
        if (fmt == "verbose_json") {
            Json segs = Json::array();
            std::int64_t i = 0;
            for (const auto& s : result["segments"].items()) {
                Json seg = Json::object({{"id", i++}});
                for (const auto& [k, v] : s.members()) seg.set(k, v);
                segs.push_back(std::move(seg));
            }
            return json_reply(Json::object({{"task", "transcribe"}, {"language", result["language"]}, {"duration", result["duration"]},
                                            {"text", text}, {"segments", segs}}));
        }
        return json_reply(Json::object({{"text", text}}));
    });
}

HandlerResult v1_speech(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto parsed = ctx.json_object();   // a 422 for the body is logged, as Python's middleware does
        if (!parsed) return std::unexpected(parsed.error());
        const Json body = std::move(*parsed);
        app::Services& svc = ctx.services();
        auto caller = guard(ctx, &body);
        if (!caller) return std::unexpected(caller.error());
        const Json& input = body["input"];
        if (!input.is_string()) return std::unexpected(http_error(400, "input (string) is required."));
        double speed = 1.0;
        if (body["speed"].truthy()) {
            const Json& s = body["speed"];
            if (s.is_number() && !s.is_bool()) speed = s.double_or(1.0);
            else if (s.is_string()) {
                auto d = text::parse_double(text::trim(s.str()));
                if (!d) return std::unexpected(http_error(400, "speed must be a number."));
                speed = *d;
            } else if (s.is_bool()) {
                speed = 1.0;
            } else {
                return std::unexpected(http_error(400, "speed must be a number."));
            }
        }
        const std::string wanted = body["model"].truthy() ? py_str(body["model"]) : std::string();
        const std::string voice = body["voice"].truthy() ? py_str(body["voice"]) : std::string();
        if (std::ranges::find(kSpeechModels, std::string_view(wanted)) != std::end(kSpeechModels)) {
            if (auto speech = svc.find<feat_audio3d::SpeechService>()) {
                if (auto ok = check_key_model(caller->key, wanted); !ok) return std::unexpected(ok.error());
                auto wav = speech->speak(caller->principal, wanted, input.str(), voice, 600);
                if (!wav) return std::unexpected(app::to_http_error(wav.error()));
                app::RawReply out;
                out.content_type = "audio/wav";
                out.headers = {{"X-Content-Type-Options", "nosniff"}};
                out.body = std::move(*wav);
                return out;
            }
        }
        if (auto ok = check_key_model(caller->key, media_model(svc, "tts", wanted)); !ok) return std::unexpected(ok.error());
        const std::string text = py_strip(input.str(), true, true);
        if (text.empty()) return std::unexpected(http_error(400, "Nothing to say: input is empty."));
        if (text::utf8_length(text) > kMaxTtsChars)
            return std::unexpected(http_error(400, std::format("Input is longer than {} characters; send it in parts.", kMaxTtsChars)));
        speed = std::clamp(std::isfinite(speed) && speed != 0 ? speed : 1.0, 0.25, 4.0);
        auto eng = speech_engine(svc);
        const Json r = resolve(svc, "tts", wanted.find("::") != std::string::npos ? std::optional<std::string_view>(wanted) : std::nullopt);
        if (!r.truthy()) return std::unexpected(http_error(503, "No text-to-speech model is set up. Download one in Settings -> Voice & images."));
        const Json v = voice_for(r, voice);
        const std::string vs = v.is_string() ? v.str() : std::string();
        const std::string fmt = body["response_format"].truthy() ? py_str(body["response_format"]) : std::string();
        Result<std::pair<std::string, std::string>> audio = fail("unavailable", "No text-to-speech model is set up. Download one in Settings -> Voice & images.", 503);
        if (r["source"].str() == "remote") {
            audio = remote_speech(svc, r, text, vs, fmt, speed, {});
        } else {
            if (fmt != "" && fmt != "wav" && fmt != "pcm")
                return std::unexpected(http_error(400, "The local speech engine produces wav or pcm only."));
            if (eng) audio = eng->speech(r, text, vs, fmt, speed, {});
        }
        if (!audio) return std::unexpected(app::to_http_error(audio.error()));
        record(svc, caller->principal, r["id"].is_string() ? r["id"].str() : std::string("tts"),
               stats_of(std::nullopt, static_cast<std::int64_t>(text::utf8_length(input.str())), std::nullopt), 0, &info);
        app::RawReply out;
        out.content_type = audio->second;
        out.headers = {{"X-Content-Type-Options", "nosniff"}};
        out.body = std::move(audio->first);
        return out;
    });
}

HandlerResult v1_embeddings(Context& ctx) {
    return logged(ctx, [&](LogInfo& info) -> HandlerResult {
        auto parsed = ctx.json_object();   // a 422 for the body is logged, as Python's middleware does
        if (!parsed) return std::unexpected(parsed.error());
        const Json body = std::move(*parsed);
        app::Services& svc = ctx.services();
        auto caller = guard(ctx, &body);
        if (!caller) return std::unexpected(caller.error());
        Json texts = body["input"].is_string() ? jarr({body["input"]}) : body["input"];
        bool ok = texts.is_array() && texts.size() > 0;
        for (const auto& t : texts.items()) ok = ok && t.is_string();
        if (!ok) return std::unexpected(http_error(400, "input must be a string or a list of strings (token arrays are not supported)."));
        bool small = texts.size() <= kMaxEmbedInputs;
        for (const auto& t : texts.items()) small = small && text::utf8_length(t.str()) <= kMaxEmbedChars;
        if (!small) return std::unexpected(http_error(400, "At most 512 inputs of up to 32000 characters each."));
        std::string model = body["model"].truthy() ? py_str(body["model"]) : std::string();
        if (model.empty()) {
            const Json s = svc.settings().settings()["embedding_model"];
            model = s.truthy() ? py_str(s) : std::string(kDefaultEmbedding);
        }
        if (model.find("::") == std::string::npos) model = "builtin::" + model;
        if (auto k = check_key_model(caller->key, model); !k) return std::unexpected(k.error());
        std::vector<std::string> all;
        for (const auto& t : texts.items()) all.push_back(t.str());
        auto vecs = svc.embeddings().embed(model, all, "passage", {});
        if (!vecs) {
            const Error& e = vecs.error();
            if (e.code == "not_found" || e.code == "invalid") return std::unexpected(http_error(404, e.message));
            if (e.code == "unavailable") return std::unexpected(http_error(503, e.message));
            return std::unexpected(http_error(502, "Embedding failed: RuntimeError"));
        }
        const bool b64 = body["encoding_format"].is_string() && body["encoding_format"].str() == "base64";
        std::int64_t tokens = 0;
        for (const auto& t : all) tokens += std::max<std::int64_t>(1, static_cast<std::int64_t>(text::utf8_length(t) / 4));
        record(svc, caller->principal, model, stats_of(tokens, std::nullopt, std::nullopt), 0, &info);
        Json data = Json::array();
        std::int64_t i = 0;
        for (const auto& v : *vecs) {
            Json emb;
            if (b64) {
                std::string raw;
                raw.reserve(v.size() * 4);
                for (float x : v) {
                    const auto bits = std::bit_cast<std::uint32_t>(x);
                    for (int b = 0; b < 4; ++b) raw.push_back(static_cast<char>((bits >> (8 * b)) & 0xFFU));
                }
                emb = encoding::base64_encode(raw);
            } else {
                emb = Json::array();
                for (float x : v) emb.push_back(Json(static_cast<double>(x)));
            }
            data.push_back(Json::object({{"object", "embedding"}, {"index", i++}, {"embedding", std::move(emb)}}));
        }
        return json_reply(Json::object({{"object", "list"}, {"model", model},
                                        {"usage", Json::object({{"prompt_tokens", tokens}, {"total_tokens", tokens}})}, {"data", data}}));
    });
}

// ---- what this package offers feat_audio3d (features/media engine().transcribe and server._v1_record)
class MediaEngineImpl final : public feat_audio3d::MediaEngine {
public:
    explicit MediaEngineImpl(app::Services& svc) : svc_(svc) {}
    Result<Json> transcribe(std::span<const std::uint8_t> wav, std::string_view, std::stop_token stop) override {
        auto t = transcribe_wav(svc_, wav, stop);
        if (!t) return t;
        return Json::object({{"text", (*t)["text"]}, {"model", (*t)["model"]}, {"duration", (*t)["duration"]}});
    }
    bool stt_available() override {
        const Json r = resolve(svc_, "stt", std::nullopt);
        return r.truthy() && (r["source"].str() == "remote" || speech_engine(svc_) != nullptr);
    }
    void unload_all() noexcept override {
        if (auto eng = speech_engine(svc_)) eng->unload_all();
    }

private:
    app::Services& svc_;
};

class UsageRecorderImpl final : public feat_audio3d::UsageRecorder {
public:
    explicit UsageRecorderImpl(app::Services& svc) : svc_(svc) {}
    void record(const app::Principal& principal, std::string_view model_id, const Json& stats, std::int64_t tool_calls) noexcept override {
        app::GenerationStats s;
        auto i = [&](std::string_view k) { return stats[k].is_number() ? std::optional<std::int64_t>(stats[k].int_or(0)) : std::nullopt; };
        auto d = [&](std::string_view k) { return stats[k].is_number() ? std::optional<double>(stats[k].double_or(0)) : std::nullopt; };
        s.prompt_tokens = i("prompt_tokens");
        s.cached_tokens = i("cached_tokens");
        s.output_tokens = i("output_tokens");
        s.tps = d("tps");
        s.ttft = d("ttft");
        s.elapsed = d("elapsed");
        s.finish_reason = stats["finish_reason"].string_or("");
        v1_record(svc_, principal, model_id.empty() ? std::string_view("media") : model_id, s, tool_calls);
    }

private:
    app::Services& svc_;
};

}   // namespace

Result<Json> transcribe_wav(app::Services& svc, std::span<const std::uint8_t> wav, std::stop_token stop) {
    auto eng = speech_engine(svc);
    const Json r = resolve(svc, "stt", std::nullopt);
    if (!r.truthy() || (r["source"].str() != "remote" && !eng))
        return fail("unavailable", "No speech-to-text model is set up. Download one in Settings -> Voice & images.", 503);
    const std::string data(wav.begin(), wav.end());
    auto pcm = decode_capped(svc, data, stt_cap(svc));
    if (!pcm) return std::unexpected(pcm.error());
    const double seconds = std::round(pcm->seconds() * 1000) / 1000;
    Json out;
    if (r["source"].str() == "remote") {
        auto t = remote_transcribe(svc, r, data, "clip.wav", {}, {}, stop);
        if (!t) return t;
        out = *t;
        if (!out["duration"].is_number()) out.set("duration", seconds);   // charged by the measured length
    } else if (pcm->samples.empty()) {
        out = Json::object({{"text", ""}, {"language", Json()}, {"segments", Json::array()}, {"duration", 0.0}});
    } else {
        auto w = media::write_wav(*pcm);
        if (!w) return std::unexpected(w.error());
        auto t = eng->transcribe(r, std::string(w->begin(), w->end()), {}, {}, stop);
        if (!t) return t;
        out = *t;
        out.set("duration", seconds);
    }
    out.set("model", r["id"]);
    return out;
}

void record_stt(app::Services& svc, const app::Principal& p, const Json& result, LogInfo* info) {
    const double dur = result["duration"].is_number() ? result["duration"].double_or(0) : 0.0;
    const std::string model = result["model"].truthy() ? py_str(result["model"]) : std::string("media");
    record(svc, p, model, stats_of(shapes::stt_tokens(dur), std::nullopt, dur), 0, info);
}

// ------------------------------------------------------------------------------------------------ files
Result<std::string> save_media_file(std::string_view data_dir, std::string_view user, std::string_view data, std::string_view ext) {
    if (std::ranges::find(kExts, ext) == std::end(kExts)) return fail("invalid", std::format("Refusing to store a .{} file.", ext), 400);
    const std::string dir = media_root(data_dir) + "/" + shapes::safe_user(user);
    if (auto st = fs::create_directories(dir); !st) return std::unexpected(st.error());
    const std::string fid = ids::token_urlsafe(18);
    if (auto st = fs::write_file_atomic(std::format("{}/{}.{}", dir, fid, ext), data, 0600); !st) return std::unexpected(st.error());
    return fid;
}

std::optional<std::pair<std::string, std::string>> find_media_file(std::string_view data_dir, std::string_view user,
                                                                   std::string_view fid) {
    if (!shapes::valid_file_id(fid)) return std::nullopt;
    const std::string dir = media_root(data_dir) + "/" + shapes::safe_user(user);
    for (auto ext : kExts) {
        const std::string path = std::format("{}/{}.{}", dir, fid, ext);
        std::error_code ec;
        if (stdfs::is_regular_file(path, ec)) return std::pair<std::string, std::string>{path, std::string(shapes::media_type(ext))};
    }
    return std::nullopt;
}

std::int64_t cleanup_media(std::string_view data_dir, double days, double now) {
    if (!(days > 0)) return 0;
    const stdfs::path root = media_root(data_dir);
    std::error_code ec;
    if (!stdfs::is_directory(root, ec)) return 0;
    const double cutoff = now - days * 86400;
    std::int64_t n = 0;
    for (const auto& user : stdfs::directory_iterator(root, ec)) {
        std::error_code e2;
        if (!user.is_directory(e2) || user.is_symlink(e2)) continue;
        for (const auto& f : stdfs::directory_iterator(user.path(), e2)) {
            std::error_code e3;
            if (!f.is_regular_file(e3) || f.is_symlink(e3)) continue;
            const auto mtime = stdfs::last_write_time(f.path(), e3);
            if (e3) continue;
            // mtime as seconds since the epoch: the file clock's now() anchors it to the wall clock.
            const double age = std::chrono::duration<double>(stdfs::file_time_type::clock::now() - mtime).count();
            const double t = clock::now_unix() - age;
            if (t < cutoff && stdfs::remove(f.path(), e3)) ++n;
        }
    }
    return n;
}

Json maintenance_media(app::Services& svc) {
    const Json v = svc.settings().settings()["retention_days"];
    double days = 28;
    if (v.is_number()) days = v.double_or(0);
    else if (v.is_string()) days = text::parse_double(v.str()).value_or(28);
    else if (v.is_null()) days = 0;
    return Json::object({{"media_files_deleted", cleanup_media(svc.paths().data, days, clock::now_unix())}});
}

// features/media.py IMAGE_TOOL + _tool_generate_image: the generate_image agent tool. The images come from the
// ImageMaker that feat_imagegen provides (looked up per call: it is installed after this feature); without one the
// tool is hidden (available = _image_ready).
namespace {
constexpr std::string_view kImageTool = R"({"type": "function", "function": {"name": "generate_image",
  "description": "Generate an image from a text description. Returns a link to the image, which is shown to the user.",
  "parameters": {"type": "object", "properties": {
    "prompt": {"type": "string", "description": "Detailed description of the image to create."},
    "size": {"type": "string", "description": "Optional size like 1024x1024."},
    "negative_prompt": {"type": "string", "description": "Optional: what to avoid (local models with guidance only)."},
    "seed": {"type": "integer", "description": "Optional seed for a reproducible image."}}, "required": ["prompt"]}}})";

Status register_image_tool(app::Services& svc) {
    auto schema = Json::parse(kImageTool);
    if (!schema) return std::unexpected(schema.error());
    app::ToolDef t;
    t.schema = std::move(*schema);
    t.label = "Generate image";
    t.kind = app::ToolKind::extra;
    t.read_only = true;
    t.needs_approval = false;
    t.host = false;
    t.available = [&svc](const app::RunContext&) {
        auto maker = svc.find<feat_audio3d::ImageMaker>();
        return maker && maker->available();
    };
    t.handler = [&svc](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        auto maker = svc.find<feat_audio3d::ImageMaker>();
        if (!maker) return app::ToolResult{"Error: No image model is set up.", Json(), false};
        app::Principal who = run.principal() != nullptr ? *run.principal() : app::local_owner();
        if (run.principal() == nullptr && !run.user().empty()) who.id = run.user();   // user = ctx.user or "owner"
        Json req = Json::object();
        const Json a = args.is_object() ? args : Json::object();
        for (const char* k : {"prompt", "size", "negative_prompt", "seed"}) req.set(k, a[k]);
        if (!a["size"].truthy()) req.set("size", Json());   // args.get("size") or None
        auto rows = maker->generate_request(who, req, run.stop_token());
        if (!rows) return app::ToolResult{"Error: " + rows.error().message, Json(), false};
        if (!rows->is_array() || rows->size() == 0) return app::ToolResult{"Error: The image engine finished but wrote no image.", Json(), false};
        Json images = Json::array();
        for (const auto& r : rows->items())
            images.push_back(Json::object({{"url", r["url"]}, {"prompt", a["prompt"]}}));
        return app::ToolResult{"Generated image: " + py_str((*rows)[std::size_t{0}]["url"]), Json::object({{"images", images}}), false};
    };
    return svc.tools().add(std::move(t));
}
}   // namespace

Status install_media(app::Routes& routes, app::Services& svc) {
    (void)register_image_tool(svc);   // a build without the agent has no tool registry to add to, as in feat_workspace
    if (auto st = provide_local_speech(svc); !st) return st;
    if (auto st = svc.provide<feat_audio3d::MediaEngine>(std::make_shared<MediaEngineImpl>(svc)); !st) return st;
    if (auto st = svc.provide<feat_audio3d::UsageRecorder>(std::make_shared<UsageRecorderImpl>(svc)); !st) return st;
    if (auto st = routes.get("/api/media/status", media_status); !st) return st;
    if (auto st = routes.get("/api/media/files/{fid}", media_file); !st) return st;
    if (auto st = routes.post("/v1/audio/transcriptions", v1_transcriptions, app::RouteOptions{.max_body = kSttMaxUploadMb * 1024 * 1024}); !st) return st;
    if (auto st = routes.post("/v1/audio/speech", v1_speech); !st) return st;
    return routes.post("/v1/embeddings", v1_embeddings);
}

}   // namespace astrala::feat_apicompat

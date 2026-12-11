// /v1/chat/completions input audio: `input_audio` parts (kept as "audio_in" by openai_messages) become audio for a
// model that hears it, else a marked transcript charged like /v1/audio/transcriptions.
// Python matched: astrala/audioin.py (v1_prepare, native), server.py (v1_chat's audioin step).
// Clip decoding is feat_audio3d's audioin::normalize (sniffed, probed in the sandboxed child and capped before any
// sample is decoded); the limits (4 clips per message, 8 per request, 25 MB per clip) are checked before that and
// before the provider is called.
#include <filesystem>
#include <format>

#include "apicompat_internal.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"

namespace astrala::feat_apicompat {

namespace ai = feat_audio3d::audioin;
using app::http_error;

namespace {

// audioin.native: the model takes audio itself (llamacpp / lmstudio / custom / openai providers that report it).
bool hears(app::Services& svc, std::string_view model_id) {
    const auto sep = model_id.find("::");
    if (model_id.empty() || sep == std::string_view::npos) return false;
    auto prov = svc.models().provider(model_id.substr(0, sep));
    if (!prov) return false;
    const std::string_view kind = prov->kind();
    if (kind != "llamacpp" && kind != "lmstudio" && kind != "custom" && kind != "openai") return false;
    return prov->request_features(model_id.substr(sep + 2)).contains("audio");
}

}   // namespace

std::expected<void, app::HttpError> v1_prepare_audio(app::Services& svc, Json& messages, std::string_view model_id,
                                                     const app::Principal& principal) {
    std::size_t total = 0;
    for (const auto& m : messages.items()) total += m["audio_in"].is_array() ? m["audio_in"].size() : (m["audio_in"].truthy() ? 1 : 0);
    if (total == 0) {
        if (auto* all = messages.mutable_items())
            for (auto& m : *all) m.erase("audio_in");
        return {};
    }
    if (total > ai::kMaxClipsPerRequest)
        return std::unexpected(http_error(400, std::format("At most {} audio parts per request.", ai::kMaxClipsPerRequest)));
    const bool native = hears(svc, model_id);
    const std::filesystem::path work = std::filesystem::path(svc.paths().runtime) / "apicompat";
    auto* all = messages.mutable_items();
    if (all == nullptr) return {};
    for (auto& msg : *all) {
        const Json items = msg["audio_in"].is_array() ? msg["audio_in"] : Json::array();
        msg.erase("audio_in");
        if (items.size() == 0) continue;
        if (items.size() > ai::kMaxClipsPerMessage)
            return std::unexpected(http_error(400, std::format("At most {} audio parts per message.", ai::kMaxClipsPerMessage)));
        std::vector<std::string> blocks;
        for (const auto& it : items.items()) {
            const std::string b64 = it.is_object() && it["data"].truthy() ? py_str(it["data"]) : std::string();
            if (b64.empty()) return std::unexpected(http_error(400, "input_audio.data is required (base64)."));
            if (b64.size() > ai::kMaxUploadMb * 1024 * 1024 * 4 / 3 + 16)
                return std::unexpected(http_error(413, std::format("An audio part is larger than {} MB.", ai::kMaxUploadMb)));
            auto raw = encoding::base64_decode(b64);
            if (!raw) return std::unexpected(http_error(400, "input_audio.data is not valid base64."));
            const std::vector<std::uint8_t> bytes(raw->begin(), raw->end());
            const auto fmt = ai::sniff(bytes);
            auto norm = ai::normalize(work, bytes, fmt.value_or(""));
            if (!norm) return std::unexpected(app::to_http_error(norm.error()));
            if (native) {
                const std::string wav(norm->wav.begin(), norm->wav.end());
                Json* audio = msg.find_mutable("audio");
                const Json url = "data:audio/wav;base64," + encoding::base64_encode(wav);
                if (audio == nullptr || !audio->is_array()) msg.set("audio", jarr({url}));
                else audio->push_back(url);
                continue;
            }
            auto r = transcribe_wav(svc, norm->wav, {});
            if (!r) {
                if (r.error().status == 503)
                    return std::unexpected(http_error(400, "This model cannot take audio and no speech-to-text model is set up."));
                return std::unexpected(app::to_http_error(r.error()));
            }
            record_stt(svc, principal, *r, nullptr);
            blocks.push_back(ai::transcript_block("audio", norm->seconds, (*r)["text"].string_or("")));
        }
        if (!blocks.empty()) {
            const std::string text = msg["content"].truthy() ? py_str(msg["content"]) : std::string();
            if (!text.empty()) blocks.push_back(text);
            std::string joined;
            for (std::size_t i = 0; i < blocks.size(); ++i) joined += (i ? "\n\n" : "") + blocks[i];
            msg.set("content", joined);
        }
    }
    return {};
}

}   // namespace astrala::feat_apicompat

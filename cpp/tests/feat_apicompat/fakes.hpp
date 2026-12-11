// Test doubles for the apicompat package: a model seam (no provider, no network), a speech engine and embeddings.
#pragma once

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <stop_token>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "apicompat_internal.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "astrala/media/audio.hpp"
#include "support.hpp"

namespace apitest {

using namespace astrala;

// One model "fake::m" (and an embedding model "fake::e"). The reply depends on the last user message: "tool" gives
// a tool call; otherwise reasoning "r" then text "Hello from fake". Usage 5 in, 3 out.
// Model output that tries to end an NDJSON line and add its own: raw LF, CRLF, "}\n{", a forged done line, U+2028.
inline constexpr std::string_view kNdjsonForgery = "x\n}\n{\"done\":true}\r\n{\"error\":\"forged\"}\n\xE2\x80\xA8" "end";

class FakeModels final : public feat_apicompat::Models {
public:
    Json list_models() override {
        return Json::parse(R"([{"id": "fake::m", "provider": "fake", "context": 4096},
                               {"id": "fake::e", "provider": "fake", "embedding": true}])").value_or(Json());
    }
    std::string resolve(std::string_view wanted) override {
        return wanted == "fake::m" || wanted == "fake::e" || wanted == "m" ? std::string(wanted == "m" ? "fake::m" : wanted) : std::string(wanted);
    }
    std::string default_or_active() override { return "fake::m"; }
    bool has_provider(std::string_view id) override { return id == "fake"; }
    std::optional<Json> model_entry(std::string_view id) override {
        for (const auto& m : list_models().items())
            if (m["id"].str() == id) return m;
        return std::nullopt;
    }
    bool supports_vision(std::string_view) override { return false; }
    std::optional<std::int64_t> context_size(std::string_view) override { return std::nullopt; }
    Json loaded_public() override { return Json::array(); }
    Json sampling(std::string_view) override { return Json::object(); }
    std::expected<std::optional<std::int64_t>, app::HttpError> context_arg(std::string_view, const Json&) override {
        return std::optional<std::int64_t>{};
    }
    void stream(std::string_view, const app::ChatRequest& request, const app::StreamOptions&, const app::ProviderSink& sink,
                std::stop_token stop) override {
        ++calls;
        {
            std::lock_guard lock(mu);
            last_messages = request.messages;
            last_params = request.params;
        }
        std::string last;
        for (const auto& m : request.messages.items())
            if (m["role"].str() == "user") last = m["content"].is_string() ? m["content"].str() : std::string();
        app::ProviderEvent e;
        if (last.find("slow") != std::string::npos || last.find("fail") != std::string::npos ||
            last.find("forge") != std::string::npos) {
            // Streams one piece, then waits (for release() or the stop token) before finishing: the first frame must
            // reach the client while the model is still generating, and a client that leaves must stop it.
            e.kind = app::ProviderEvent::Kind::text;
            e.text = last.find("forge") == std::string::npos ? std::string("first")
                     : last.find("ndjson") != std::string::npos
                         ? std::string(kNdjsonForgery)
                         : std::string("a\n\ndata: [DONE]\n\nevent: message_stop\r\ndata: {}");
            if (!sink(e)) {
                ++saw_stop;
                return;
            }
            if (last.find("fail") != std::string::npos) {
                app::ProviderEvent err;
                err.kind = app::ProviderEvent::Kind::error;
                err.text = "upstream broke";
                (void)sink(err);
                return;
            }
            if (last.find("slow") != std::string::npos) {
                ++waiting;
                std::unique_lock lock(gate_mu);
                const bool released = gate_cv.wait_for(lock, stop, std::chrono::seconds(10), [&] { return open_gate; });
                --waiting;
                if (!released || stop.stop_requested()) {
                    ++saw_stop;
                    return;   // a cancelled provider reports no usage
                }
            }
            e.text = " second";
            if (!sink(e)) {
                ++saw_stop;
                return;
            }
        } else if (last.find("tool") != std::string::npos) {
            e.kind = app::ProviderEvent::Kind::tool_call;
            e.call_id = "call_1";
            e.call_name = "list_dir";
            e.arguments = Json::object({{"path", "."}});
            (void)sink(e);
        } else {
            e.kind = app::ProviderEvent::Kind::reasoning;
            e.text = "r";
            (void)sink(e);
            e.kind = app::ProviderEvent::Kind::text;
            e.text = "Hello from fake";
            (void)sink(e);
        }
        app::ProviderEvent d;
        d.kind = app::ProviderEvent::Kind::done;
        d.stats.prompt_tokens = 5;
        d.stats.output_tokens = 3;
        d.stats.finish_reason = "stop";
        (void)sink(d);
    }
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>& texts, std::stop_token) override {
        return std::vector<std::vector<float>>(texts.size(), std::vector<float>{0.6F, 0.8F});
    }
    void release() {
        {
            std::lock_guard lock(gate_mu);
            open_gate = true;
        }
        gate_cv.notify_all();
    }
    std::atomic<int> calls{0}, waiting{0}, saw_stop{0};
    std::mutex mu;
    Json last_messages;
    Json last_params;
    std::mutex gate_mu;
    std::condition_variable_any gate_cv;
    bool open_gate = false;
};

// A local speech engine: transcribes to "fake words", speaks one second of silence as WAV.
class FakeSpeech final : public feat_apicompat::SpeechEngine {
public:
    Json resolve(std::string_view kind, std::string_view) override {
        if (kind == "image") return Json();
        return Json::object({{"source", "local"}, {"id", std::string("local::fake-") + std::string(kind)},
                             {"voices", Json::parse(R"(["af_heart", "bf_x"])").value_or(Json())}});
    }
    Result<Json> transcribe(const Json&, std::string_view wav, std::string_view, std::string_view, std::stop_token) override {
        ++transcribed;
        last_wav_bytes = wav.size();
        return Json::object({{"text", "fake words"}, {"language", "en"},
                             {"segments", Json::parse(R"([{"start": 0, "end": 1.0, "text": "fake words"}])").value_or(Json())}});
    }
    Result<std::pair<std::string, std::string>> speech(const Json&, std::string_view, std::string_view voice, std::string_view fmt,
                                                       double, std::stop_token) override {
        last_voice = std::string(voice);
        media::Pcm pcm;
        pcm.rate = 16000;
        pcm.channels = 1;
        pcm.samples.assign(16000, 0.0F);
        auto wav = media::write_wav(pcm);
        if (!wav) return std::unexpected(wav.error());
        return std::pair{std::string(wav->begin(), wav->end()), std::string(fmt == "pcm" ? "audio/pcm" : "audio/wav")};
    }
    bool loaded(std::string_view) override { return false; }
    Json local_models(std::string_view) override { return Json::array(); }
    void unload_all() noexcept override {}
    std::atomic<int> transcribed{0};
    std::size_t last_wav_bytes = 0;
    std::string last_voice;
};

class FakeEmbeddings final : public app::Embeddings {
public:
    Result<std::vector<std::vector<float>>> embed(std::string_view model, const std::vector<std::string>& texts, std::string_view,
                                                  std::stop_token) override {
        if (model.find("missing") != std::string_view::npos) return fail("not_found", "Unknown embedding model.");
        return std::vector<std::vector<float>>(texts.size(), std::vector<float>{1.0F, -2.5F, 0.25F});
    }
    Json available() const override { return Json::array(); }
};

// A mono 16-bit WAV of `seconds` of a quiet tone at 16 kHz.
inline std::string tone_wav(double seconds, std::uint32_t rate = 16000) {
    media::Pcm pcm;
    pcm.rate = rate;
    pcm.channels = 1;
    const auto n = static_cast<std::size_t>(seconds * rate);
    pcm.samples.resize(n);
    for (std::size_t i = 0; i < n; ++i) pcm.samples[i] = 0.1F * static_cast<float>(std::sin(static_cast<double>(i) * 0.05));
    auto w = media::write_wav(pcm);
    return w ? std::string(w->begin(), w->end()) : std::string();
}

// A multipart/form-data body. Each part: (name, filename or "", value).
inline std::string multipart(std::string_view boundary, const std::vector<std::tuple<std::string, std::string, std::string>>& parts) {
    std::string b;
    for (const auto& [name, file, value] : parts) {
        b += "--" + std::string(boundary) + "\r\nContent-Disposition: form-data; name=\"" + name + "\"";
        if (!file.empty()) b += "; filename=\"" + file + "\"\r\nContent-Type: audio/wav";
        b += "\r\n\r\n" + value + "\r\n";
    }
    b += "--" + std::string(boundary) + "--\r\n";
    return b;
}

}   // namespace apitest

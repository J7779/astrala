// Audio as input to a chat: clip upload (sniffed, probed and capped before decoding, re-encoded as 16 kHz mono WAV),
// storage per account, transcripts, retention sweep, and what a chat turn gets (audio part or marked transcript).
// Python reference: astrala/audioin.py, astrala/features/audioin.py.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/feat_audio3d/audio3d.hpp"
#include "common.hpp"

namespace astrala::feat_audio3d::audioin {

inline constexpr double kMinSeconds = 0.1;
inline constexpr std::uint64_t kMaxAccountBytes = 512ULL * 1024 * 1024;
inline constexpr int kRecorderSeconds = 180;
inline constexpr int kTokensPerSecond = 25;
inline constexpr double kGraceSeconds = 24 * 3600;
inline constexpr double kUsedMargin = 300;
inline constexpr double kSweepEvery = 900;
inline constexpr double kUserSweepEvery = 600;
inline constexpr std::string_view kFormats[] = {"wav", "mp3", "flac", "ogg", "m4a", "aiff", "caf"};

// sniff, Normalized, normalize, transcript_block and the clip limits: the public header.
[[nodiscard]] std::string clean_name(std::string_view name);
[[nodiscard]] std::int64_t estimate_tokens(double seconds);
[[nodiscard]] Json public_clip(const Json& row);
// audioin.gguf_has_audio: clip.has_audio_encoder from a projector's GGUF header (cached by path and mtime).
[[nodiscard]] bool gguf_has_audio(const stdfs::path& path);

class Clips final : public AudioInput {
public:
    Clips(app::Services& svc, Storage storage);
    [[nodiscard]] Result<Json> store(std::string_view user, std::span<const std::uint8_t> wav, std::string_view name,
                                     std::string_view fmt, double seconds);
    [[nodiscard]] std::optional<Json> get(std::string_view user, std::string_view cid);
    bool remove(std::string_view user, std::string_view cid);
    // audioin.sweep; `user` limits it to one account.
    std::int64_t sweep(std::optional<double> at = std::nullopt, std::optional<std::string> user = std::nullopt,
                       double grace = kGraceSeconds, double used_margin = kUsedMargin);
    // audioin.native: llama.cpp from /props modalities when loaded, else the preset's mmproj GGUF header; LM Studio /
    // custom / OpenAI from the provider's request features.
    [[nodiscard]] bool native(std::string_view model_id);

    void attach(Json& message, const Json& ui_message, std::string_view user, bool audio_ok, bool mark_used,
                Json& info) override;
    [[nodiscard]] Json turn_event(const Json& info) const override;
    [[nodiscard]] const Storage& storage() const noexcept { return storage_; }

private:
    app::Services& svc_;
    Storage storage_;
};

}   // namespace astrala::feat_audio3d::audioin

// The two audio upload pipelines. Matches astrala/audioin.py (normalize) and astrala/audiogen.py (prepare_reference),
// same checks, same messages, same HTTP statuses.
#include <astrala/media/audio.hpp>

#include <cmath>
#include <format>

namespace astrala::media {
namespace {

constexpr double kQuietDb = -42.0;          // prepare_reference: rms_db < -42 -> too quiet
constexpr double kMaxClipped = 0.005;       // fraction of samples above 0.995
constexpr float kPeakTarget = 0.89f;        // about -1 dBFS
constexpr std::size_t kAudioInMaxBytes = 25u * 1024 * 1024;   // audioin.MAX_UPLOAD_MB

double round2(double x) noexcept { return py_round(x, 2); }

}   // namespace

Result<NormalizedClip> audioin_normalize(Bytes data, double max_seconds) {
    const auto fmt = sniff_audio_in(data);
    if (fmt == "webm")
        return fail("unsupported",
                    "WebM/Opus cannot be decoded on this server (no ffmpeg). The browser converts recordings to WAV; "
                    "convert this file to WAV, MP3, FLAC or M4A.", 415);
    if (!fmt) return fail("unsupported", "Not an audio file this server can read (WAV, MP3, FLAC, OGG/Vorbis, M4A, AIFF, CAF).", 415);
    auto pcm = decode_audio(data, kSttRate, 1, {.max_input_bytes = kAudioInMaxBytes, .max_seconds = max_seconds});
    if (!pcm) {
        if (pcm.error().code == "limit") return fail("limit", pcm.error().message + std::format(" The limit is {:.0f} s.", max_seconds), 413);
        return fail("unsupported", std::format("Could not decode this audio ({}).", pcm.error().message), 415);
    }
    const double seconds = pcm->seconds();
    if (seconds < kAudioInMinSeconds) return fail("invalid", "The audio is empty.", 400);
    if (seconds > max_seconds)
        return fail("limit", std::format("The audio is {:.0f} s long; the limit is {:.0f} s.", seconds, max_seconds), 413);
    auto wav = write_wav(*pcm);
    if (!wav) return std::unexpected(wav.error());
    return NormalizedClip{.wav = std::move(*wav), .seconds = round2(seconds)};
}

Result<PreparedReference> prepare_reference(Bytes data) {
    if (data.empty()) return fail("invalid", "The file is empty.", 400);
    if (data.size() > kRefMaxUploadBytes) return fail("limit", "The recording is too large (15 MB at most).", 413);
    if (!sniff_audio_any(data)) return fail("unsupported", "This is not an audio file (WAV, MP3, FLAC, OGG, M4A or AIFF).", 415);
    auto pcm = decode_audio(data, kRefRate, 1, {.max_input_bytes = kRefMaxUploadBytes, .max_seconds = kRefMaxRawSeconds});
    if (!pcm) {
        if (pcm.error().code == "limit")
            return fail("invalid", "The recording is longer than 180 s. Trim it to 5-60 s of speech.", 400);
        return fail("unsupported", "Could not decode this audio. Send WAV, MP3, FLAC or M4A.", 415);
    }
    std::vector<float>& a = pcm->samples;
    if (static_cast<double>(a.size()) / kRefRate > kRefMaxRawSeconds)
        return fail("invalid", "The recording is longer than 180 s. Trim it to 5-60 s of speech.", 400);
    const Levels raw = levels(a, kRefRate);
    const Range keep = trim_silence(a, kRefRate);
    std::vector<float> t(a.begin() + static_cast<std::ptrdiff_t>(keep.begin), a.begin() + static_cast<std::ptrdiff_t>(keep.end));
    const Levels st = levels(t, kRefRate);
    if (st.seconds < kRefMinSeconds)
        return fail("invalid", std::format("Only {:.1f} s of speech after trimming silence; record at least {:.0f} s "
                                           "(10-30 s works best).", st.seconds, kRefMinSeconds), 400);
    if (st.seconds > kRefMaxSeconds)
        return fail("invalid", std::format("{:.0f} s of speech; use at most {:.0f} s (10-30 s works best).", st.seconds,
                                           kRefMaxSeconds), 400);
    if (st.rms_db < kQuietDb)
        return fail("invalid", std::format("The recording is very quiet ({:.0f} dBFS). Move closer to the microphone.", st.rms_db), 400);
    if (clipped_fraction(t) > kMaxClipped)
        return fail("invalid", "The recording is clipped (too loud, distorted). Record again a little further away.", 400);
    normalize_peak(t, kPeakTarget);
    PreparedReference out;
    out.stats.levels = levels(t, kRefRate);
    out.stats.raw_seconds = raw.seconds;
    out.stats.trimmed = round2(raw.seconds - out.stats.levels.seconds);
    out.stats.level_before_db = st.rms_db;
    auto wav = write_wav(Pcm{.rate = kRefRate, .channels = 1, .samples = std::move(t)});
    if (!wav) return std::unexpected(wav.error());
    out.wav = std::move(*wav);
    return out;
}

}   // namespace astrala::media

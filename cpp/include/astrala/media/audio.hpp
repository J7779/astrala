// Audio: probing and decoding through AudioToolbox from memory (no temporary files, no afconvert child), a strict
// WAV reader/writer of our own, AAC .m4a encoding, resampling, and the level/silence utilities of the app.
// Python reference: astrala/media.py (wav_bytes, decode_audio, STT_RATE), astrala/audioin.py (normalize, limits),
// astrala/audiogen.py (read_wav, stats, trim_silence, prepare_reference, decode_any, afconvert m4a twin).
//
// Hostile media: the WAV reader is ours; every other container is parsed and decoded by Apple's AudioToolbox
// inside the calling process (see probe_main.cpp for running it in a short-lived child).
#pragma once

#include <astrala/base/result.hpp>
#include <astrala/media/sniff.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace astrala::media {

inline constexpr std::uint32_t kAudioMaxRate = 384'000;
inline constexpr std::uint32_t kAudioMaxChannels = 8;
inline constexpr std::size_t kAudioMaxInputBytes = 25u * 1024 * 1024;   // audioin.MAX_UPLOAD_MB
inline constexpr double kAudioMaxSeconds = 300.0;                       // audioin.MAX_SECONDS
inline constexpr std::size_t kWavMaxChunks = 4096;                      // chunks walked in one RIFF file

struct AudioLimits {
    std::size_t max_input_bytes = kAudioMaxInputBytes;
    double max_seconds = kAudioMaxSeconds;   // enforced on the header AND while decoding (lying headers)
};

// Interleaved float32 samples in [-1, 1] (not clipped by decoding).
struct Pcm {
    std::uint32_t rate = 0;
    std::uint16_t channels = 0;
    std::vector<float> samples;
    [[nodiscard]] std::size_t frames() const noexcept { return channels ? samples.size() / channels : 0; }
    [[nodiscard]] double seconds() const noexcept { return rate ? static_cast<double>(frames()) / rate : 0.0; }
};

struct AudioInfo {
    Kind container = Kind::unknown;
    std::string codec;            // "lpcm", "aac", "mp3", "flac", "opus", "vorbis", "alac", or the 4CC
    double sample_rate = 0;
    std::uint32_t channels = 0;
    std::uint64_t frames = 0;     // as the header says (may be an estimate for MP3)
    double seconds = 0;
};

// Container, codec, rate, channels and duration without decoding samples. "unsupported" (415) for containers
// AudioToolbox cannot read here (WebM); "limit" (413) when the header duration or input size is over the limits.
[[nodiscard]] Result<AudioInfo> probe_audio(Bytes data, const AudioLimits& limits = {});

// Decode to float32 at `rate` with `channels` (1 = mean of all channels; 2 = stereo, mono duplicated).
// WAV goes through read_wav + resample; everything else through ExtAudioFile on memory callbacks.
// The duration cap is enforced while samples arrive, so a header that under-reports the length cannot grow memory
// past max_seconds * rate * channels floats.
[[nodiscard]] Result<Pcm> decode_audio(Bytes data, std::uint32_t rate, std::uint16_t channels,
                                       const AudioLimits& limits = {});

// Strict RIFF/WAVE reader: PCM 8/16/24/32-bit, IEEE float 32/64, WAVE_FORMAT_EXTENSIBLE of those. Every chunk must
// lie inside the buffer; one fmt and one data chunk; native rate and channels. 16-bit scales by 1/32768 (as numpy).
[[nodiscard]] Result<Pcm> read_wav(Bytes data, const AudioLimits& limits = {});

enum class WavFormat : std::uint8_t { pcm16, pcm24, float32 };
// RIFF/WAVE bytes. pcm16 matches media.wav_bytes exactly (clip to [-1, 1], * 32767, truncate toward zero).
[[nodiscard]] Result<std::vector<std::uint8_t>> write_wav(const Pcm& pcm, WavFormat format = WavFormat::pcm16);

// AAC-LC in an MPEG-4 (.m4a) container through ExtAudioFile on memory callbacks (replaces `afconvert -f m4af -d aac`).
// bitrate 0 = the encoder's default for the rate/channels (what afconvert uses).
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_m4a_aac(const Pcm& pcm, std::uint32_t bitrate = 0);

// Sample-rate conversion with AudioConverter (mastering quality). Same channel count.
[[nodiscard]] Result<Pcm> resample(const Pcm& pcm, std::uint32_t rate);
// Mean of the channels (audiogen.read_wav's downmix).
[[nodiscard]] Pcm to_mono(const Pcm& pcm);

// ---- signal utilities on mono samples (audiogen.py) ----
struct Levels {
    double seconds = 0;   // rounded to 3 decimals, as audiogen.stats
    double rms_db = -120; // dBFS, rounded to 0.1
    double peak_db = -120;
};
// audiogen.stats: an empty signal gives {0, -120, -120}.
[[nodiscard]] Levels levels(std::span<const float> mono, std::uint32_t rate) noexcept;
// Unrounded RMS and peak in dBFS (floor 1e-6, i.e. -120 dB).
[[nodiscard]] double rms_dbfs(std::span<const float> mono) noexcept;
[[nodiscard]] double peak_dbfs(std::span<const float> mono) noexcept;
// Fraction of samples with |x| > threshold (audiogen: 0.995).
[[nodiscard]] double clipped_fraction(std::span<const float> mono, float threshold = 0.995f) noexcept;
struct Range {
    std::size_t begin = 0;
    std::size_t end = 0;
};
// audiogen.trim_silence: 20 ms frames, threshold max(loudest - 40 dB, -55 dB), 150 ms padding. Returns the kept
// sample range (begin == end when nothing is loud; the whole signal when there are fewer than 3 frames).
[[nodiscard]] Range trim_silence(std::span<const float> mono, std::uint32_t rate) noexcept;
// Scale so the peak is `target` (audiogen: 0.89, about -1 dBFS). Silence is left alone.
void normalize_peak(std::span<float> mono, float target = 0.89f) noexcept;
// Scale so the RMS is `target_db` dBFS, then limit the peak to 1.0. Silence is left alone.
void normalize_rms(std::span<float> mono, double target_db) noexcept;

// Python's round(x, digits) (correctly rounded from the exact binary value, ties to even).
[[nodiscard]] double py_round(double x, int digits) noexcept;

// ---- the two upload pipelines ----
inline constexpr std::uint32_t kSttRate = 16000;          // media.STT_RATE / audioin.RATE
inline constexpr double kAudioInMinSeconds = 0.1;          // audioin.MIN_SECONDS
inline constexpr std::uint32_t kRefRate = 24000;           // audiogen.REF_RATE
inline constexpr std::size_t kRefMaxUploadBytes = 15u * 1024 * 1024;   // audiogen.MAX_UPLOAD_MB
inline constexpr double kRefMaxRawSeconds = 180.0;         // audiogen.MAX_RAW_SECONDS
inline constexpr double kRefMinSeconds = 5.0;              // audiogen.MIN_REF_SECONDS
inline constexpr double kRefMaxSeconds = 60.0;             // audiogen.MAX_REF_SECONDS

struct NormalizedClip {
    std::vector<std::uint8_t> wav;   // 16 kHz mono 16-bit
    double seconds = 0;              // rounded to 0.01
};
// audioin.normalize: sniff, refuse WebM (415), decode to 16 kHz mono, 0.1 s <= duration <= max_seconds.
[[nodiscard]] Result<NormalizedClip> audioin_normalize(Bytes data, double max_seconds = kAudioMaxSeconds);

struct ReferenceStats {
    Levels levels;               // of the normalised result
    std::uint32_t rate = kRefRate;
    double raw_seconds = 0;
    double trimmed = 0;          // seconds removed, rounded to 0.01
    double level_before_db = 0;  // RMS after trimming, before normalising
};
struct PreparedReference {
    std::vector<std::uint8_t> wav;
    ReferenceStats stats;
};
// audiogen.prepare_reference: size/sniff checks, decode to 24 kHz mono, trim silence, length/level/clipping
// checks with the same messages, peak-normalise to 0.89.
[[nodiscard]] Result<PreparedReference> prepare_reference(Bytes data);

}   // namespace astrala::media

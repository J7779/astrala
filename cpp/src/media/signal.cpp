// Level and silence utilities. Matches astrala/audiogen.py (stats, trim_silence, prepare_reference's clipping test
// and peak normalisation). Python computes in float32 numpy; this code accumulates in double (results agree after
// the same rounding within 0.1 dB, and trim boundaries within one 20 ms frame; see tests/media/audio_test.cpp).
#include <astrala/media/audio.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>

namespace astrala::media {
namespace {

constexpr double kFloorAmp = 1e-6;   // audiogen: max(x, 1e-6) before log10
constexpr double kFrameSeconds = 0.02, kPadSeconds = 0.15, kRangeDb = 40.0, kFloorDb = -55.0;

}   // namespace

Pcm to_mono(const Pcm& pcm) {
    if (pcm.channels <= 1) return pcm;
    Pcm out{.rate = pcm.rate, .channels = 1, .samples = std::vector<float>(pcm.frames())};
    for (std::size_t f = 0; f < out.samples.size(); ++f) {
        float sum = 0.0f;
        for (std::size_t c = 0; c < pcm.channels; ++c) sum += pcm.samples[f * pcm.channels + c];
        out.samples[f] = sum / static_cast<float>(pcm.channels);
    }
    return out;
}

double py_round(double x, int digits) noexcept {
    // Python's round(x, n): correctly rounded from the exact binary value, which is what std::to_chars does.
    std::array<char, 64> buf{};
    const auto r = std::to_chars(buf.data(), buf.data() + buf.size(), x, std::chars_format::fixed, digits);
    if (r.ec != std::errc{}) return x;
    double out = x;
    std::from_chars(buf.data(), r.ptr, out);
    return out;
}

namespace {

double rms(std::span<const float> a) noexcept {
    if (a.empty()) return 0.0;
    double s = 0.0;
    for (const float x : a) s += static_cast<double>(x) * static_cast<double>(x);
    return std::sqrt(s / static_cast<double>(a.size()));
}

double peak(std::span<const float> a) noexcept {
    double p = 0.0;
    for (const float x : a) p = std::max(p, std::fabs(static_cast<double>(x)));
    return p;
}

double db(double amp) noexcept { return 20.0 * std::log10(std::max(amp, kFloorAmp)); }

}   // namespace

double rms_dbfs(std::span<const float> mono) noexcept { return db(rms(mono)); }
double peak_dbfs(std::span<const float> mono) noexcept { return db(peak(mono)); }

Levels levels(std::span<const float> mono, std::uint32_t rate) noexcept {
    if (mono.empty() || rate == 0) return {};
    return {.seconds = py_round(static_cast<double>(mono.size()) / rate, 3),
            .rms_db = py_round(rms_dbfs(mono), 1),
            .peak_db = py_round(peak_dbfs(mono), 1)};
}

double clipped_fraction(std::span<const float> mono, float threshold) noexcept {
    if (mono.empty()) return 0.0;
    std::size_t n = 0;
    for (const float x : mono) n += std::fabs(x) > threshold ? 1u : 0u;
    return static_cast<double>(n) / static_cast<double>(mono.size());
}

Range trim_silence(std::span<const float> mono, std::uint32_t rate) noexcept {
    const auto frame = std::max<std::size_t>(1, static_cast<std::size_t>(rate * kFrameSeconds));
    const std::size_t n = mono.size() / frame;
    if (n < 3) return {0, mono.size()};
    double loudest = -1e300;
    for (std::size_t i = 0; i < n; ++i) loudest = std::max(loudest, db(rms(mono.subspan(i * frame, frame))));
    const double thr = std::max(loudest - kRangeDb, kFloorDb);
    std::optional<std::size_t> first, last;
    for (std::size_t i = 0; i < n; ++i) {
        if (db(rms(mono.subspan(i * frame, frame))) > thr) {
            if (!first) first = i;
            last = i;
        }
    }
    if (!first) return {0, 0};
    const auto pad = static_cast<std::size_t>(kPadSeconds * rate);
    const std::size_t b = *first * frame > pad ? *first * frame - pad : 0;
    const std::size_t e = std::min(mono.size(), (*last + 1) * frame + pad);
    return {b, e};
}

void normalize_peak(std::span<float> mono, float target) noexcept {
    const double p = peak(mono);
    if (p <= 0.0) return;
    const auto g = static_cast<float>(static_cast<double>(target) / p);
    for (float& x : mono) x *= g;
}

void normalize_rms(std::span<float> mono, double target_db) noexcept {
    const double r = rms(mono);
    if (r <= 0.0) return;
    double g = std::pow(10.0, target_db / 20.0) / r;
    const double p = peak(mono) * g;
    if (p > 1.0) g /= p;
    for (float& x : mono) x = static_cast<float>(static_cast<double>(x) * g);
}

}   // namespace astrala::media

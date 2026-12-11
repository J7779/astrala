// RIFF/WAVE reading and writing of our own. Matches astrala/media.py (wav_bytes: 16-bit mono/stereo, clip, *32767,
// truncation) and astrala/audiogen.py (read_wav: int16 / 32768). Stricter than Python's `wave` module: every chunk
// must be inside the buffer and inside the RIFF size, exactly one fmt chunk before exactly one data chunk.
#include "detail.hpp"

#include <astrala/media/audio.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>

namespace astrala::media {
namespace {

using detail::has_at;
using detail::le16;
using detail::le32;
using detail::slice;

constexpr std::uint16_t kFormatPcm = 1, kFormatFloat = 3, kFormatExtensible = 0xFFFE;
constexpr std::string_view kGuidTail("\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71", 14);

auto bad(std::string_view what) { return fail("parse", std::format("Not a valid WAV file ({}).", what), 415); }

struct Fmt {
    std::uint16_t tag = 0, channels = 0, block = 0, bits = 0;
    std::uint32_t rate = 0;
};

Result<Fmt> parse_fmt(Bytes c) {
    if (c.size() < 16) return bad("short fmt chunk");
    Fmt f{.tag = *le16(c, 0), .channels = *le16(c, 2), .block = *le16(c, 12), .bits = *le16(c, 14), .rate = *le32(c, 4)};
    if (f.tag == kFormatExtensible) {
        const auto cb = le16(c, 16);
        if (!cb || *cb < 22 || c.size() < 40) return bad("short extensible fmt");
        const auto sub = le16(c, 24);
        if (!sub || !has_at(c, 26, kGuidTail)) return bad("unknown sub-format");
        f.tag = *sub;
    }
    if (f.tag != kFormatPcm && f.tag != kFormatFloat) return fail("unsupported", "This WAV encoding is not supported.", 415);
    if (f.channels == 0 || f.channels > kAudioMaxChannels) return bad("channel count");
    if (f.rate == 0 || f.rate > kAudioMaxRate) return bad("sample rate");
    const bool pcm_ok = f.tag == kFormatPcm && (f.bits == 8 || f.bits == 16 || f.bits == 24 || f.bits == 32);
    const bool float_ok = f.tag == kFormatFloat && (f.bits == 32 || f.bits == 64);
    if (!pcm_ok && !float_ok) return bad("sample size");
    if (f.block != f.channels * (f.bits / 8)) return bad("block alignment");
    return f;
}

float sample(Bytes s, const Fmt& f) noexcept {   // s has exactly bits/8 bytes
    switch (f.bits) {
        case 8: return (static_cast<float>(s[0]) - 128.0f) / 128.0f;
        case 16: return static_cast<float>(static_cast<std::int16_t>(*le16(s, 0))) / 32768.0f;
        case 24: {
            const std::uint32_t u = *detail::le24(s, 0);
            const auto v = static_cast<std::int32_t>(u << 8) >> 8;   // sign-extend
            return static_cast<float>(v) / 8388608.0f;
        }
        case 32:
            if (f.tag == kFormatFloat) return std::bit_cast<float>(*le32(s, 0));
            return static_cast<float>(static_cast<double>(static_cast<std::int32_t>(*le32(s, 0))) / 2147483648.0);
        case 64: {
            const std::uint64_t lo = *le32(s, 0), hi = *le32(s, 4);
            return static_cast<float>(std::bit_cast<double>((hi << 32) | lo));
        }
        default: return 0.0f;
    }
}

void put16(std::vector<std::uint8_t>& o, std::uint16_t v) {
    o.push_back(static_cast<std::uint8_t>(v & 0xFF));
    o.push_back(static_cast<std::uint8_t>(v >> 8));
}
void put32(std::vector<std::uint8_t>& o, std::uint32_t v) {
    for (int s = 0; s < 32; s += 8) o.push_back(static_cast<std::uint8_t>((v >> s) & 0xFF));
}
void put_tag(std::vector<std::uint8_t>& o, std::string_view t) {
    for (const char c : t) o.push_back(static_cast<std::uint8_t>(c));
}

}   // namespace

Result<Pcm> read_wav(Bytes data, const AudioLimits& limits) {
    if (data.size() > limits.max_input_bytes) return fail("limit", "The audio file is too large.", 413);
    if (!has_at(data, 0, "RIFF") || !has_at(data, 8, "WAVE")) return bad("no RIFF/WAVE header");
    const std::uint32_t riff = *le32(data, 4);
    if (riff < 4 || std::size_t{riff} > data.size() - 8) return bad("RIFF size");
    const Bytes body = data.subspan(12, std::size_t{riff} - 4);
    std::optional<Fmt> fmt;
    std::optional<Bytes> pcm;
    std::size_t off = 0, chunks = 0;
    while (off + 8 <= body.size()) {
        if (++chunks > kWavMaxChunks) return bad("too many chunks");
        const std::uint32_t n = *le32(body, off + 4);
        const auto c = slice(body, off + 8, n);
        if (!c) return bad("chunk runs past the end");
        if (has_at(body, off, "fmt ")) {
            if (fmt) return bad("two fmt chunks");
            auto f = parse_fmt(*c);
            if (!f) return std::unexpected(f.error());
            fmt = *f;
        } else if (has_at(body, off, "data")) {
            if (!fmt) return bad("data before fmt");
            if (pcm) return bad("two data chunks");
            pcm = *c;
        }
        off += 8 + std::size_t{n} + (n & 1u);
    }
    if (!fmt) return bad("no fmt chunk");
    if (!pcm) return bad("no data chunk");
    const std::size_t frames = pcm->size() / fmt->block;   // a partial last frame is dropped
    if (static_cast<double>(frames) / fmt->rate > limits.max_seconds)
        return fail("limit", std::format("The audio is longer than {:.0f} s.", limits.max_seconds), 413);
    Pcm out{.rate = fmt->rate, .channels = fmt->channels, .samples = {}};
    const std::size_t width = fmt->bits / 8u;
    out.samples.resize(frames * fmt->channels);
    for (std::size_t i = 0; i < out.samples.size(); ++i) out.samples[i] = sample(pcm->subspan(i * width, width), *fmt);
    return out;
}

Result<std::vector<std::uint8_t>> write_wav(const Pcm& pcm, WavFormat format) {
    if (pcm.channels == 0 || pcm.channels > kAudioMaxChannels || pcm.rate == 0 || pcm.rate > kAudioMaxRate)
        return fail("invalid", "Invalid sample rate or channel count.", 400);
    const std::uint16_t bits = format == WavFormat::pcm16 ? 16 : format == WavFormat::pcm24 ? 24 : 32;
    const std::uint16_t block = static_cast<std::uint16_t>(pcm.channels * (bits / 8));
    const std::size_t frames = pcm.frames();
    std::size_t bytes = 0;
    if (__builtin_mul_overflow(frames, std::size_t{block}, &bytes) || bytes > 0xFFFF'FFFFu - 64)
        return fail("limit", "The audio is too long for a WAV file.", 413);
    std::vector<std::uint8_t> o;
    o.reserve(44 + bytes + 1);
    put_tag(o, "RIFF");
    put32(o, static_cast<std::uint32_t>(36 + bytes + (bytes & 1u)));
    put_tag(o, "WAVEfmt ");
    put32(o, 16);
    put16(o, format == WavFormat::float32 ? kFormatFloat : kFormatPcm);
    put16(o, pcm.channels);
    put32(o, pcm.rate);
    put32(o, pcm.rate * block);
    put16(o, block);
    put16(o, bits);
    put_tag(o, "data");
    put32(o, static_cast<std::uint32_t>(bytes));
    for (std::size_t i = 0; i < frames * pcm.channels; ++i) {
        const float x = pcm.samples[i];
        const float c = std::isnan(x) ? 0.0f : std::clamp(x, -1.0f, 1.0f);
        switch (format) {
            case WavFormat::pcm16: put16(o, static_cast<std::uint16_t>(static_cast<std::int16_t>(c * 32767.0f))); break;
            case WavFormat::pcm24: {
                const auto v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<double>(c) * 8388607.0));
                for (int s = 0; s < 24; s += 8) o.push_back(static_cast<std::uint8_t>((v >> s) & 0xFF));
                break;
            }
            case WavFormat::float32: put32(o, std::bit_cast<std::uint32_t>(c)); break;
        }
    }
    if (bytes & 1u) o.push_back(0);
    return o;
}

}   // namespace astrala::media

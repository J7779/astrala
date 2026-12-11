// Audio probing/decoding from memory, AAC .m4a encoding and resampling off macOS, through FFmpeg's C libraries
// (libavformat demuxers/muxer on memory I/O, libavcodec decoders and the AAC encoder, libswresample). The counterpart
// of audio_codec.cpp (AudioToolbox), with the same API, limits, error codes and messages; the error detail in
// parentheses is FFmpeg's error text instead of an OSStatus four-character code.
#include "detail.hpp"

#include <astrala/media/audio.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <format>
#include <memory>
#include <mutex>
#include <optional>

namespace astrala::media {
namespace {

constexpr std::size_t kChunkFrames = 4096;
constexpr std::size_t kMaxEncodedBytes = 256u * 1024 * 1024;   // m4a output ceiling
constexpr int kIoBuffer = 64 * 1024;

std::string av_text(int err) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buf{};
    if (av_strerror(err, buf.data(), buf.size()) < 0) return std::format("error {}", err);
    return std::string(buf.data());
}

auto av_fail(std::string_view what, int err, std::string code = "parse", int status = 415) {
    return fail(std::move(code), std::format("{} ({}).", what, av_text(err)), status);
}

// FFmpeg's demuxer for each container we let it read (the sniffed kind decides; FFmpeg's own probing is not used).
const char* demuxer_for(Kind k) noexcept {
    switch (k) {
        case Kind::mp3: return "mp3";
        case Kind::m4a: return "mp4";
        case Kind::flac: return "flac";
        case Kind::ogg: return "ogg";
        case Kind::aiff: return "aiff";
        case Kind::caf: return "caf";
        default: return nullptr;
    }
}

std::string codec_name(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_AAC: return "aac";
        case AV_CODEC_ID_MP3: return "mp3";
        case AV_CODEC_ID_FLAC: return "flac";
        case AV_CODEC_ID_OPUS: return "opus";
        case AV_CODEC_ID_VORBIS: return "vorbis";
        case AV_CODEC_ID_ALAC: return "alac";
        default: break;
    }
    const AVCodecDescriptor* d = avcodec_descriptor_get(id);
    if (d != nullptr && std::string_view(d->name).starts_with("pcm_")) return "lpcm";
    return d != nullptr ? std::string(d->name) : std::string("????");
}

// ---- memory I/O (C API boundary: the opaque pointer is our own object) ----

struct MemIn {
    Bytes in;
    std::size_t pos = 0;
};

int mem_read(void* opaque, std::uint8_t* buf, int size) {
    auto* m = static_cast<MemIn*>(opaque);
    if (m->pos >= m->in.size()) return AVERROR_EOF;
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(std::max(size, 0)), m->in.size() - m->pos);
    std::ranges::copy(m->in.subspan(m->pos, n), buf);
    m->pos += n;
    return static_cast<int>(n);
}

std::int64_t mem_seek(void* opaque, std::int64_t offset, int whence) {
    auto* m = static_cast<MemIn*>(opaque);
    const auto size = static_cast<std::int64_t>(m->in.size());
    if ((whence & AVSEEK_SIZE) != 0) return size;
    std::int64_t base = 0;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = static_cast<std::int64_t>(m->pos); break;
        case SEEK_END: base = size; break;
        default: return AVERROR(EINVAL);
    }
    if (offset > size || offset < -size) return AVERROR(EINVAL);
    const std::int64_t to = base + offset;
    if (to < 0 || to > size) return AVERROR(EINVAL);
    m->pos = static_cast<std::size_t>(to);
    return to;
}

struct MemOut {
    std::vector<std::uint8_t> out;
    std::size_t pos = 0;
    bool overflow = false;
};

int mem_write(void* opaque, const std::uint8_t* buf, int size) {
    auto* m = static_cast<MemOut*>(opaque);
    const auto n = static_cast<std::size_t>(std::max(size, 0));
    if (m->pos > kMaxEncodedBytes || n > kMaxEncodedBytes - m->pos) {
        m->overflow = true;
        return AVERROR(ENOSPC);
    }
    if (m->out.size() < m->pos + n) m->out.resize(m->pos + n, 0);
    std::ranges::copy(std::span(buf, n), m->out.begin() + static_cast<std::ptrdiff_t>(m->pos));
    m->pos += n;
    return static_cast<int>(n);
}

std::int64_t mem_out_seek(void* opaque, std::int64_t offset, int whence) {
    auto* m = static_cast<MemOut*>(opaque);
    const auto size = static_cast<std::int64_t>(m->out.size());
    if ((whence & AVSEEK_SIZE) != 0) return size;
    std::int64_t base = 0;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = static_cast<std::int64_t>(m->pos); break;
        case SEEK_END: base = size; break;
        default: return AVERROR(EINVAL);
    }
    const std::int64_t to = base + offset;
    if (to < 0 || to > static_cast<std::int64_t>(kMaxEncodedBytes)) return AVERROR(EINVAL);
    m->pos = static_cast<std::size_t>(to);
    return to;
}

struct IoFree {
    void operator()(AVIOContext* io) const noexcept {
        if (io == nullptr) return;
        av_freep(static_cast<void*>(&io->buffer));
        avio_context_free(&io);
    }
};
struct InputFree {
    void operator()(AVFormatContext* f) const noexcept { avformat_close_input(&f); }
};
struct OutputFree {
    void operator()(AVFormatContext* f) const noexcept { avformat_free_context(f); }
};
struct CodecCtxFree {
    void operator()(AVCodecContext* c) const noexcept { avcodec_free_context(&c); }
};
struct FrameFree {
    void operator()(AVFrame* f) const noexcept { av_frame_free(&f); }
};
struct PacketFree {
    void operator()(AVPacket* p) const noexcept { av_packet_free(&p); }
};
struct SwrFree {
    void operator()(SwrContext* s) const noexcept { swr_free(&s); }
};
using Io = std::unique_ptr<AVIOContext, IoFree>;
using CodecCtx = std::unique_ptr<AVCodecContext, CodecCtxFree>;
using Frame = std::unique_ptr<AVFrame, FrameFree>;
using Packet = std::unique_ptr<AVPacket, PacketFree>;
using Swr = std::unique_ptr<SwrContext, SwrFree>;

Io make_io(void* opaque, bool write, int (*rd)(void*, std::uint8_t*, int), int (*wr)(void*, const std::uint8_t*, int),
           std::int64_t (*sk)(void*, std::int64_t, int)) {
    auto* buf = static_cast<unsigned char*>(av_malloc(kIoBuffer));
    if (buf == nullptr) return {};
    Io io(avio_alloc_context(buf, kIoBuffer, write ? 1 : 0, opaque, rd, wr, sk));
    if (!io) av_free(buf);
    return io;
}

// iTunSMPB (Apple's gapless-playback note in .m4a/.mp3 files): " 00000000 PRIMING PADDING LENGTH ...", hexadecimal.
// The LENGTH field is the real number of frames (what AudioToolbox reports); nullopt when absent or malformed.
std::optional<std::int64_t> itunsmpb_length(const AVFormatContext& fmt, const AVStream& st) {
    const AVDictionaryEntry* e = av_dict_get(st.metadata, "iTunSMPB", nullptr, 0);
    if (e == nullptr) e = av_dict_get(fmt.metadata, "iTunSMPB", nullptr, 0);
    if (e == nullptr || e->value == nullptr) return std::nullopt;
    std::string_view v(e->value);
    std::array<std::int64_t, 4> f{};
    for (std::size_t i = 0; i < f.size(); ++i) {
        while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
        std::size_t n = 0;
        std::int64_t x = 0;
        while (n < v.size() && std::isxdigit(static_cast<unsigned char>(v[n])) != 0) {
            if (x > (INT64_MAX >> 4)) return std::nullopt;   // more than 63 bits
            const char c = v[n];
            const int d = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
            x = x * 16 + d;
            ++n;
        }
        if (n == 0) return std::nullopt;
        f[i] = x;
        v.remove_prefix(n);
    }
    if (f[3] <= 0) return std::nullopt;
    return f[3];
}

// FFmpeg reports damaged input on stderr by default; this library returns errors instead.
void quiet_ffmpeg() noexcept {
    static std::once_flag once;
    std::call_once(once, [] { av_log_set_level(AV_LOG_QUIET); });
}

// The source opened through FFmpeg (everything but WAV).
struct Opened {
    MemIn mem;
    Io io;
    std::unique_ptr<AVFormatContext, InputFree> fmt;
    int stream = -1;
    AVCodecParameters* par = nullptr;   // owned by fmt
    std::uint32_t rate = 0;
    std::uint32_t channels = 0;
    std::int64_t frames = 0;
    bool exact = false;   // frames came from the file's gapless note: decoded output is cut to it
};

Status open_source(Opened& o, Bytes data, Kind kind) {
    quiet_ffmpeg();
    const char* name = demuxer_for(kind);
    const AVInputFormat* ifmt = name != nullptr ? av_find_input_format(name) : nullptr;
    if (ifmt == nullptr) return fail("unsupported", "This audio container cannot be decoded here.", 415);
    o.mem.in = data;
    o.io = make_io(&o.mem, false, mem_read, nullptr, mem_seek);
    AVFormatContext* raw = avformat_alloc_context();
    if (!o.io || raw == nullptr) {
        avformat_free_context(raw);
        return fail("internal", "Out of memory.", 500);
    }
    raw->pb = o.io.get();
    raw->flags |= AVFMT_FLAG_CUSTOM_IO;
    raw->probesize = 5'000'000;
    // No references to other files or URLs are followed (an MP4 data reference, a playlist), whatever the data says.
    raw->protocol_whitelist = av_strdup("none");
    AVDictionary* opts = nullptr;
    (void)av_dict_set(&opts, "use_absolute_path", "0", 0);
    (void)av_dict_set(&opts, "enable_drefs", "0", 0);
    int rc = avformat_open_input(&raw, nullptr, ifmt, &opts);   // frees raw on failure
    av_dict_free(&opts);
    if (rc < 0) return av_fail("Could not read this audio", rc);
    o.fmt.reset(raw);
    rc = avformat_find_stream_info(o.fmt.get(), nullptr);
    if (rc < 0) return av_fail("Could not read the audio format", rc);
    rc = av_find_best_stream(o.fmt.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (rc < 0) return av_fail("Could not read the audio format", rc);
    o.stream = rc;
    const AVStream* st = o.fmt->streams[o.stream];
    o.par = st->codecpar;
    const int ch = o.par->ch_layout.nb_channels;
    if (ch <= 0 || static_cast<std::uint32_t>(ch) > kAudioMaxChannels || o.par->sample_rate <= 0 ||
        static_cast<std::uint32_t>(o.par->sample_rate) > kAudioMaxRate)
        return fail("parse", "The audio has an invalid rate or channel count.", 415);
    o.channels = static_cast<std::uint32_t>(ch);
    o.rate = static_cast<std::uint32_t>(o.par->sample_rate);
    // Length in frames: the stream's duration (edit lists applied), else the container's.
    std::int64_t frames = -1;
    if (st->duration != AV_NOPTS_VALUE && st->duration > 0)
        frames = av_rescale_q(st->duration, st->time_base, AVRational{1, o.par->sample_rate});
    else if (o.fmt->duration != AV_NOPTS_VALUE && o.fmt->duration > 0)
        frames = av_rescale_q(o.fmt->duration, AVRational{1, AV_TIME_BASE}, AVRational{1, o.par->sample_rate});
    if (frames < 0) return fail("parse", "Could not read the audio length.", 415);
    // Encoder priming and padding are not part of the length (AudioToolbox leaves them out too).
    if (const auto exact = itunsmpb_length(*o.fmt, *st); exact && *exact <= frames) {
        frames = *exact;
        o.exact = true;
    }
    o.frames = frames;
    return {};
}

Pcm convert_channels(Pcm in, std::uint16_t channels) {
    if (in.channels == channels) return in;
    Pcm mono = to_mono(in);
    if (channels == 1) return mono;
    Pcm out{.rate = mono.rate, .channels = 2, .samples = {}};
    out.samples.reserve(mono.samples.size() * 2);
    for (const float x : mono.samples) {
        out.samples.push_back(x);
        out.samples.push_back(x);
    }
    return out;
}

// A high-quality sample-rate converter (long windowed-sinc filter) to interleaved float at `out_rate`.
Swr make_swr(const AVChannelLayout& in_layout, AVSampleFormat in_fmt, int in_rate, int out_rate) {
    SwrContext* raw = nullptr;
    AVChannelLayout out_layout{};
    av_channel_layout_default(&out_layout, in_layout.nb_channels);
    // A layout FFmpeg does not know by order (unspecified, ambisonic, custom) is taken as its default for the count.
    AVChannelLayout in_copy{};
    if (in_layout.order == AV_CHANNEL_ORDER_NATIVE) (void)av_channel_layout_copy(&in_copy, &in_layout);
    else av_channel_layout_default(&in_copy, in_layout.nb_channels);
    const int rc = swr_alloc_set_opts2(&raw, &out_layout, AV_SAMPLE_FMT_FLT, out_rate, &in_copy, in_fmt, in_rate, 0, nullptr);
    av_channel_layout_uninit(&out_layout);
    av_channel_layout_uninit(&in_copy);
    Swr swr(raw);
    if (rc < 0 || !swr) return {};
    (void)av_opt_set_int(swr.get(), "filter_size", 64, 0);
    (void)av_opt_set_int(swr.get(), "phase_shift", 12, 0);
    (void)av_opt_set_double(swr.get(), "cutoff", 0.97, 0);
    (void)av_opt_set_int(swr.get(), "linear_interp", 1, 0);
    (void)av_opt_set_int(swr.get(), "exact_rational", 1, 0);
    (void)av_opt_set_double(swr.get(), "rematrix_maxval", 0.0, 0);
    if (swr_init(swr.get()) < 0) return {};
    return swr;
}

// Converts `in_frames` frames of `in` (nullptr: flush) and appends the output to `out`, refusing to grow past max_frames.
Status swr_append(SwrContext* swr, const std::uint8_t* const* in, int in_frames, std::uint32_t channels, std::vector<float>& out,
                  std::size_t max_frames, const std::function<Status()>& over) {
    const int room = swr_get_out_samples(swr, in_frames);
    if (room < 0) return fail("internal", "Resampling failed.", 500);
    std::vector<float> buf(static_cast<std::size_t>(room + 16) * channels);
    std::array<std::uint8_t*, 1> dst{reinterpret_cast<std::uint8_t*>(buf.data())};   // C API boundary: interleaved float bytes
    const int got = swr_convert(swr, dst.data(), room + 16, in, in_frames);
    if (got < 0) return fail("internal", "Resampling failed.", 500);
    if (out.size() / channels + static_cast<std::size_t>(got) > max_frames) return over();
    out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(got) * channels));
    return {};
}

}   // namespace

Result<AudioInfo> probe_audio(Bytes data, const AudioLimits& limits) {
    if (data.size() > limits.max_input_bytes) return fail("limit", "The audio file is too large.", 413);
    const Kind kind = sniff(data);
    if (kind == Kind::webm)
        return fail("unsupported", "WebM/Opus cannot be decoded on this server. Convert this file to WAV, MP3, FLAC or M4A.", 415);
    if (!is_audio_container(kind)) return fail("unsupported", "Not an audio file this server can read.", 415);
    AudioInfo info{.container = kind};
    if (kind == Kind::wav) {
        AudioLimits wl = limits;
        auto pcm = read_wav(data, wl);
        if (!pcm) return std::unexpected(pcm.error());
        info.codec = "lpcm";
        info.sample_rate = pcm->rate;
        info.channels = pcm->channels;
        info.frames = pcm->frames();
        info.seconds = pcm->seconds();
        return info;
    }
    Opened o;
    if (auto s = open_source(o, data, kind); !s) return std::unexpected(s.error());
    info.codec = codec_name(o.par->codec_id);
    info.sample_rate = o.rate;
    info.channels = o.channels;
    info.frames = static_cast<std::uint64_t>(o.frames);
    info.seconds = static_cast<double>(o.frames) / o.rate;
    if (info.seconds > limits.max_seconds)
        return fail("limit", std::format("The audio is {:.0f} s long; the limit is {:.0f} s.", info.seconds, limits.max_seconds), 413);
    return info;
}

Result<Pcm> decode_audio(Bytes data, std::uint32_t rate, std::uint16_t channels, const AudioLimits& limits) {
    if (rate == 0 || rate > kAudioMaxRate || (channels != 1 && channels != 2))
        return fail("invalid", "Invalid target rate or channel count.", 400);
    if (data.size() > limits.max_input_bytes) return fail("limit", "The audio file is too large.", 413);
    const Kind kind = sniff(data);
    if (kind == Kind::wav) {
        auto pcm = read_wav(data, limits);
        if (!pcm) return pcm;
        Pcm conv = convert_channels(std::move(*pcm), channels);
        if (conv.rate == rate) return conv;
        return resample(conv, rate);
    }
    if (kind == Kind::webm)
        return fail("unsupported", "WebM/Opus cannot be decoded on this server. Convert this file to WAV, MP3, FLAC or M4A.", 415);
    if (!is_audio_container(kind)) return fail("unsupported", "Not an audio file this server can read.", 415);
    Opened o;
    if (auto s = open_source(o, data, kind); !s) return std::unexpected(s.error());
    const double header_seconds = static_cast<double>(o.frames) / o.rate;
    if (header_seconds > limits.max_seconds)
        return fail("limit", std::format("The audio is {:.0f} s long; the limit is {:.0f} s.", header_seconds, limits.max_seconds), 413);
    const AVCodec* codec = avcodec_find_decoder(o.par->codec_id);
    if (codec == nullptr) return fail("parse", "This audio cannot be converted (no decoder).", 415);
    CodecCtx dec(avcodec_alloc_context3(codec));
    if (!dec) return fail("internal", "Out of memory.", 500);
    int rc = avcodec_parameters_to_context(dec.get(), o.par);
    if (rc < 0) return av_fail("This audio cannot be converted", rc);
    dec->thread_count = 1;
    rc = avcodec_open2(dec.get(), codec, nullptr);
    if (rc < 0) return av_fail("This audio cannot be converted", rc);
    const std::uint32_t sc = o.channels;
    // Cap while reading: never more than max_seconds of output, whatever the header said.
    const double cap_d = std::floor(limits.max_seconds * rate) + kChunkFrames;
    const auto max_frames = static_cast<std::size_t>(std::min(cap_d, 1e10));
    const auto too_long = [&]() -> Status {
        return fail("limit", std::format("The audio is longer than {:.0f} s.", limits.max_seconds), 413);
    };
    Pcm out{.rate = rate, .channels = static_cast<std::uint16_t>(sc), .samples = {}};
    Swr swr;
    Packet pkt(av_packet_alloc());
    Frame frame(av_frame_alloc());
    if (!pkt || !frame) return fail("internal", "Out of memory.", 500);
    const auto drain = [&]() -> Status {
        while (true) {
            const int r = avcodec_receive_frame(dec.get(), frame.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return {};
            if (r < 0) return av_fail("The audio is damaged", r);
            if (frame->ch_layout.nb_channels != static_cast<int>(sc) || frame->sample_rate != static_cast<int>(o.rate))
                return fail("parse", "The audio changes its format midway.", 415);
            if (!swr) {
                swr = make_swr(frame->ch_layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate, static_cast<int>(rate));
                if (!swr) return fail("parse", "This audio cannot be converted.", 415);
            }
            if (auto s = swr_append(swr.get(), frame->extended_data, frame->nb_samples, sc, out.samples, max_frames, too_long); !s)
                return s;
            av_frame_unref(frame.get());
        }
    };
    while (true) {
        rc = av_read_frame(o.fmt.get(), pkt.get());
        if (rc == AVERROR_EOF) break;
        if (rc < 0) return av_fail("The audio is damaged", rc);
        if (pkt->stream_index == o.stream) {
            rc = avcodec_send_packet(dec.get(), pkt.get());
            av_packet_unref(pkt.get());
            if (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_INVALIDDATA) return av_fail("The audio is damaged", rc);
            if (auto s = drain(); !s) return std::unexpected(s.error());
        } else {
            av_packet_unref(pkt.get());
        }
    }
    (void)avcodec_send_packet(dec.get(), nullptr);
    if (auto s = drain(); !s) return std::unexpected(s.error());
    if (swr) {
        if (auto s = swr_append(swr.get(), nullptr, 0, sc, out.samples, max_frames, too_long); !s) return std::unexpected(s.error());
    }
    if (o.exact) {   // the encoder's trailing padding is not audio
        const auto keep = static_cast<std::size_t>(std::ceil(static_cast<double>(o.frames) * rate / o.rate));
        if (out.frames() > keep) out.samples.resize(keep * sc);
    }
    return convert_channels(std::move(out), channels);
}

Result<Pcm> resample(const Pcm& pcm, std::uint32_t rate) {
    if (pcm.channels == 0 || pcm.channels > kAudioMaxChannels || pcm.rate == 0 || rate == 0 || rate > kAudioMaxRate)
        return fail("invalid", "Invalid sample rate or channel count.", 400);
    if (pcm.rate == rate || pcm.samples.empty()) {
        Pcm same = pcm;
        same.rate = rate;
        return same;
    }
    AVChannelLayout layout{};
    av_channel_layout_default(&layout, pcm.channels);
    Swr swr = make_swr(layout, AV_SAMPLE_FMT_FLT, static_cast<int>(pcm.rate), static_cast<int>(rate));
    av_channel_layout_uninit(&layout);
    if (!swr) return fail("internal", "No sample-rate converter.", 500);
    const double expect = std::ceil(static_cast<double>(pcm.frames()) * rate / pcm.rate);
    const auto max_frames = static_cast<std::size_t>(expect) + 2u * kChunkFrames;
    const auto too_much = []() -> Status { return fail("internal", "The resampler produced too much output.", 500); };
    Pcm out{.rate = rate, .channels = pcm.channels, .samples = {}};
    out.samples.reserve(static_cast<std::size_t>(expect) * pcm.channels);
    for (std::size_t f = 0; f < pcm.frames(); f += kChunkFrames) {
        const std::size_t n = std::min(kChunkFrames, pcm.frames() - f);
        const auto chunk = std::span(pcm.samples).subspan(f * pcm.channels, n * pcm.channels);
        // C API boundary: swresample takes interleaved float samples as bytes.
        const std::array<const std::uint8_t*, 1> src{reinterpret_cast<const std::uint8_t*>(chunk.data())};
        if (auto s = swr_append(swr.get(), src.data(), static_cast<int>(n), pcm.channels, out.samples, max_frames, too_much); !s)
            return std::unexpected(s.error());
    }
    if (auto s = swr_append(swr.get(), nullptr, 0, pcm.channels, out.samples, max_frames, too_much); !s)
        return std::unexpected(s.error());
    return out;
}

Result<std::vector<std::uint8_t>> encode_m4a_aac(const Pcm& pcm, std::uint32_t bitrate) {
    if (pcm.channels == 0 || pcm.channels > 2 || pcm.rate < 8000 || pcm.rate > 48000)
        return fail("invalid", "AAC needs 1 or 2 channels at 8-48 kHz.", 400);
    quiet_ffmpeg();
    if (pcm.samples.empty()) return fail("invalid", "No audio to encode.", 400);
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (codec == nullptr) return fail("internal", "No AAC encoder.", 500);
    CodecCtx enc(avcodec_alloc_context3(codec));
    if (!enc) return fail("internal", "Out of memory.", 500);
    enc->sample_rate = static_cast<int>(pcm.rate);
    av_channel_layout_default(&enc->ch_layout, pcm.channels);
    enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    enc->time_base = AVRational{1, static_cast<int>(pcm.rate)};
    enc->profile = AV_PROFILE_AAC_LOW;
    enc->thread_count = 1;
    enc->flags |= AV_CODEC_FLAG_BITEXACT;
    // The default (FFmpeg's encoder has no rate-dependent one): 1.8 bits per sample per channel, at most 256 kb/s
    // (about 40 kb/s for 22.05 kHz mono, 160 kb/s for 44.1 kHz stereo).
    const std::uint32_t def = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::lround(pcm.rate * 1.8)) * pcm.channels, 256'000);
    enc->bit_rate = bitrate > 0 ? bitrate : def;
    if (bitrate > 0 && (bitrate < 8000 || bitrate > 320'000 * pcm.channels))
        return fail("invalid", "The AAC encoder does not support this bit rate.", 400);

    MemOut mem;
    Io io = make_io(&mem, true, nullptr, mem_write, mem_out_seek);
    if (!io) return fail("internal", "Out of memory.", 500);
    AVFormatContext* raw = nullptr;
    int rc = avformat_alloc_output_context2(&raw, nullptr, "ipod", nullptr);   // .m4a: ftyp M4A
    if (rc < 0 || raw == nullptr) return av_fail("Could not start the .m4a file", rc, "internal", 500);
    const std::unique_ptr<AVFormatContext, OutputFree> mux(raw);
    mux->pb = io.get();
    mux->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_BITEXACT;
    if ((mux->oformat->flags & AVFMT_GLOBALHEADER) != 0) enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    rc = avcodec_open2(enc.get(), codec, nullptr);
    if (rc < 0) return av_fail("Could not start the AAC encoder", rc, "internal", 500);
    AVStream* st = avformat_new_stream(mux.get(), nullptr);
    if (st == nullptr) return fail("internal", "Out of memory.", 500);
    rc = avcodec_parameters_from_context(st->codecpar, enc.get());
    if (rc < 0) return av_fail("Could not start the .m4a file", rc, "internal", 500);
    st->time_base = enc->time_base;
    rc = avformat_write_header(mux.get(), nullptr);
    if (rc < 0) return av_fail("Could not start the .m4a file", rc, "internal", 500);

    Packet pkt(av_packet_alloc());
    Frame frame(av_frame_alloc());
    if (!pkt || !frame) return fail("internal", "Out of memory.", 500);
    const auto write_packets = [&]() -> int {
        while (true) {
            const int r = avcodec_receive_packet(enc.get(), pkt.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return 0;
            if (r < 0) return r;
            av_packet_rescale_ts(pkt.get(), enc->time_base, st->time_base);
            pkt->stream_index = st->index;
            const int w = av_interleaved_write_frame(mux.get(), pkt.get());
            if (w < 0) return w;
        }
    };
    const std::size_t per = enc->frame_size > 0 ? static_cast<std::size_t>(enc->frame_size) : 1024;
    std::int64_t pts = 0;
    for (std::size_t f = 0; f < pcm.frames(); f += per) {
        const std::size_t n = std::min(per, pcm.frames() - f);
        av_frame_unref(frame.get());
        frame->nb_samples = static_cast<int>(n);
        frame->format = enc->sample_fmt;
        frame->sample_rate = enc->sample_rate;
        if (av_channel_layout_copy(&frame->ch_layout, &enc->ch_layout) < 0 || av_frame_get_buffer(frame.get(), 0) < 0)
            return fail("internal", "Out of memory.", 500);
        for (std::size_t c = 0; c < pcm.channels; ++c) {
            // C API boundary: planar float channel c.
            auto* dst = reinterpret_cast<float*>(frame->extended_data[c]);
            const std::span<float> plane(dst, n);
            for (std::size_t i = 0; i < n; ++i) plane[i] = pcm.samples[(f + i) * pcm.channels + c];
        }
        frame->pts = pts;
        pts += static_cast<std::int64_t>(n);
        rc = avcodec_send_frame(enc.get(), frame.get());
        if (rc < 0) return av_fail("AAC encoding failed", rc, "internal", 500);
        if (rc = write_packets(); rc < 0) return av_fail("AAC encoding failed", rc, "internal", 500);
    }
    rc = avcodec_send_frame(enc.get(), nullptr);
    if (rc < 0) return av_fail("AAC encoding failed", rc, "internal", 500);
    if (rc = write_packets(); rc < 0) return av_fail("AAC encoding failed", rc, "internal", 500);
    rc = av_write_trailer(mux.get());
    if (rc < 0 || mem.overflow) return av_fail("Could not finish the .m4a file", rc, "internal", 500);
    avio_flush(io.get());
    if (mem.out.empty()) return fail("internal", "The AAC encoder produced nothing.", 500);
    return std::move(mem.out);
}

}   // namespace astrala::media

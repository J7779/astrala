// AudioToolbox probing/decoding from memory, AAC .m4a encoding and AudioConverter resampling (C APIs only).
// Replaces astrala/media.py decode_audio (miniaudio + `afconvert -f WAVE -d LEI16@16000 -c 1` child),
// astrala/audiogen.py decode_any (same, at 24 kHz) and store_item's `afconvert -f m4af -d aac` child.
#include "detail.hpp"

#include <astrala/media/audio.hpp>

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <cmath>
#include <format>

namespace astrala::media {
namespace {

constexpr UInt32 kChunkFrames = 4096;
constexpr std::size_t kMaxEncodedBytes = 256u * 1024 * 1024;   // m4a output ceiling

constexpr UInt32 fourcc(std::string_view s) noexcept {
    return (UInt32{static_cast<std::uint8_t>(s[0])} << 24) | (UInt32{static_cast<std::uint8_t>(s[1])} << 16) |
           (UInt32{static_cast<std::uint8_t>(s[2])} << 8) | UInt32{static_cast<std::uint8_t>(s[3])};
}

std::string fourcc_text(UInt32 v) {
    std::string s;
    for (int sh = 24; sh >= 0; sh -= 8) {
        const auto c = static_cast<char>((v >> sh) & 0xFF);
        s.push_back(c >= 0x20 && c < 0x7F ? c : '?');
    }
    return s;
}

std::string codec_name(UInt32 id) {
    switch (id) {
        case kAudioFormatLinearPCM: return "lpcm";
        case kAudioFormatMPEG4AAC: return "aac";
        case kAudioFormatMPEGLayer3: return "mp3";
        case kAudioFormatFLAC: return "flac";
        case kAudioFormatOpus: return "opus";
        case kAudioFormatAppleLossless: return "alac";
        default: break;
    }
    if (id == fourcc("vorb")) return "vorbis";
    return fourcc_text(id);
}

std::optional<AudioFileTypeID> type_hint(Kind k, Bytes d) noexcept {
    switch (k) {
        case Kind::wav: return kAudioFileWAVEType;
        case Kind::mp3: return kAudioFileMP3Type;
        case Kind::m4a: return kAudioFileM4AType;
        case Kind::flac: return kAudioFileFLACType;
        case Kind::ogg: return fourcc("Oggf");
        case Kind::aiff: return detail::has_at(d, 8, "AIFC") ? kAudioFileAIFCType : kAudioFileAIFFType;
        case Kind::caf: return kAudioFileCAFType;
        default: return std::nullopt;
    }
}

// ---- memory-backed AudioFile callbacks (C API boundary: client data is our own object, passed as void*) ----
struct MemFile {
    Bytes in;                         // reading
    std::vector<std::uint8_t> out;    // writing
    bool writing = false;
    [[nodiscard]] std::size_t size() const noexcept { return writing ? out.size() : in.size(); }
};

OSStatus mem_read(void* client, SInt64 pos, UInt32 req, void* buf, UInt32* actual) {
    const auto* f = static_cast<const MemFile*>(client);
    *actual = 0;
    if (pos < 0) return kAudioFilePositionError;
    const auto upos = static_cast<std::size_t>(pos);
    if (upos >= f->size()) return noErr;
    const std::size_t n = std::min<std::size_t>(req, f->size() - upos);
    const Bytes src = f->writing ? Bytes(f->out).subspan(upos, n) : f->in.subspan(upos, n);
    std::ranges::copy(src, std::span(static_cast<std::uint8_t*>(buf), n).begin());
    *actual = static_cast<UInt32>(n);
    return noErr;
}

OSStatus mem_write(void* client, SInt64 pos, UInt32 req, const void* buf, UInt32* actual) {
    auto* f = static_cast<MemFile*>(client);
    *actual = 0;
    if (pos < 0) return kAudioFilePositionError;
    const auto upos = static_cast<std::size_t>(pos);
    if (upos > kMaxEncodedBytes || req > kMaxEncodedBytes - upos) return kAudioFileOperationNotSupportedError;
    if (f->out.size() < upos + req) f->out.resize(upos + req, 0);
    std::ranges::copy(std::span(static_cast<const std::uint8_t*>(buf), req), std::span(f->out).subspan(upos, req).begin());
    *actual = req;
    return noErr;
}

SInt64 mem_size(void* client) { return static_cast<SInt64>(static_cast<const MemFile*>(client)->size()); }

OSStatus mem_set_size(void* client, SInt64 size) {
    auto* f = static_cast<MemFile*>(client);
    if (size < 0 || static_cast<std::uint64_t>(size) > kMaxEncodedBytes) return kAudioFileOperationNotSupportedError;
    f->out.resize(static_cast<std::size_t>(size), 0);
    return noErr;
}

class AudioFileHandle {
public:
    AudioFileHandle() = default;
    AudioFileHandle(const AudioFileHandle&) = delete;
    AudioFileHandle& operator=(const AudioFileHandle&) = delete;
    ~AudioFileHandle() {
        if (id != nullptr) AudioFileClose(id);
    }
    AudioFileID id = nullptr;
};

class ExtHandle {
public:
    ExtHandle() = default;
    ExtHandle(const ExtHandle&) = delete;
    ExtHandle& operator=(const ExtHandle&) = delete;
    ~ExtHandle() { dispose(); }
    OSStatus dispose() noexcept {
        OSStatus s = noErr;
        if (ref != nullptr) s = ExtAudioFileDispose(ref);
        ref = nullptr;
        return s;
    }
    ExtAudioFileRef ref = nullptr;
};

class ConverterHandle {
public:
    ConverterHandle() = default;
    ConverterHandle(const ConverterHandle&) = delete;
    ConverterHandle& operator=(const ConverterHandle&) = delete;
    ~ConverterHandle() {
        if (ref != nullptr) AudioConverterDispose(ref);
    }
    AudioConverterRef ref = nullptr;
};

AudioStreamBasicDescription float_format(double rate, UInt32 channels) noexcept {
    AudioStreamBasicDescription a{};
    a.mSampleRate = rate;
    a.mFormatID = kAudioFormatLinearPCM;
    a.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    a.mBitsPerChannel = 32;
    a.mChannelsPerFrame = channels;
    a.mFramesPerPacket = 1;
    a.mBytesPerFrame = 4 * channels;
    a.mBytesPerPacket = 4 * channels;
    return a;
}

auto os_fail(std::string_view what, OSStatus s, std::string code = "parse", int status = 415) {
    return fail(std::move(code), std::format("{} ({}).", what, fourcc_text(static_cast<UInt32>(s))), status);
}

// The source opened through AudioToolbox (everything but WAV).
struct Opened {
    MemFile mem;
    AudioFileHandle file;
    ExtHandle ext;
    AudioStreamBasicDescription format{};
    SInt64 frames = 0;
};

Status open_source(Opened& o, Bytes data, Kind kind) {
    const auto hint = type_hint(kind, data);
    if (!hint) return fail("unsupported", "This audio container cannot be decoded here.", 415);
    o.mem.in = data;
    OSStatus s = AudioFileOpenWithCallbacks(&o.mem, mem_read, nullptr, mem_size, nullptr, *hint, &o.file.id);
    if (s != noErr) return os_fail("Could not read this audio", s);
    UInt32 size = sizeof(o.format);
    s = AudioFileGetProperty(o.file.id, kAudioFilePropertyDataFormat, &size, &o.format);
    if (s != noErr) return os_fail("Could not read the audio format", s);
    if (o.format.mChannelsPerFrame == 0 || o.format.mChannelsPerFrame > kAudioMaxChannels || !(o.format.mSampleRate > 0) ||
        o.format.mSampleRate > kAudioMaxRate)
        return fail("parse", "The audio has an invalid rate or channel count.", 415);
    s = ExtAudioFileWrapAudioFileID(o.file.id, false, &o.ext.ref);
    if (s != noErr) return os_fail("Could not open this audio", s);
    size = sizeof(o.frames);
    s = ExtAudioFileGetProperty(o.ext.ref, kExtAudioFileProperty_FileLengthFrames, &size, &o.frames);
    if (s != noErr || o.frames < 0) return os_fail("Could not read the audio length", s);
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

void set_src_quality(AudioConverterRef conv) noexcept {
    UInt32 q = kAudioConverterQuality_Max;
    AudioConverterSetProperty(conv, kAudioConverterSampleRateConverterQuality, sizeof(q), &q);
    UInt32 c = kAudioConverterSampleRateConverterComplexity_Mastering;
    AudioConverterSetProperty(conv, kAudioConverterSampleRateConverterComplexity, sizeof(c), &c);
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
    info.codec = codec_name(o.format.mFormatID);
    info.sample_rate = o.format.mSampleRate;
    info.channels = o.format.mChannelsPerFrame;
    info.frames = static_cast<std::uint64_t>(o.frames);
    info.seconds = static_cast<double>(o.frames) / o.format.mSampleRate;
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
    const double header_seconds = static_cast<double>(o.frames) / o.format.mSampleRate;
    if (header_seconds > limits.max_seconds)
        return fail("limit", std::format("The audio is {:.0f} s long; the limit is {:.0f} s.", header_seconds, limits.max_seconds), 413);
    const UInt32 sc = o.format.mChannelsPerFrame;
    AudioStreamBasicDescription client = float_format(rate, sc);
    OSStatus s = ExtAudioFileSetProperty(o.ext.ref, kExtAudioFileProperty_ClientDataFormat, sizeof(client), &client);
    if (s != noErr) return os_fail("This audio cannot be converted", s);
    AudioConverterRef conv = nullptr;   // owned by the ExtAudioFile
    UInt32 size = sizeof(conv);
    if (ExtAudioFileGetProperty(o.ext.ref, kExtAudioFileProperty_AudioConverter, &size, &conv) == noErr && conv != nullptr) {
        set_src_quality(conv);
        CFArrayRef none = nullptr;
        ExtAudioFileSetProperty(o.ext.ref, kExtAudioFileProperty_ConverterConfig, sizeof(none), &none);
    }
    // Cap while reading: never more than max_seconds of output, whatever the header said.
    const double cap_d = std::floor(limits.max_seconds * rate) + kChunkFrames;
    const auto max_frames = static_cast<std::size_t>(std::min(cap_d, 1e10));
    Pcm out{.rate = rate, .channels = static_cast<std::uint16_t>(sc), .samples = {}};
    std::vector<float> chunk(std::size_t{kChunkFrames} * sc);
    while (true) {
        AudioBufferList abl{};
        abl.mNumberBuffers = 1;
        abl.mBuffers[0].mNumberChannels = sc;
        abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(chunk.size() * sizeof(float));
        abl.mBuffers[0].mData = chunk.data();
        UInt32 n = kChunkFrames;
        s = ExtAudioFileRead(o.ext.ref, &n, &abl);
        if (s != noErr) return os_fail("The audio is damaged", s);
        if (n == 0) break;
        if (out.frames() + n > max_frames)
            return fail("limit", std::format("The audio is longer than {:.0f} s.", limits.max_seconds), 413);
        const auto got = std::span(chunk).first(std::size_t{n} * sc);
        out.samples.insert(out.samples.end(), got.begin(), got.end());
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
    const AudioStreamBasicDescription in = float_format(pcm.rate, pcm.channels), outf = float_format(rate, pcm.channels);
    ConverterHandle conv;
    if (const OSStatus s = AudioConverterNew(&in, &outf, &conv.ref); s != noErr) return os_fail("No sample-rate converter", s, "internal", 500);
    set_src_quality(conv.ref);
    struct Feed {
        std::vector<float> samples;   // a private copy: the converter is handed a writable pointer
        std::size_t pos = 0;          // frames consumed
        UInt32 channels = 1;
    } feed{pcm.samples, 0, pcm.channels};
    const auto input = [](AudioConverterRef, UInt32* packets, AudioBufferList* io, AudioStreamPacketDescription**,
                          void* user) -> OSStatus {
        auto* f = static_cast<Feed*>(user);
        const std::size_t total = f->samples.size() / f->channels;
        const std::size_t n = std::min<std::size_t>(*packets, total - f->pos);
        io->mNumberBuffers = 1;
        io->mBuffers[0].mNumberChannels = f->channels;
        io->mBuffers[0].mData = n ? std::span(f->samples).subspan(f->pos * f->channels).data() : nullptr;
        io->mBuffers[0].mDataByteSize = static_cast<UInt32>(n * f->channels * sizeof(float));
        *packets = static_cast<UInt32>(n);
        f->pos += n;
        return noErr;
    };
    const double expect = std::ceil(static_cast<double>(pcm.frames()) * rate / pcm.rate);
    const auto max_frames = static_cast<std::size_t>(expect) + 2u * kChunkFrames;
    Pcm out{.rate = rate, .channels = pcm.channels, .samples = {}};
    out.samples.reserve(static_cast<std::size_t>(expect) * pcm.channels);
    std::vector<float> chunk(std::size_t{kChunkFrames} * pcm.channels);
    while (true) {
        AudioBufferList abl{};
        abl.mNumberBuffers = 1;
        abl.mBuffers[0].mNumberChannels = pcm.channels;
        abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(chunk.size() * sizeof(float));
        abl.mBuffers[0].mData = chunk.data();
        UInt32 n = kChunkFrames;
        const OSStatus s = AudioConverterFillComplexBuffer(conv.ref, input, &feed, &n, &abl, nullptr);
        if (s != noErr) return os_fail("Resampling failed", s, "internal", 500);
        if (n == 0) break;
        if (out.frames() + n > max_frames) return fail("internal", "The resampler produced too much output.", 500);
        const auto got = std::span(chunk).first(std::size_t{n} * pcm.channels);
        out.samples.insert(out.samples.end(), got.begin(), got.end());
    }
    return out;
}

Result<std::vector<std::uint8_t>> encode_m4a_aac(const Pcm& pcm, std::uint32_t bitrate) {
    if (pcm.channels == 0 || pcm.channels > 2 || pcm.rate < 8000 || pcm.rate > 48000)
        return fail("invalid", "AAC needs 1 or 2 channels at 8-48 kHz.", 400);
    if (pcm.samples.empty()) return fail("invalid", "No audio to encode.", 400);
    AudioStreamBasicDescription file{};
    file.mSampleRate = pcm.rate;
    file.mFormatID = kAudioFormatMPEG4AAC;
    file.mChannelsPerFrame = pcm.channels;
    UInt32 size = sizeof(file);
    if (const OSStatus s = AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, 0, nullptr, &size, &file); s != noErr)
        return os_fail("No AAC encoder", s, "internal", 500);
    MemFile mem;
    mem.writing = true;
    AudioFileHandle af;
    OSStatus s = AudioFileInitializeWithCallbacks(&mem, mem_read, mem_write, mem_size, mem_set_size, kAudioFileM4AType, &file, 0,
                                                  &af.id);
    if (s != noErr) return os_fail("Could not start the .m4a file", s, "internal", 500);
    ExtHandle ext;
    s = ExtAudioFileWrapAudioFileID(af.id, true, &ext.ref);
    if (s != noErr) return os_fail("Could not start the AAC encoder", s, "internal", 500);
    const AudioStreamBasicDescription client = float_format(pcm.rate, pcm.channels);
    s = ExtAudioFileSetProperty(ext.ref, kExtAudioFileProperty_ClientDataFormat, sizeof(client), &client);
    if (s != noErr) return os_fail("The AAC encoder refused the input", s, "internal", 500);
    if (bitrate > 0) {
        AudioConverterRef conv = nullptr;
        size = sizeof(conv);
        if (ExtAudioFileGetProperty(ext.ref, kExtAudioFileProperty_AudioConverter, &size, &conv) == noErr && conv != nullptr) {
            UInt32 br = bitrate;
            if (AudioConverterSetProperty(conv, kAudioConverterEncodeBitRate, sizeof(br), &br) != noErr)
                return fail("invalid", "The AAC encoder does not support this bit rate.", 400);
            CFArrayRef none = nullptr;
            ExtAudioFileSetProperty(ext.ref, kExtAudioFileProperty_ConverterConfig, sizeof(none), &none);
        }
    }
    std::vector<float> chunk(std::size_t{kChunkFrames} * pcm.channels);
    for (std::size_t f = 0; f < pcm.frames(); f += kChunkFrames) {
        const std::size_t n = std::min<std::size_t>(kChunkFrames, pcm.frames() - f);
        const auto src = std::span(pcm.samples).subspan(f * pcm.channels, n * pcm.channels);
        std::ranges::copy(src, chunk.begin());
        AudioBufferList abl{};
        abl.mNumberBuffers = 1;
        abl.mBuffers[0].mNumberChannels = pcm.channels;
        abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(n * pcm.channels * sizeof(float));
        abl.mBuffers[0].mData = chunk.data();
        s = ExtAudioFileWrite(ext.ref, static_cast<UInt32>(n), &abl);
        if (s != noErr) return os_fail("AAC encoding failed", s, "internal", 500);
    }
    if (s = ext.dispose(); s != noErr) return os_fail("AAC encoding failed", s, "internal", 500);
    if (af.id != nullptr) {
        s = AudioFileClose(af.id);
        af.id = nullptr;
        if (s != noErr) return os_fail("Could not finish the .m4a file", s, "internal", 500);
    }
    if (mem.out.empty()) return fail("internal", "The AAC encoder produced nothing.", 500);
    return std::move(mem.out);
}

}   // namespace astrala::media

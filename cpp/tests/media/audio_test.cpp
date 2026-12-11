// Audio: WAV reader/writer, AudioToolbox probing/decoding/encoding, resampling, level utilities and the two upload
// pipelines. Ports tests/unit/test_audioin.py (sniff/normalize/limits/m4a+flac) and tests/unit/test_audiogen.py
// (prepare_reference), and compares levels/trim with numpy on generated tones and .test-data/audiogen-outputs.
#include "fixtures.hpp"
#include "test.hpp"

#include <astrala/media/audio.hpp>

#if ASTRALA_MACOS
#include <AudioToolbox/AudioToolbox.h>
#endif

#include <cmath>
#include <format>
#include <numbers>

using namespace astrala::media;
using media_test::bytes;
using media_test::fixture;

namespace {

// tests/unit/test_audiogen.py::_tone, through media.wav_bytes and audiogen.read_wav like the Python numbers.
std::vector<std::uint8_t> tone_ref(double seconds, double amp = 0.3, std::uint32_t rate = 24000, double pad = 1.0) {
    std::vector<float> a(static_cast<std::size_t>(pad * rate), 0.0f);
    const auto n = static_cast<std::size_t>(seconds * rate);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / rate;
        a.push_back(static_cast<float>(amp * std::sin(2 * std::numbers::pi * 180 * t) * (0.6 + 0.4 * std::sin(2 * std::numbers::pi * 3 * t))));
    }
    a.insert(a.end(), static_cast<std::size_t>(pad * rate), 0.0f);
    return *write_wav(Pcm{.rate = rate, .channels = 1, .samples = std::move(a)});
}

Pcm sine(double seconds, std::uint32_t rate, double freq = 440.0, double amp = 0.5) {
    Pcm p{.rate = rate, .channels = 1, .samples = {}};
    for (std::size_t i = 0; i < static_cast<std::size_t>(seconds * rate); ++i)
        p.samples.push_back(static_cast<float>(amp * std::sin(2 * std::numbers::pi * freq * static_cast<double>(i) / rate)));
    return p;
}

std::string readable_types() {
#if ASTRALA_MACOS
    UInt32 size = 0;
    if (AudioFileGetGlobalInfoSize(kAudioFileGlobalInfo_ReadableTypes, 0, nullptr, &size) != noErr) return "?";
    std::vector<UInt32> types(size / sizeof(UInt32));
    if (AudioFileGetGlobalInfo(kAudioFileGlobalInfo_ReadableTypes, 0, nullptr, &size, types.data()) != noErr) return "?";
    std::string s;
    for (const UInt32 t : types) {
        for (int sh = 24; sh >= 0; sh -= 8) s.push_back(static_cast<char>((t >> sh) & 0xFF));
        s.push_back(' ');
    }
    return s;
#else
    return "(FFmpeg: mp3 mp4/m4a flac ogg aiff caf)";
#endif
}

const char* kSystemMp3 = "/System/Library/PrivateFrameworks/PersonalAudio.framework/Versions/A/Resources/Enrollment_1.mp3";

}   // namespace

TEST(audio_wav_reader_formats) {
    const auto st = read_wav(fixture("tone44_stereo16.wav"));
    REQUIRE(st.has_value());
    CHECK(st->rate == 44100 && st->channels == 2 && st->frames() == 66150);
    const auto t24 = read_wav(fixture("tone22_24.wav"));
    REQUIRE(t24.has_value());
    CHECK(t24->rate == 22050 && t24->channels == 1 && t24->frames() == 22050);
    const double want = 0.5 * std::sin(2 * std::numbers::pi * 440.0 * 100 / 22050);
    CHECK(std::fabs(static_cast<double>(t24->samples[100]) - want) < 1e-6);
    const auto f32 = read_wav(fixture("tone16k_f32.wav"));
    REQUIRE(f32.has_value());
    CHECK(f32->rate == 16000 && f32->frames() == 8000);
    const auto u8 = read_wav(fixture("tone_odd8.wav"));   // odd data size + pad byte
    REQUIRE(u8.has_value());
    CHECK(u8->frames() == 1001 && u8->samples[0] == 0.0f);
}

TEST(audio_wav_reader_is_strict) {
    const auto junk = read_wav(bytes(std::string("RIFF\0\0\0\0WAVEjunkjunkjunk", 24)));   // test_audioin.py case
    REQUIRE(!junk);
    CHECK_EQ(junk.error().status, 415);
    auto good = fixture("tone22_16.wav");
    for (std::size_t n = 0; n + 1 < good.size(); n += 3) CHECK(!read_wav(std::span(good).first(n)));
    auto big = good;
    big[40] = 0xF0; big[41] = 0xFF; big[42] = 0xFF; big[43] = 0xFF;   // data size near 4 GB
    CHECK(!read_wav(big));
    auto riff = good;
    riff[4] = 0xFF; riff[5] = 0xFF; riff[6] = 0xFF; riff[7] = 0xFF;
    CHECK(!read_wav(riff));
    auto ch0 = good;
    ch0[22] = 0;   // zero channels
    CHECK(!read_wav(ch0));
    // A zero-length data chunk is a valid, empty file.
    const auto empty = write_wav(Pcm{.rate = 16000, .channels = 1, .samples = {}});
    REQUIRE(empty.has_value());
    const auto e = read_wav(*empty);
    REQUIRE(e.has_value());
    CHECK(e->frames() == 0);
    // Two fmt chunks.
    std::vector<std::uint8_t> two(good.begin(), good.begin() + 36);
    two.insert(two.end(), good.begin() + 12, good.end());
    const auto riff_size = static_cast<std::uint32_t>(two.size() - 8);
    for (int i = 0; i < 4; ++i) two[4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((riff_size >> (8 * i)) & 0xFF);
    CHECK(!read_wav(two));
    // Duration cap.
    CHECK(!read_wav(good, {.max_input_bytes = kAudioMaxInputBytes, .max_seconds = 0.5}));
}

TEST(audio_wav_writer_matches_python) {
    const auto rows = media_test::expected("wavbytes");
    REQUIRE(rows.size() == 1);
    const auto w = write_wav(Pcm{.rate = 8000, .channels = 1, .samples = {0.5f, -0.5f, 1.5f, -2.0f, 0.123456f, -0.999f}});
    REQUIRE(w.has_value());
    std::string hex;
    for (const auto b : *w) hex += std::format("{:02x}", b);
    CHECK_EQ(hex, rows[0][1]);
    const Pcm src = sine(0.1, 22050);
    for (const auto f : {WavFormat::pcm24, WavFormat::float32}) {
        const auto b = write_wav(src, f);
        REQUIRE(b.has_value());
        const auto back = read_wav(*b);
        REQUIRE(back.has_value());
        double worst = 0;
        for (std::size_t i = 0; i < src.samples.size(); ++i) worst = std::max(worst, std::fabs(static_cast<double>(back->samples[i] - src.samples[i])));
        CHECK(worst < 2e-7);
    }
}

TEST(audio_toolbox_probe_and_decode) {
    std::fputs(std::format("  [info] AudioToolbox readable types: {}\n", readable_types()).c_str(), stderr);
    for (const auto* name : {"tone.m4a", "tone.flac", "tone.caf", "tone.aiff", "tone22_16.wav", "tone22_24.wav"}) {
        const auto d = fixture(name);
        const auto info = probe_audio(d);
        REQUIRE(info.has_value());
        CHECK_EQ(std::format("{} {}", name, std::fabs(info->seconds - 1.0) < 0.06), std::format("{} true", name));
        const auto pcm = decode_audio(d, kSttRate, 1);
        REQUIRE(pcm.has_value());
        CHECK(pcm->rate == kSttRate && pcm->channels == 1);
        CHECK_EQ(std::format("{} {}", name, std::fabs(pcm->seconds() - 1.0) < 0.06), std::format("{} true", name));
        // A 0.5 amplitude sine: RMS -9.03 dBFS (AAC within 0.5 dB).
        CHECK_EQ(std::format("{} {}", name, std::fabs(rms_dbfs(pcm->samples) + 9.03) < 0.5), std::format("{} true", name));
    }
    CHECK_EQ(std::string(probe_audio(fixture("tone.m4a"))->codec), std::string("aac"));
    CHECK_EQ(std::string(probe_audio(fixture("tone.flac"))->codec), std::string("flac"));
    const auto stereo = decode_audio(fixture("tone.m4a"), 48000, 2);
    REQUIRE(stereo.has_value());
    CHECK(stereo->channels == 2 && stereo->samples.size() == stereo->frames() * 2);
    const auto mp3 = media_test::read_file(kSystemMp3);
    if (!mp3.empty()) {
        const auto info = probe_audio(mp3);
        REQUIRE(info.has_value());
        CHECK_EQ(info->codec, std::string("mp3"));
        CHECK(decode_audio(mp3, kSttRate, 1).has_value());
        // MP3 behind a huge ID3 tag header that claims 256 MB: refused or decoded, never a crash or a big allocation.
        std::vector<std::uint8_t> id3 = bytes(std::string("ID3\x04\x00\x00\x7f\x7f\x7f\x7f", 10));
        id3.insert(id3.end(), mp3.begin(), mp3.end());
        (void)decode_audio(id3, kSttRate, 1);
    }
}

TEST(audio_browser_formats) {
    // What browsers record: Chrome/Edge WebM/Opus, Firefox Ogg/Opus, Safari MP4/AAC. The UI converts recordings to
    // WAV before upload (static/js/audio-input.js toWav), so these reach the server only as uploaded files.
    const auto webm = decode_audio(fixture("opus.webm"), kSttRate, 1);
    REQUIRE(!webm);
    CHECK_EQ(webm.error().status, 415);
    const auto ogg = decode_audio(fixture("opus.ogg"), kSttRate, 1);
    std::fputs(std::format("  [info] Ogg/Opus through AudioToolbox: {}\n",
                           ogg ? std::format("decoded {:.3f} s", ogg->seconds()) : ogg.error().message).c_str(), stderr);
    if (ogg) CHECK(std::fabs(ogg->seconds() - 1.0) < 0.1);
    else CHECK_EQ(ogg.error().status, 415);
}

TEST(audio_duration_caps) {
    const AudioLimits half{.max_input_bytes = kAudioMaxInputBytes, .max_seconds = 0.5};
    for (const auto* name : {"tone.m4a", "tone.flac", "tone22_16.wav"}) {
        const auto r = decode_audio(fixture(name), kSttRate, 1, half);
        REQUIRE(!r);
        CHECK_EQ(r.error().status, 413);
    }
    // AIFF whose COMM chunk under-reports the frame count (1000 of 22050): memory stays bounded either way.
    auto aiff = fixture("tone.aiff");
    const std::string_view comm("COMM");
    const auto at = std::search(aiff.begin(), aiff.end(), comm.begin(), comm.end(),
                                [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
    REQUIRE(at != aiff.end());
    const auto pos = static_cast<std::size_t>(at - aiff.begin()) + 10;   // id, size, numChannels(2), numSampleFrames(4)
    aiff[pos] = 0; aiff[pos + 1] = 0; aiff[pos + 2] = 0x03; aiff[pos + 3] = 0xE8;
    const auto lied = decode_audio(aiff, 22050, 1, half);
    if (lied) CHECK(lied->frames() <= 11025 + 4096);
    else CHECK_EQ(lied.error().status, 413);
    CHECK(!decode_audio(fixture("tone22_16.wav"), kSttRate, 1, {.max_input_bytes = 100, .max_seconds = 300}));
    CHECK(!decode_audio(fixture("tone22_16.wav"), 0, 1));
    CHECK(!decode_audio(fixture("tone22_16.wav"), kSttRate, 3));
}

TEST(audio_resample_and_mono) {
    const auto st = read_wav(fixture("tone44_stereo16.wav"));
    REQUIRE(st.has_value());
    const Pcm mono = to_mono(*st);
    CHECK(mono.channels == 1 && mono.frames() == st->frames());
    const auto r = resample(mono, 16000);
    REQUIRE(r.has_value());
    CHECK(std::llabs(static_cast<long long>(r->frames()) - 24000) <= 2);
    CHECK(std::fabs(rms_dbfs(r->samples) - rms_dbfs(mono.samples)) < 0.1);
    const auto up = resample(sine(1.0, 16000), 48000);
    REQUIRE(up.has_value());
    CHECK(std::llabs(static_cast<long long>(up->frames()) - 48000) <= 2);
}

TEST(audio_m4a_encoder_vs_afconvert) {
    const auto src = read_wav(fixture("tone22_16.wav"));
    REQUIRE(src.has_value());
    const auto m4a = encode_m4a_aac(*src);
    REQUIRE(m4a.has_value());
    CHECK(sniff(*m4a) == Kind::m4a);
    const auto info = probe_audio(*m4a);
    REQUIRE(info.has_value());
    CHECK_EQ(info->codec, std::string("aac"));
    const auto ref = probe_audio(fixture("tone.m4a"));
    REQUIRE(ref.has_value());
    const auto afsize = std::stoul(media_test::expected("afconvert_m4a").at(0).at(1));
    std::fputs(std::format("  [info] m4a: ours {} bytes {:.4f} s {} Hz; afconvert {} bytes {:.4f} s {} Hz\n", m4a->size(),
                           info->seconds, info->sample_rate, afsize, ref->seconds, ref->sample_rate).c_str(), stderr);
    CHECK(std::fabs(info->seconds - ref->seconds) < 0.01);
    // The AAC payload (mdat) is what afconvert writes; the container differs only in the size of its 'free' atom
    // (space AudioFile reserves for the moov box when writing through callbacks).
    const auto mdat = [](std::span<const std::uint8_t> d) -> std::size_t {
        for (std::size_t i = 0; i + 8 <= d.size();) {
            const std::size_t n = (std::size_t{d[i]} << 24) | (std::size_t{d[i + 1]} << 16) | (std::size_t{d[i + 2]} << 8) | d[i + 3];
            if (d[i + 4] == 'm' && d[i + 5] == 'd' && d[i + 6] == 'a' && d[i + 7] == 't') return n;
            if (n < 8) break;
            i += n;
        }
        return 0;
    };
    const auto ours_mdat = mdat(*m4a), ref_mdat = mdat(fixture("tone.m4a"));
    std::fputs(std::format("  [info] mdat: ours {} bytes, afconvert {} bytes\n", ours_mdat, ref_mdat).c_str(), stderr);
#if ASTRALA_MACOS
    CHECK(ours_mdat > 0 && ours_mdat * 20 > ref_mdat * 19 && ours_mdat * 19 < ref_mdat * 20);
#else
    // Off macOS the encoder is FFmpeg's, not Apple's, so afconvert's payload size is no reference (Apple's encoder
    // spends far fewer bits on a pure tone). The payload must match the default bit rate (1.8 bits per sample here,
    // 39.7 kb/s for 22.05 kHz mono) within the encoder's rate control: between half and one and a half times it.
    const double want = 22050 * 1.8 * info->seconds / 8;
    std::fputs(std::format("  [note] FFmpeg AAC: mdat {} bytes for a nominal {:.0f}\n", ours_mdat, want).c_str(), stderr);
    CHECK(ours_mdat > 0 && static_cast<double>(ours_mdat) > want * 0.5 && static_cast<double>(ours_mdat) < want * 1.5);
#endif
    CHECK(m4a->size() < afsize + 64 * 1024);
    const auto back = decode_audio(*m4a, 22050, 1);
    REQUIRE(back.has_value());
    CHECK(std::fabs(rms_dbfs(back->samples) - rms_dbfs(src->samples)) < 0.5);
    CHECK(encode_m4a_aac(*src, 64000).has_value());
    CHECK(!encode_m4a_aac(Pcm{.rate = 22050, .channels = 1, .samples = {}}));
    CHECK(!encode_m4a_aac(Pcm{.rate = 96000, .channels = 1, .samples = {0.0f}}));
}

TEST(audio_levels_and_trim_match_numpy) {
    const auto rows = media_test::expected("audio");
    REQUIRE(rows.size() >= 5);
    std::size_t compared = 0;
    for (const auto& r : rows) {
        REQUIRE(r.size() == 10);
        std::vector<std::uint8_t> wav;
        if (r[1] == "tone8") wav = tone_ref(8);
        else if (r[1] == "tone8q") wav = tone_ref(8, 0.004);
        else if (r[1] == "tone8loud") wav = tone_ref(8, 3.0);
        else wav = media_test::read_file(media_test::repo() / ".test-data/audiogen-outputs" / r[1].substr(5));
        if (wav.empty()) continue;
        const auto pcm = read_wav(wav);
        REQUIRE(pcm.has_value());
        const Pcm m = to_mono(*pcm);
        // The file: rows were measured on generator outputs in the unversioned .test-data/audiogen-outputs/, which
        // later generator runs overwrite. A file whose length is not the recorded one is not the file that was
        // measured: it is reported and left out (the three synthetic tones above are always compared).
        if (r[1].starts_with("file:") && std::to_string(m.samples.size()) != r[3]) {
            std::fputs(std::format("  [info] {}: regenerated since it was measured ({} samples, recorded {}); not compared\n",
                                   r[1], m.samples.size(), r[3]).c_str(), stderr);
            continue;
        }
        const std::uint32_t rate = m.rate;
        CHECK_EQ(std::to_string(rate), r[2]);
        CHECK_EQ(std::to_string(m.samples.size()), r[3]);
        const Levels l = levels(m.samples, rate);
        CHECK_EQ(std::format("{} {}", r[1], std::fabs(l.seconds - std::stod(r[4])) < 1e-9), std::format("{} true", r[1]));
        CHECK_EQ(std::format("{} rms {}", r[1], std::fabs(l.rms_db - std::stod(r[5])) <= 0.1001), std::format("{} rms true", r[1]));
        CHECK_EQ(std::format("{} peak {}", r[1], std::fabs(l.peak_db - std::stod(r[6])) <= 0.1001), std::format("{} peak true", r[1]));
        const Range k = trim_silence(m.samples, rate);
        const auto frame = static_cast<long long>(rate * 0.02);
        const long long diff = static_cast<long long>(k.end - k.begin) - std::stoll(r[7]);
        CHECK_EQ(std::format("{} trim {}", r[1], std::llabs(diff) <= 2 * frame), std::format("{} trim true", r[1]));
        const auto kept = std::span(m.samples).subspan(k.begin, k.end - k.begin);
        CHECK_EQ(std::format("{} clip {}", r[1], std::fabs(clipped_fraction(kept) - std::stod(r[9])) < 1e-3), std::format("{} clip true", r[1]));
        if (diff == 0) {
            CHECK_EQ(std::format("{} trms {}", r[1], std::fabs(levels(kept, rate).rms_db - std::stod(r[8])) <= 0.1001),
                     std::format("{} trms true", r[1]));
        }
        ++compared;
    }
    std::fputs(std::format("  [info] levels/trim compared with numpy on {} signals\n", compared).c_str(), stderr);
    CHECK(compared >= 3);
    CHECK(levels({}, 16000).rms_db == -120.0);
}

TEST(audio_normalisation) {
    Pcm s = sine(0.5, 16000, 440, 0.25);
    normalize_peak(s.samples, 0.89f);
    CHECK(std::fabs(peak_dbfs(s.samples) - 20 * std::log10(0.89)) < 0.01);
    normalize_rms(s.samples, -20.0);
    CHECK(std::fabs(rms_dbfs(s.samples) + 20.0) < 0.01);
    normalize_rms(s.samples, 0.0);   // would need peak > 1: limited
    CHECK(peak_dbfs(s.samples) <= 0.0001);
    std::vector<float> silent(100, 0.0f);
    normalize_peak(silent);
    normalize_rms(silent, -20);
    CHECK(silent[0] == 0.0f);
}

TEST(audio_prepare_reference_python_cases) {   // tests/unit/test_audiogen.py::test_prepare_reference_trims_and_checks
    const auto ok = prepare_reference(tone_ref(8));
    REQUIRE(ok.has_value());
    const auto& st = ok->stats;
    CHECK(st.levels.seconds > 7.9 && st.levels.seconds < 8.6 && st.trimmed > 1.5 && st.rate == 24000);
    CHECK(st.levels.peak_db > -2.0 && st.levels.peak_db < 0);
    CHECK(sniff(ok->wav) == Kind::wav);
    std::string html;
    for (int i = 0; i < 50; ++i) html += "<html>hello</html>";
    const std::vector<std::pair<std::vector<std::uint8_t>, std::string>> bad = {
        {tone_ref(2), "at least"}, {tone_ref(70), "at most"}, {tone_ref(8, 0.004), "quiet"},
        {tone_ref(8, 3.0), "clipped"}, {bytes(html), "not an audio"}, {{}, "empty"}};
    for (const auto& [data, msg] : bad) {
        const auto r = prepare_reference(data);
        REQUIRE(!r);
        CHECK_EQ(std::format("{} {}", msg, r.error().message.find(msg) != std::string::npos), std::format("{} true", msg));
    }
    CHECK_EQ(prepare_reference(tone_ref(200, 0.3, 24000, 0.0)).error().message.find("longer than 180 s") != std::string::npos, true);
}

TEST(audio_audioin_normalize_python_cases) {   // tests/unit/test_audioin.py
    const auto r = audioin_normalize(fixture("tone44_stereo16.wav"));
    REQUIRE(r.has_value());
    const auto w = read_wav(r->wav);
    REQUIRE(w.has_value());
    CHECK(w->channels == 1 && w->rate == 16000);
    CHECK(std::fabs(static_cast<double>(w->frames()) / 16000 - 1.5) < 0.01);
    CHECK(std::fabs(r->seconds - 1.5) < 0.01);
    const auto empty = audioin_normalize(*write_wav(Pcm{.rate = 16000, .channels = 1, .samples = {}}));
    REQUIRE(!empty);
    CHECK_EQ(empty.error().status, 400);
    std::vector<std::uint8_t> webm = bytes("\x1a\x45\xdf\xa3");
    webm.resize(104, 0);
    CHECK_EQ(int{audioin_normalize(webm).error().status}, 415);
    CHECK_EQ(int{audioin_normalize(bytes(std::string("RIFF\0\0\0\0WAVEjunkjunkjunk", 24))).error().status}, 415);
    const auto two = *write_wav(sine(2.0, 16000));
    CHECK_EQ(int{audioin_normalize(two, 1.0).error().status}, 413);   // test_duration_cap
    for (const auto* name : {"tone.m4a", "tone.flac"}) {          // test_m4a_and_flac_decode_without_ffmpeg
        const auto c = audioin_normalize(fixture(name));
        REQUIRE(c.has_value());
        CHECK(c->seconds > 0.9 && c->seconds < 1.2);
    }
}

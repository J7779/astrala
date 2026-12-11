// Deterministic mutation loops (fixed-seed PRNG; flips, inserts, deletes, interesting values, block copies) over
// valid samples of every format, for our own parsers (thousands of iterations) and for the ImageIO/AudioToolbox
// paths (hundreds). Our code must return a value or an error, never crash, also under ASan/UBSan. Before each
// framework call the input is written to .test-data/cpp-media/crashes/current-<name>.bin and removed afterwards:
// a file left there after a run is an input that crashed inside Apple's frameworks.
// Also runs the probe child (astrala-media-probe) end to end.
#include "child.hpp"
#include "fixtures.hpp"
#include "test.hpp"

#include <astrala/media/audio.hpp>
#include <astrala/media/glb.hpp>
#include <astrala/media/image.hpp>
#include <astrala/media/webm.hpp>

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <cstdlib>
#include <format>

using namespace astrala::media;
using media_test::fixture;

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

namespace {

struct Rng {   // xorshift64*, fixed seed
    std::uint64_t s = 0x9E3779B97F4A7C15ull;
    std::uint64_t next() noexcept {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545F4914F6CDD1Dull;
    }
    std::size_t below(std::size_t n) noexcept { return n ? static_cast<std::size_t>(next() % n) : 0; }
};

std::vector<std::uint8_t> mutate(const std::vector<std::uint8_t>& in, Rng& r) {
    std::vector<std::uint8_t> d = in;
    const std::size_t ops = 1 + r.below(4);
    for (std::size_t k = 0; k < ops; ++k) {
        const std::size_t at = r.below(d.size() + 1);
        switch (r.below(6)) {
            case 0:
                if (at < d.size()) d[at] ^= static_cast<std::uint8_t>(1u << r.below(8));
                break;
            case 1: d.insert(d.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::uint8_t>(r.next())); break;
            case 2:
                if (at < d.size()) d.erase(d.begin() + static_cast<std::ptrdiff_t>(at));
                break;
            case 3: {
                static constexpr std::array<std::uint8_t, 6> v{0x00, 0xFF, 0x7F, 0x80, 0x01, 0xFE};
                for (std::size_t i = 0; i < 4 && at + i < d.size(); ++i) d[at + i] = v[r.below(v.size())];
                break;
            }
            case 4:
                if (at < d.size()) d.resize(at);   // truncate
                break;
            default: {
                if (d.empty()) break;
                const std::size_t from = r.below(d.size()), len = std::min<std::size_t>(r.below(64) + 1, d.size() - from);
                std::vector<std::uint8_t> block(d.begin() + static_cast<std::ptrdiff_t>(from),
                                                d.begin() + static_cast<std::ptrdiff_t>(from + len));
                d.insert(d.begin() + static_cast<std::ptrdiff_t>(std::min(at, d.size())), block.begin(), block.end());
            }
        }
    }
    return d;
}

std::size_t iterations(std::size_t dflt) {
    if (const char* e = std::getenv("ASTRALA_MEDIA_MUTATIONS")) {
        const auto v = std::strtoull(e, nullptr, 10);
        if (v > 0) return static_cast<std::size_t>(v);
    }
    return dflt;
}

std::filesystem::path crash_dir() { return media_test::repo() / ".test-data/cpp-media/crashes"; }

void keep(const std::filesystem::path& p, const std::vector<std::uint8_t>& d) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));   // iostream boundary
}

}   // namespace

TEST(mutation_own_parsers) {
    const std::size_t n = iterations(3000);
    Rng r;
    std::size_t total = 0;
    for (const auto* name : {"rgb.png", "anim.png", "interlaced.png", "photo.jpg", "orient6_gps.jpg", "progressive.jpg", "anim.gif",
                             "lossy.webp", "lossless_alpha.webp", "anim.webp", "tiny.bmp"}) {
        const auto base = fixture(name);
        for (std::size_t i = 0; i < n; ++i) {
            const auto d = mutate(base, r);
            (void)sniff(d);
            (void)probe_image(d);
            ++total;
        }
    }
    for (const auto* name : {"tone22_16.wav", "tone22_24.wav", "tone16k_f32.wav", "tone_odd8.wav"}) {
        const auto base = fixture(name);
        for (std::size_t i = 0; i < n; ++i) {
            const auto d = mutate(base, r);
            (void)sniff_audio_in(d);
            (void)read_wav(d);
            ++total;
        }
    }
    for (const auto* name : {"fake.webm", "opus.webm"}) {
        const auto base = fixture(name);
        for (std::size_t i = 0; i < n; ++i) {
            const auto d = mutate(base, r);
            (void)webm_info(d);
            (void)poster_from_webm(d);
            ++total;
        }
    }
    std::vector<std::uint8_t> g = media_test::bytes("glTF");
    for (const std::uint32_t v : {2u, 52u, 20u, 0x4E4F534Au}) {
        for (int s = 0; s < 32; s += 8) g.push_back(static_cast<std::uint8_t>((v >> s) & 0xFF));
    }
    for (const char c : std::string_view("{\"a\":1,\"bb\":22,\"c\":3}     ").substr(0, 20)) g.push_back(static_cast<std::uint8_t>(c));
    for (std::size_t i = 0; i < n; ++i) {
        (void)validate_glb(mutate(g, r));
        ++total;
    }
    std::fputs(std::format("  [info] own-parser mutations: {}\n", total).c_str(), stderr);
    CHECK(total > 0);
}

TEST(mutation_framework_decoders) {
    const std::size_t n = iterations(3000) / 10;
    std::filesystem::create_directories(crash_dir());
    Rng r;
    r.s = 0xC0FFEE1234567ull;
    std::size_t total = 0, decoded = 0;
    for (const auto* name : {"rgb.png", "photo.jpg", "anim.gif", "lossy.webp", "lossless_alpha.webp", "cmyk.jpg"}) {
        const auto base = fixture(name);
        const auto keep_at = crash_dir() / std::format("current-{}.bin", name);
        for (std::size_t i = 0; i < n; ++i) {
            const auto d = mutate(base, r);
            keep(keep_at, d);
            decoded += decode_image(d).has_value() ? 1u : 0u;
            ++total;
        }
        std::filesystem::remove(keep_at);
    }
    for (const auto* name : {"tone.m4a", "tone.flac", "tone.caf", "tone.aiff", "opus.ogg"}) {
        const auto base = fixture(name);
        const auto keep_at = crash_dir() / std::format("current-{}.bin", name);
        for (std::size_t i = 0; i < n; ++i) {
            const auto d = mutate(base, r);
            keep(keep_at, d);
            const auto pcm = decode_audio(d, kSttRate, 1, {.max_input_bytes = kAudioMaxInputBytes, .max_seconds = 30});
            if (pcm) {
                ++decoded;
                CHECK(pcm->seconds() <= 30.0 + 1.0);
            }
            ++total;
        }
        std::filesystem::remove(keep_at);
    }
    std::fputs(std::format("  [info] framework mutations: {} ({} decoded)\n", total, decoded).c_str(), stderr);
    CHECK(total > 0);
}

namespace {

struct ChildResult {
    int status = -1;
    std::vector<std::uint8_t> out;
};

// Runs the probe child with an argument vector, input on stdin (through a temporary file), stdout captured.
ChildResult run_probe(const std::vector<std::string>& args, const std::vector<std::uint8_t>& input) {
    const auto dir = media_test::repo() / ".test-data/cpp-media/tmp";
    std::filesystem::create_directories(dir);
    const auto in_path = dir / "probe-in.bin", out_path = dir / "probe-out.bin";
    keep(in_path, input);
#if ASTRALA_WINDOWS
    ChildResult res;
    res.status = media_test::run_child(ASTRALA_MEDIA_PROBE, args, in_path, out_path);
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, in_path.c_str(), O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    std::vector<std::string> owned = args;
    owned.insert(owned.begin(), ASTRALA_MEDIA_PROBE);
    std::vector<char*> argv;
    for (auto& a : owned) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    ChildResult res;
    if (posix_spawn(&pid, ASTRALA_MEDIA_PROBE, &fa, nullptr, argv.data(), environ) == 0) {
        int st = 0;
        waitpid(pid, &st, 0);
        res.status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    }
    posix_spawn_file_actions_destroy(&fa);
#endif
    res.out = media_test::read_file(out_path);
    std::filesystem::remove(in_path);
    std::filesystem::remove(out_path);
    return res;
}

std::string text(const std::vector<std::uint8_t>& v) { return {v.begin(), v.end()}; }

}   // namespace

TEST(probe_child_end_to_end) {
    const auto info = run_probe({"image-info"}, fixture("orient6_gps.jpg"));
    CHECK_EQ(info.status, 0);
    CHECK_EQ(text(info.out), std::string(R"({"kind":"jpeg","width":64,"height":32,"frames":1,"alpha":false,"orientation":6})" "\n"));
    const auto png = run_probe({"image-png", "16"}, fixture("orient6_gps.jpg"));
    CHECK_EQ(png.status, 0);
    const auto p = probe_image(png.out);
    REQUIRE(p.has_value());
    CHECK(p->kind == Kind::png && p->width == 8 && p->height == 16);
    CHECK_EQ(int{run_probe({"image-png"}, fixture("svg_named.png")).status}, 2);
    CHECK_EQ(int{run_probe({"image-png"}, fixture("bomb.png")).status}, 2);
    CHECK_EQ(int{run_probe({"image-png"}, fixture("tiny.heic")).status}, 2);
    const auto a = run_probe({"audio-info"}, fixture("tone.m4a"));
    CHECK_EQ(a.status, 0);
    CHECK(text(a.out).starts_with(R"({"container":"m4a","codec":"aac","rate":22050,"channels":1,"seconds":1.000})"));
    const auto wav = run_probe({"audio-wav", "16000", "1"}, fixture("tone.flac"));
    CHECK_EQ(wav.status, 0);
    const auto w = read_wav(wav.out);
    REQUIRE(w.has_value());
    CHECK(w->rate == 16000 && w->channels == 1);
    const auto poster = run_probe({"webm-poster"}, fixture("fake.webm"));
    CHECK_EQ(poster.status, 0);
    CHECK(poster.out == fixture("fake_poster.webp"));
    CHECK_EQ(int{run_probe({"webm-poster"}, fixture("opus.webm")).status}, 2);
    CHECK_EQ(int{run_probe({"nonsense"}, {}).status}, 64);
}

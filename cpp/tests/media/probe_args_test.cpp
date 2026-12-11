// astrala-media-probe's optional MAX_SECONDS argument on audio-info and audio-wav: strict parsing (a decimal in
// (0, 86400], anything else exit 64), the cap enforced (exit 2 "limit"), and the default (300 s) unchanged.
#include "child.hpp"
#include "fixtures.hpp"
#include "test.hpp"

#include <astrala/media/audio.hpp>

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <cmath>
#include <format>
#include <string>
#include <vector>

using namespace astrala::media;

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

namespace {

struct ProbeOut {
    int status = -1;
    std::string out;
};

ProbeOut probe(const std::vector<std::string>& args, const std::vector<std::uint8_t>& input) {
    const auto dir = media_test::repo() / ".test-data/cpp-media/tmp";
    std::filesystem::create_directories(dir);
    const auto in_path = dir / "args-in.bin", out_path = dir / "args-out.bin";
    std::ofstream(in_path, std::ios::binary).write(reinterpret_cast<const char*>(input.data()), static_cast<std::streamsize>(input.size()));
#if ASTRALA_WINDOWS
    ProbeOut res;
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
    ProbeOut res;
    if (posix_spawn(&pid, ASTRALA_MEDIA_PROBE, &fa, nullptr, argv.data(), environ) == 0) {
        int st = 0;
        waitpid(pid, &st, 0);
        res.status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    }
    posix_spawn_file_actions_destroy(&fa);
#endif
    const auto bytes = media_test::read_file(out_path);
    res.out.assign(bytes.begin(), bytes.end());
    std::filesystem::remove(in_path);
    std::filesystem::remove(out_path);
    return res;
}

std::vector<std::uint8_t> clip(double seconds, std::uint32_t rate) {
    Pcm p;
    p.rate = rate;
    p.channels = 1;
    p.samples.resize(static_cast<std::size_t>(seconds * rate));
    for (std::size_t i = 0; i < p.samples.size(); ++i) p.samples[i] = 0.2f * static_cast<float>(std::sin(static_cast<double>(i) * 0.05));
    return write_wav(p).value_or(std::vector<std::uint8_t>());
}

}   // namespace

TEST(probe_max_seconds_default_unchanged) {
    const auto c = clip(2.0, 8000);
    const auto info = probe({"audio-info"}, c);
    CHECK_EQ(info.status, 0);
    CHECK(info.out.find("\"seconds\":2.000") != std::string::npos);
    const auto wav = probe({"audio-wav", "16000", "1"}, c);
    CHECK_EQ(wav.status, 0);
    CHECK(wav.out.starts_with("RIFF"));
    // Over the default 300 s: refused without a cap, accepted with one.
    const auto longer = clip(301.0, 1000);
    CHECK_EQ(probe({"audio-info"}, longer).status, 2);
    CHECK_EQ(probe({"audio-wav", "8000", "1"}, longer).status, 2);
    const auto capped = probe({"audio-info", "400"}, longer);
    CHECK_EQ(capped.status, 0);
    CHECK(capped.out.find("\"seconds\":301.000") != std::string::npos);
    const auto dec = probe({"audio-wav", "8000", "1", "400.000"}, longer);
    CHECK_EQ(dec.status, 0);
    const std::vector<std::uint8_t> got(dec.out.begin(), dec.out.end());
    const auto pcm = read_wav(got, AudioLimits{.max_input_bytes = got.size(), .max_seconds = 400});
    REQUIRE(pcm.has_value());
    CHECK(pcm->seconds() > 300.5 && pcm->seconds() <= 301.0);   // past the old 300 s cap (the resampler ends ~63 ms short)
}

TEST(probe_max_seconds_enforced) {
    const auto c = clip(2.0, 8000);
    CHECK_EQ(probe({"audio-info", "1.5"}, c).status, 2);
    CHECK_EQ(probe({"audio-wav", "16000", "1", "1.5"}, c).status, 2);
    CHECK_EQ(probe({"audio-info", "2.5"}, c).status, 0);
    CHECK_EQ(probe({"audio-wav", "16000", "1", "2.5"}, c).status, 0);
    CHECK_EQ(probe({"audio-info", "86400"}, c).status, 0);
}

TEST(probe_max_seconds_bad_values_are_usage_errors) {
    const auto c = clip(0.5, 8000);
    for (const char* bad : {"0", "-1", "86400.5", "1e9", "nan", "inf", "abc", "1.5x", "", " 2", "0x10"}) {
        CHECK_EQ(probe({"audio-info", bad}, c).status, 64);
        CHECK_EQ(probe({"audio-wav", "16000", "1", bad}, c).status, 64);
    }
    CHECK_EQ(probe({"audio-info", "10", "extra"}, c).status, 64);
    CHECK_EQ(probe({"audio-wav", "16000", "1", "10", "extra"}, c).status, 64);
}

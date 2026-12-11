// The public audio probe (audio3d.hpp): the length cap is enforced on what the sandboxed child reports and returns,
// a lying header is refused, and a two-hour clip is never decoded in this process.
#include "a3support.hpp"

// After the app headers: <windows.h> defines macros (DELETE, ...) that would clash with them.
#if ASTRALA_WINDOWS
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace {
using namespace a3t;

std::span<const std::uint8_t> bytes_of(const std::string& s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};   // byte view
}
stdfs::path work() { return stdfs::path(scratch()) / "probe-work"; }
std::size_t peak_bytes() {
#if ASTRALA_WINDOWS
    PROCESS_MEMORY_COUNTERS c{};
    c.cb = sizeof c;
    if (!::K32GetProcessMemoryInfo(::GetCurrentProcess(), &c, sizeof c)) return 0;
    return c.PeakWorkingSetSize;
#else
    rusage u{};
    ::getrusage(RUSAGE_SELF, &u);
    return static_cast<std::size_t>(u.ru_maxrss);   // bytes on macOS
#endif
}
}   // namespace

TEST(probe_cap_just_under_and_just_over) {
    const std::string under = wav_tone(9.5, 16000), over = wav_tone(10.5, 16000);
    auto p = A3::probe_audio_child(work(), bytes_of(under), 10.0);
    REQUIRE(p.has_value());
    CHECK(p->seconds > 9.4 && p->seconds < 9.6);
    auto w = A3::decode_wav_child(work(), bytes_of(under), 16000, 10.0);
    REQUIRE(w.has_value());
    CHECK(w->size() >= static_cast<std::size_t>(9.5 * 16000 * 2));
    CHECK(w->size() <= static_cast<std::size_t>(10.0 * 16000 * 2) + 1024);

    auto po = A3::probe_audio_child(work(), bytes_of(over), 10.0);
    REQUIRE(!po.has_value());
    CHECK_EQ(po.error().code, "limit");
    CHECK_EQ(po.error().status, 413);
    auto wo = A3::decode_wav_child(work(), bytes_of(over), 16000, 10.0);
    REQUIRE(!wo.has_value());
    CHECK_EQ(wo.error().code, "limit");
    // Not audio, with a cap passed to the child: 415, never 413 (the child tells the two apart by its refusal code).
    const std::string text = std::string(4096, 'x');
    auto pt = A3::probe_audio_child(work(), bytes_of(text), 10.0);
    REQUIRE(!pt.has_value());
    CHECK(pt.error().code != "limit");
    CHECK_EQ(pt.error().status, 415);
    auto wt = A3::decode_wav_child(work(), bytes_of(text), 16000, 10.0);
    REQUIRE(!wt.has_value());
    CHECK_EQ(wt.error().status, 415);
    CHECK_EQ(wo.error().status, 413);
    // The default cap is the child's 300 s; bad caps are refused before anything runs.
    CHECK(A3::probe_audio_child(work(), bytes_of(over)).has_value());
    for (double bad : {0.0, -1.0, 1e9, std::nan("")}) {
        auto b = A3::decode_wav_child(work(), bytes_of(under), 16000, bad);
        CHECK(!b.has_value() && b.error().code == "invalid");
    }
    CHECK(!A3::decode_wav_child(work(), bytes_of(under), 0, 10.0).has_value());
}

TEST(probe_lying_header_refused) {
    const std::string liar = wav_liar(7200);   // the header says two hours, 4 KiB of samples follow
    auto p = A3::probe_audio_child(work(), bytes_of(liar), 3600.0);
    CHECK(!p.has_value());
    auto w = A3::decode_wav_child(work(), bytes_of(liar), 16000, 3600.0);
    CHECK(!w.has_value());
    auto n = A3::audioin::normalize(work(), bytes_of(liar), "wav");
    REQUIRE(!n.has_value());
    CHECK(n.error().status == 413 || n.error().status == 415);
}

TEST(two_hour_silent_clip_does_not_grow_server_memory) {
    const std::string clip = wav_tone(7200, 1500, 0.0);   // 21.6 MB of real, honest, silent WAV
    REQUIRE(clip.size() < 25u * 1024 * 1024);
    const std::size_t before = peak_bytes();
    // Decoded here at 16 kHz float that would be 460 MB; the child refuses it and nothing comes back.
    auto p = A3::probe_audio_child(work(), bytes_of(clip), 3600.0);
    REQUIRE(!p.has_value());
    CHECK_EQ(p.error().code, "limit");
    auto w = A3::decode_wav_child(work(), bytes_of(clip), 16000, 3600.0);
    REQUIRE(!w.has_value());
    CHECK_EQ(w.error().code, "limit");
    auto n = A3::audioin::normalize(work(), bytes_of(clip), "wav");
    REQUIRE(!n.has_value());
    CHECK_EQ(n.error().status, 413);
    // Bound: each child call copies the 21.6 MB input into its stdin buffer (ASan's quarantine keeps the three
    // copies alive); decoding in this process would add about 460 MB (measured: +504 MB when the test decodes here).
    const std::size_t grown = peak_bytes() - before;
    if (grown >= 160u << 20) std::println("peak memory grew by {} bytes", grown);
    CHECK(grown < 160u << 20);
}

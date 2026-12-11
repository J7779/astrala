// The 1 GiB memory reserve (proc/memguard.hpp): spare memory, the fit check, weight file sizes and the running watch.
#include <filesystem>
#include <fstream>

#include "astrala/proc/memguard.hpp"
#include "common.hpp"

using namespace astrala;
using namespace astrala::proc;
using namespace std::chrono_literals;

namespace {

constexpr std::uint64_t GiB = std::uint64_t{1} << 30;

// Replaces the memory reading for one test: total 64 GiB, `available` bytes available.
struct FakeMemory {
    std::uint64_t available;
    explicit FakeMemory(std::uint64_t avail) : available(avail) {
        set_memory_source([this]() -> Result<SystemMemory> {
            SystemMemory m;
            m.total = 64 * GiB;
            m.available = available;
            m.used = m.total - available;
            m.page_size = 16384;
            return m;
        });
    }
    ~FakeMemory() { set_memory_source({}); }
    FakeMemory(const FakeMemory&) = delete;
    FakeMemory& operator=(const FakeMemory&) = delete;
};

}   // namespace

TEST(spare_memory_keeps_one_gib_back) {
    {
        FakeMemory mem(10 * GiB);
        auto s = spare_memory();
        REQUIRE(s.has_value());
        CHECK_EQ(*s, 9 * GiB);
    }
    {
        FakeMemory mem(GiB / 2);   // already under the reserve: nothing may be taken
        CHECK_EQ(*spare_memory(), 0u);
    }
    // The real reading: total - used - reserve, never more than total.
    auto real = spare_memory();
    REQUIRE(real.has_value());
    CHECK(*real < system_memory()->total);
}

TEST(check_fits_refuses_what_would_eat_the_reserve) {
    FakeMemory mem(10 * GiB);
    CHECK(check_fits(9 * GiB, "the test").has_value());            // exactly the spare amount: fits
    auto no = check_fits(9 * GiB + 1, "the model X");
    REQUIRE(!no.has_value());
    CHECK_EQ(no.error().code, std::string("memory"));
    CHECK(no.error().message.find("the model X") != std::string::npos);
    CHECK(no.error().message.find("1 GB free") != std::string::npos);
    CHECK(no.error().message.find("9.7 GB") != std::string::npos);  // 9 GiB + 1 shown in decimal GB
    CHECK(check_fits_in(GiB, GiB, "x").has_value());
    CHECK(!check_fits_in(GiB + 1, GiB, "x").has_value());
    CHECK_EQ(format_gb(1'500'000'000), std::string("1.5 GB"));
}

TEST(weight_file_bytes_counts_only_existing_weight_files) {
    const auto dir = proctest::scratch() / "memguard";
    std::filesystem::create_directories(dir);
    const auto write = [&](const std::string& name, std::size_t n) {
        std::ofstream(dir / name, std::ios::binary) << std::string(n, 'x');
        return (dir / name).string();
    };
    const auto a = write("a.gguf", 1000);
    const auto b = write("b.SafeTensors", 500);
    const auto c = write("c.bin", 300);   // not a weight file Astrala loads
    std::filesystem::create_directories(dir / "d.gguf");
    std::vector<std::string> argv{"sd-cli", "--diffusion-model", a, "--vae", b, "--x", c, (dir / "d.gguf").string(),
                                  (dir / "missing.gguf").string(), "--flag.gguf"};
    CHECK_EQ(weight_file_bytes(argv), 1500u);
}

TEST(low_memory_watch_needs_consecutive_readings_under_the_reserve) {
    FakeMemory mem(GiB + GiB / 2);   // settled close to the reserve: no fast fall, so readings are counted
    LowMemoryWatch w(100ms, 2);
    auto t = std::chrono::steady_clock::now();
    CHECK(!w.low(t));
    CHECK_EQ(w.last_available(), GiB + GiB / 2);
    mem.available = GiB - 1;
    CHECK(!w.low(t += 100ms));                 // one reading under: not yet
    CHECK(!w.low(t + 50ms));                   // inside the interval: no new reading, same answer
    mem.available = GiB + GiB / 8;
    CHECK(!w.low(t += 100ms));                 // back over: the count starts again
    mem.available = GiB / 2 + GiB / 8;   // under the reserve, but not a fast fall from 1.5 GiB
    CHECK(!w.low(t += 100ms));
    CHECK(w.low(t += 100ms));                  // two readings in a row under the reserve
    CHECK(w.low(t + 10ms));                    // stays true until reset
    w.reset();
    CHECK(!w.low(t += 100ms));
    CHECK(!low_memory_message("the model Y").empty());
    CHECK(low_memory_message("the model Y").find("less than 1 GB") != std::string::npos);
}

// A runaway fall (2026-12-10: 5-8 GB a second) is stopped before the reserve is reached: under 3 GiB after a drop of
// more than 1 GiB within half a second. A model that settles near the reserve is not stopped while it holds steady.
TEST(low_memory_watch_stops_a_fast_fall_before_the_reserve) {
    FakeMemory mem(20 * GiB);
    LowMemoryWatch w;   // defaults: 100 ms readings
    CHECK_EQ(kLowMemoryInterval, 100ms);
    auto t = std::chrono::steady_clock::now();
    CHECK(!w.low(t));
    mem.available = 8 * GiB;
    CHECK(!w.low(t += 100ms));                 // falling fast, but still far from the reserve
    mem.available = 2 * GiB + GiB / 2;
    CHECK(w.low(t += 100ms));                  // under 3 GiB and down 5.5 GiB in 0.2 s: stop now, 1.5 GiB above the reserve
    w.reset();
    // Settled near the reserve: steady readings between 1 and 3 GiB never trip it.
    mem.available = GiB + GiB / 2;
    for (int i = 0; i < 30; ++i) CHECK(!w.low(t += 100ms));
    // A slow decline (under 1 GiB per half second) is left to the two-readings rule at the reserve.
    FakeMemory slow(3 * GiB);
    LowMemoryWatch s;
    auto u = std::chrono::steady_clock::now();
    std::uint64_t a = 3 * GiB;
    bool tripped = false;
    for (int i = 0; i < 40 && !tripped; ++i) {
        a -= GiB / 16;
        slow.available = a;
        tripped = s.low(u += 100ms);
        if (tripped) CHECK(a < kMemoryReserve);
    }
    CHECK(tripped);
}

TEST(memory_source_failure_is_not_a_refusal) {
    set_memory_source([]() -> Result<SystemMemory> { return fail("io", "no reading"); });
    CHECK(check_fits(1000 * GiB, "x").has_value());   // the running watch still applies
    LowMemoryWatch w(1ms, 1);
    CHECK(!w.low());
    set_memory_source({});
}

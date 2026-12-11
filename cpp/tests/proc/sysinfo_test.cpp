// System information: plausibility on this machine, peak memory of a child.
#include <unistd.h>

#include "astrala/proc/sysinfo.hpp"
#include "common.hpp"

using namespace astrala::proc;
using namespace std::chrono_literals;

TEST(system_memory_is_plausible) {
    auto m = system_memory();
    REQUIRE(m.has_value());
    CHECK(m->total >= (std::uint64_t{4} << 30));
    CHECK(m->used <= m->total);
    CHECK(m->used > 0);
    CHECK_EQ(m->available, m->total - m->used);
    CHECK(m->page_size == 16384 || m->page_size == 4096);
    CHECK(memory_pressure() != MemoryPressure::unknown);
    CHECK(!to_string(memory_pressure()).empty());
}

TEST(process_memory_of_self_and_missing_pid) {
    auto me = process_memory(::getpid());
    REQUIRE(me.has_value());
    CHECK(me->resident > (std::uint64_t{1} << 20));
    CHECK(me->held() >= me->resident);
    CHECK(me->lifetime_max_footprint >= me->footprint);
    CHECK(process_footprint(::getpid()).has_value());
    CHECK(!process_memory(0));
    CHECK(!process_footprint(-1));
    CHECK(!process_memory(99999999));
}

TEST(peak_memory_of_a_child) {
    auto o = proctest::py({"alloc", "200", "1.5"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    PeakMemoryWatch watch(p->pid(), 100ms);
    LineReader r(p->take_stdout());
    auto held = r.next(30s);
    REQUIRE(held && *held);
    std::this_thread::sleep_for(500ms);
    CHECK(watch.peak_resident() >= (std::uint64_t{180} << 20));
    CHECK(p->wait().success());
    REQUIRE(p->peak_rss().has_value());
    CHECK(*p->peak_rss() >= (std::uint64_t{180} << 20));
}

TEST(cpu_os_disk_gpu_uuid) {
    const auto c = cpu_info();
    CHECK(c.logical > 0);
    CHECK(c.physical > 0);
    CHECK(!c.brand.empty());
    CHECK(!c.model.empty());
    const auto v = os_version();
    CHECK(!v.empty());
    CHECK(v.find('.') != std::string::npos);
    auto d = disk_space("/");
    REQUIRE(d.has_value());
    CHECK(d->total > 0);
    CHECK(d->free <= d->total);
    auto missing = disk_space("/definitely/not/here");
    REQUIRE(!missing);
    CHECK_EQ(missing.error().code, std::string("not_found"));
    const auto g = gpu_memory();
    if (g.in_use) CHECK(*g.in_use < (std::uint64_t{1} << 50));
    auto u = hardware_uuid();
#if ASTRALA_LINUX
    if (!u && u.error().code == "not_found") {   // minimal containers have an empty /etc/machine-id
        CHECK(u.error().message.find("/etc/machine-id") != std::string::npos);   // says where it looked
        std::fputs("NOTE cpu_os_disk_gpu_uuid: no machine id on this system, hardware_uuid() checks skipped\n", stderr);
        return;
    }
#endif
    REQUIRE(u.has_value());
    CHECK_EQ(u->size(), std::size_t{36});
    CHECK_EQ((*u)[8], '-');
    auto u2 = hardware_uuid();
    CHECK(u2 && *u2 == *u);
}

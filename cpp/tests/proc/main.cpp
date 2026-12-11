// Test executable of the proc library. Like the server binary, it first offers the built-in modes (guardian,
// exec-limits trampoline), plus one test-only mode: a "parent" that starts a child and its guardian and then waits
// to be killed.
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <format>
#include <string_view>

#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "test.hpp"
#if ASTRALA_WINDOWS
#include "common.hpp"
#endif

namespace {

int guardian_parent() {
    astrala::proc::SpawnOptions o;
#if ASTRALA_WINDOWS
    o.argv = {proctest::child_program(), "sleep"};
#else
    o.argv = {"/bin/sleep", "120"};
#endif
    o.group = astrala::proc::Group::new_session;
    auto child = astrala::proc::Process::spawn(o);
    if (!child) return 3;
    auto guardian = astrala::proc::launch_guardian(child->pid());
    if (!guardian) return 4;
    std::fputs(std::format("{} {}\n", child->pid(), guardian->pid()).c_str(), stdout);
    std::fflush(stdout);
#if ASTRALA_WINDOWS
    ::Sleep(120 * 1000);
#else
    ::sleep(120);
#endif
    // the test kills this process with SIGKILL long before
    return 0;
}

// Prints the system figures (compared by hand with astrala/sysinfo.py on the same machine).
int print_sysinfo(const char* pid_text) {
    using namespace astrala::proc;
    if (auto m = system_memory()) {
        std::fputs(std::format("total={} used={} free={} file_backed={} wired={} compressed={} page={}\n", m->total,
                               m->used, m->free, m->file_backed, m->wired, m->compressed, m->page_size).c_str(), stdout);
    }
    const pid_t pid = static_cast<pid_t>(std::atoi(pid_text));
    std::fputs(std::format("footprint({})={}\n", pid, process_footprint(pid).value_or(0)).c_str(), stdout);
    if (auto d = disk_space("/")) std::fputs(std::format("disk_free={} disk_total={}\n", d->free, d->total).c_str(), stdout);
    const auto c = cpu_info();
    const auto g = gpu_memory();
    std::fputs(std::format("cpu={} logical={} physical={} p={} e={} model={} os={} pressure={} gpu_in_use={} gpu_alloc={} "
                           "wired_limit={} uuid={}\n", c.brand, c.logical, c.physical, c.performance, c.efficiency, c.model,
                           os_version(), to_string(memory_pressure()), g.in_use.value_or(0), g.allocated.value_or(0),
                           g.wired_limit.value_or(0), hardware_uuid().value_or("?")).c_str(), stdout);
    return 0;
}

}   // namespace

int main(int argc, char** argv) {
    if (auto code = astrala::proc::run_builtin_mode(argc, argv)) return *code;
    if (argc == 2 && std::string_view(argv[1]) == "--test-guardian-parent") return guardian_parent();
    if (argc == 3 && std::string_view(argv[1]) == "--print-sysinfo") return print_sysinfo(argv[2]);
    return astrala::test::run_all(argc, argv);
}

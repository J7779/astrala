// System information on Linux: /proc/meminfo, /proc/pressure/memory, /proc/<pid>/status, /proc/cpuinfo, sysfs,
// /etc/os-release, statvfs, /etc/machine-id. The macOS figures they stand in for are named in sysinfo.hpp.
#include <dirent.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "astrala/proc/sysinfo.hpp"

namespace astrala::proc {
namespace {

std::string trim(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string first_line(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    if (!in || !std::getline(in, line)) return {};
    std::string out;
    for (const char c : line) {
        if (c != '\0') out += c;   // device-tree strings end in NUL
    }
    return trim(out);
}

// "Key:   123 kB" lines (meminfo, status) -> bytes.
std::map<std::string, std::uint64_t, std::less<>> kb_table(const std::string& path) {
    std::map<std::string, std::uint64_t, std::less<>> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::istringstream rest(line.substr(colon + 1));
        std::uint64_t v = 0;
        std::string unit;
        if (!(rest >> v)) continue;
        rest >> unit;
        out[line.substr(0, colon)] = unit == "kB" ? v * 1024u : v;
    }
    return out;
}

std::uint64_t get(const std::map<std::string, std::uint64_t, std::less<>>& t, std::string_view k) {
    const auto it = t.find(k);
    return it == t.end() ? 0 : it->second;
}

// "some avg10=1.23 ..." -> 1.23
std::optional<double> pressure_avg10(const std::string& line) {
    const auto at = line.find("avg10=");
    if (at == std::string::npos) return std::nullopt;
    double v = 0;
    const char* b = line.data() + at + 6;
    const auto r = std::from_chars(b, line.data() + line.size(), v);
    if (r.ec != std::errc()) return std::nullopt;
    return v;
}

}   // namespace

Result<SystemMemory> system_memory() {
    const auto t = kb_table("/proc/meminfo");
    SystemMemory m;
    m.total = get(t, "MemTotal");
    if (m.total == 0) return fail("io", "/proc/meminfo is not available");
    const long page = ::sysconf(_SC_PAGESIZE);
    m.page_size = page > 0 ? static_cast<std::uint64_t>(page) : 4096;
    m.free = get(t, "MemFree");
    m.file_backed = get(t, "Active(file)") + get(t, "Inactive(file)");
    m.wired = get(t, "Unevictable");
    m.compressed = get(t, "Zswap");
    // MemAvailable is the kernel's own estimate of what can be had without swapping (free + reclaimable cache).
    std::uint64_t available = t.contains("MemAvailable") ? get(t, "MemAvailable") : m.free + m.file_backed;
    available = std::min(available, m.total);
    m.used = m.total - available;
    m.available = m.total - m.used;
    return m;
}

MemoryPressure memory_pressure() noexcept {
    try {
        std::ifstream in("/proc/pressure/memory");
        std::string line;
        std::optional<double> some, full;
        while (std::getline(in, line)) {
            if (line.starts_with("some")) some = pressure_avg10(line);
            else if (line.starts_with("full")) full = pressure_avg10(line);
        }
        if (some || full) {
            if (full.value_or(0) >= 10.0) return MemoryPressure::critical;
            if (some.value_or(0) >= 10.0) return MemoryPressure::warning;
            return MemoryPressure::normal;
        }
        // No PSI (older kernels, some containers): judge by what is available.
        auto m = system_memory();
        if (!m) return MemoryPressure::unknown;
        if (m->available * 20 < m->total) return MemoryPressure::critical;   // under 5 %
        if (m->available * 10 < m->total) return MemoryPressure::warning;    // under 10 %
        return MemoryPressure::normal;
    } catch (...) {
        return MemoryPressure::unknown;
    }
}

namespace {

std::optional<ProcessMemory> one_process(pid_t pid) {
    const auto t = kb_table(std::format("/proc/{}/status", pid));
    if (!t.contains("VmRSS")) return std::nullopt;
    ProcessMemory m;
    m.resident = get(t, "VmRSS");
    // The private memory the process holds (the nearest Linux figure to the macOS physical footprint).
    m.footprint = get(t, "RssAnon") + get(t, "RssShmem") + get(t, "VmSwap");
    m.lifetime_max_footprint = std::max({get(t, "VmHWM"), m.footprint, m.resident});
    return m;
}

bool is_bubblewrap(pid_t pid) {
    std::error_code ec;
    const auto exe = std::filesystem::read_symlink(std::format("/proc/{}/exe", pid), ec);
    return !ec && exe == std::filesystem::path(kBubblewrap);
}

}   // namespace

Result<ProcessMemory> process_memory(pid_t pid) {
    if (pid <= 0) return fail("invalid", "invalid pid");
    auto m = one_process(pid);
    if (!m) return fail("not_found", "no such process");
    if (!is_bubblewrap(pid)) return *m;
    // A sandboxed program (sandbox.hpp): bubblewrap is only the wrapper, the memory is held by what runs inside.
    // Count every process of the sandbox (bounded).
    std::vector<pid_t> todo = child_pids(pid);
    std::size_t seen = 0;
    while (!todo.empty() && seen < 256) {
        const pid_t p = todo.back();
        todo.pop_back();
        ++seen;
        if (auto c = one_process(p)) {
            m->resident += c->resident;
            m->footprint += c->footprint;
            m->lifetime_max_footprint += c->lifetime_max_footprint;
        }
        for (const pid_t k : child_pids(p)) todo.push_back(k);
    }
    return *m;
}

CpuInfo cpu_info() {
    CpuInfo c;
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    c.logical = online > 0 ? static_cast<unsigned>(online) : 0;
    // Physical cores: distinct (package, core) pairs of the online CPUs.
    std::set<std::pair<std::string, std::string>> cores;
    if (DIR* d = ::opendir("/sys/devices/system/cpu")) {
        while (const dirent* e = ::readdir(d)) {
            const std::string_view n(e->d_name);
            if (!n.starts_with("cpu") || n.size() < 4 || !std::all_of(n.begin() + 3, n.end(), [](char ch) { return ch >= '0' && ch <= '9'; }))
                continue;
            const std::string base = "/sys/devices/system/cpu/" + std::string(n) + "/topology/";
            const auto core = first_line(base + "core_id");
            if (core.empty()) continue;
            cores.emplace(first_line(base + "physical_package_id"), core);
        }
        ::closedir(d);
    }
    c.physical = cores.empty() ? c.logical : static_cast<unsigned>(cores.size());
    std::ifstream in("/proc/cpuinfo");
    std::string line;
    std::string implementer;
    while (std::getline(in, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const auto key = trim(line.substr(0, colon));
        const auto value = trim(line.substr(colon + 1));
        if (c.brand.empty() && (key == "model name" || key == "Model" || key == "cpu model")) c.brand = value;
        if (implementer.empty() && key == "CPU implementer") implementer = value;
    }
    struct utsname u {};
    const bool have_uname = ::uname(&u) == 0;
    const std::string machine = have_uname ? std::string(u.machine, ::strnlen(u.machine, sizeof u.machine)) : "";
    if (c.brand.empty()) {
        c.brand = implementer == "0x61" ? "Apple (" + machine + ")"
                  : implementer.empty() ? machine
                                        : std::format("{} (implementer {})", machine, implementer);
    }
    for (const char* p : {"/sys/devices/virtual/dmi/id/product_name", "/sys/firmware/devicetree/base/model"}) {
        if (c.model.empty()) c.model = first_line(p);
    }
    if (c.model.empty()) c.model = machine;
    return c;
}

std::string os_version() {
    std::ifstream in("/etc/os-release");
    std::string line;
    while (std::getline(in, line)) {
        if (!line.starts_with("VERSION_ID=")) continue;
        std::string v = line.substr(11);
        std::erase(v, '"');
        return trim(v);
    }
    struct utsname u {};
    if (::uname(&u) == 0) return std::string(u.release, ::strnlen(u.release, sizeof u.release));
    return {};
}

Result<DiskSpace> disk_space(const std::filesystem::path& path) {
    struct statvfs st {};
    if (::statvfs(path.c_str(), &st) != 0) {
        return fail(errno == ENOENT ? "not_found" : "io", std::format("statvfs failed: {}", std::strerror(errno)));
    }
    DiskSpace d;
    d.total = std::uint64_t{st.f_blocks} * st.f_frsize;
    d.free = std::uint64_t{st.f_bavail} * st.f_frsize;
    return d;
}

GpuMemory gpu_memory() { return {}; }   // no unified GPU memory figures on Linux (nullopt = unknown)

// The installation's machine id, upper-case in the 8-4-4-4-12 form of IOPlatformUUID. Stable across runs (never
// random): /etc/machine-id, else /var/lib/dbus/machine-id, else the firmware UUID (/sys/class/dmi/id/product_uuid,
// often readable by root only). Minimal containers have none of them: error "not_found".
Result<std::string> hardware_uuid() {
    const auto well_formed = [](const std::string& s) {
        return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
    };
    std::string id;
    for (const char* p : {"/etc/machine-id", "/var/lib/dbus/machine-id", "/sys/class/dmi/id/product_uuid"}) {
        std::string v = first_line(p);
        std::erase(v, '-');
        if (well_formed(v)) {
            id = std::move(v);
            break;
        }
    }
    if (id.empty())
        return fail("not_found", "This system has no machine id: /etc/machine-id and /var/lib/dbus/machine-id are empty or "
                                 "missing and the firmware UUID (/sys/class/dmi/id/product_uuid) cannot be read. Run "
                                 "systemd-machine-id-setup (or dbus-uuidgen --ensure) once, or give the container a "
                                 "machine id.");
    std::string out;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) out += '-';
        out += static_cast<char>(std::toupper(static_cast<unsigned char>(id[i])));
    }
    return out;
}

}   // namespace astrala::proc

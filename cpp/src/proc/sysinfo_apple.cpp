// System information through public macOS C APIs (the portable parts are in sysinfo.cpp).
// Matches: astrala/sysinfo.py (system_memory: hw.memsize and vm_stat free + speculative + file-backed pages;
// process_footprint: proc_pid_rusage RUSAGE_INFO_V2, max(phys_footprint, resident_size)), astrala/imagegen.py
// (_watch_memory), astrala/insights.py (shutil.disk_usage(...).free).
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libproc.h>
#include <mach/mach.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

#include <array>
#include <cerrno>
#include <condition_variable>
#include <mutex>
#include <cstring>
#include <format>
#include <vector>

#include "astrala/proc/sysinfo.hpp"

namespace astrala::proc {
namespace {

template <class T>
std::optional<T> sysctl_value(const char* name) noexcept {
    T v{};
    std::size_t len = sizeof(v);
    if (::sysctlbyname(name, &v, &len, nullptr, 0) != 0 || len != sizeof(v)) return std::nullopt;
    return v;
}

std::string sysctl_string(const char* name) {
    std::size_t len = 0;
    if (::sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0 || len > 4096) return {};
    std::vector<char> buf(len + 1, '\0');
    if (::sysctlbyname(name, buf.data(), &len, nullptr, 0) != 0) return {};
    return std::string(buf.data(), ::strnlen(buf.data(), std::min(len, buf.size())));
}

// Owns one Mach send right (host port).
class HostPort {
public:
    HostPort() noexcept : port_(::mach_host_self()) {}
    ~HostPort() {
        if (port_ != MACH_PORT_NULL) (void)::mach_port_deallocate(::mach_task_self(), port_);
    }
    HostPort(const HostPort&) = delete;
    HostPort& operator=(const HostPort&) = delete;
    [[nodiscard]] mach_port_t get() const noexcept { return port_; }

private:
    mach_port_t port_;
};

// Owns a CoreFoundation reference.
class CfRef {
public:
    explicit CfRef(CFTypeRef r = nullptr) noexcept : ref_(r) {}
    ~CfRef() {
        if (ref_ != nullptr) ::CFRelease(ref_);
    }
    CfRef(const CfRef&) = delete;
    CfRef& operator=(const CfRef&) = delete;
    [[nodiscard]] CFTypeRef get() const noexcept { return ref_; }

private:
    CFTypeRef ref_;
};

// Owns an IOKit object.
class IoObject {
public:
    explicit IoObject(io_object_t o = IO_OBJECT_NULL) noexcept : obj_(o) {}
    ~IoObject() {
        if (obj_ != IO_OBJECT_NULL) (void)::IOObjectRelease(obj_);
    }
    IoObject(const IoObject&) = delete;
    IoObject& operator=(const IoObject&) = delete;
    [[nodiscard]] io_object_t get() const noexcept { return obj_; }

private:
    io_object_t obj_;
};

std::optional<std::uint64_t> dict_number(CFDictionaryRef dict, const char* key) {
    const CfRef k(::CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8));
    if (k.get() == nullptr) return std::nullopt;
    const CFTypeRef v = ::CFDictionaryGetValue(dict, k.get());
    if (v == nullptr || ::CFGetTypeID(v) != ::CFNumberGetTypeID()) return std::nullopt;
    std::int64_t out = 0;
    if (!::CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberSInt64Type, &out) || out < 0) return std::nullopt;
    return static_cast<std::uint64_t>(out);
}

}   // namespace

Result<SystemMemory> system_memory() {
    SystemMemory m;
    const auto total = sysctl_value<std::uint64_t>("hw.memsize");
    if (!total) return fail("io", "hw.memsize is not available");
    m.total = *total;
    const HostPort host;
    vm_size_t page = 0;
    if (::host_page_size(host.get(), &page) != KERN_SUCCESS || page == 0) return fail("io", "host_page_size failed");
    m.page_size = page;
    vm_statistics64_data_t vs{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    // C API boundary: host_statistics64 fills the vm_statistics64 structure through an integer_t pointer.
    if (::host_statistics64(host.get(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vs), &count) != KERN_SUCCESS) {
        return fail("io", "host_statistics64 failed");
    }
    const std::uint64_t pg = m.page_size;
    m.free = (std::uint64_t{vs.free_count} + vs.speculative_count) * pg;
    m.file_backed = std::uint64_t{vs.external_page_count} * pg;
    m.wired = std::uint64_t{vs.wire_count} * pg;
    m.compressed = std::uint64_t{vs.compressor_page_count} * pg;
    const std::uint64_t reclaimable = m.free + m.file_backed;
    m.used = reclaimable >= m.total ? 0 : m.total - reclaimable;
    m.available = m.total - m.used;
    return m;
}

MemoryPressure memory_pressure() noexcept {
    const auto level = sysctl_value<int>("kern.memorystatus_vm_pressure_level");
    if (!level) return MemoryPressure::unknown;
    switch (*level) {
    case 1: return MemoryPressure::normal;
    case 2: return MemoryPressure::warning;
    case 4: return MemoryPressure::critical;
    default: return MemoryPressure::unknown;
    }
}

Result<ProcessMemory> process_memory(pid_t pid) {
    if (pid <= 0) return fail("invalid", "invalid pid");
    rusage_info_v4 info{};
    // C API boundary: proc_pid_rusage writes the flavour's structure through an rusage_info_t* (void**) parameter.
    if (::proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) != 0) {
        return fail("not_found", "no such process");
    }
    return ProcessMemory{info.ri_phys_footprint, info.ri_resident_size, info.ri_lifetime_max_phys_footprint};
}

CpuInfo cpu_info() {
    CpuInfo c;
    c.logical = sysctl_value<unsigned>("hw.logicalcpu").value_or(0);
    c.physical = sysctl_value<unsigned>("hw.physicalcpu").value_or(0);
    c.performance = sysctl_value<unsigned>("hw.perflevel0.physicalcpu").value_or(0);
    c.efficiency = sysctl_value<unsigned>("hw.perflevel1.physicalcpu").value_or(0);
    c.brand = sysctl_string("machdep.cpu.brand_string");
    c.model = sysctl_string("hw.model");
    return c;
}

std::string os_version() { return sysctl_string("kern.osproductversion"); }

Result<DiskSpace> disk_space(const std::filesystem::path& path) {
    struct statfs st {};
    if (::statfs(path.c_str(), &st) != 0) {
        return fail(errno == ENOENT ? "not_found" : "io", std::format("statfs failed: {}", std::strerror(errno)));
    }
    DiskSpace d;
    d.total = std::uint64_t{st.f_blocks} * st.f_bsize;
    d.free = std::uint64_t{st.f_bavail} * st.f_bsize;
    return d;
}

GpuMemory gpu_memory() {
    GpuMemory g;
    if (auto mb = sysctl_value<int>("iogpu.wired_limit_mb"); mb && *mb > 0) {
        g.wired_limit = static_cast<std::uint64_t>(*mb) * 1024u * 1024u;
    }
    io_iterator_t it = IO_OBJECT_NULL;
    if (::IOServiceGetMatchingServices(kIOMainPortDefault, ::IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) {
        return g;
    }
    const IoObject iter(it);
    while (true) {
        const IoObject entry(::IOIteratorNext(iter.get()));
        if (entry.get() == IO_OBJECT_NULL) break;
        const CfRef key(::CFStringCreateWithCString(kCFAllocatorDefault, "PerformanceStatistics", kCFStringEncodingUTF8));
        const CfRef stats(::IORegistryEntryCreateCFProperty(entry.get(), static_cast<CFStringRef>(key.get()),
                                                            kCFAllocatorDefault, 0));
        if (stats.get() == nullptr || ::CFGetTypeID(stats.get()) != ::CFDictionaryGetTypeID()) continue;
        const auto dict = static_cast<CFDictionaryRef>(stats.get());
        if (auto v = dict_number(dict, "In use system memory")) g.in_use = g.in_use.value_or(0) + *v;
        if (auto v = dict_number(dict, "Alloc system memory")) g.allocated = g.allocated.value_or(0) + *v;
    }
    return g;
}

Result<std::string> hardware_uuid() {
    const IoObject dev(::IOServiceGetMatchingService(kIOMainPortDefault, ::IOServiceMatching("IOPlatformExpertDevice")));
    if (dev.get() == IO_OBJECT_NULL) return fail("not_found", "IOPlatformExpertDevice not found");
    const CfRef key(::CFStringCreateWithCString(kCFAllocatorDefault, kIOPlatformUUIDKey, kCFStringEncodingUTF8));
    const CfRef value(::IORegistryEntryCreateCFProperty(dev.get(), static_cast<CFStringRef>(key.get()), kCFAllocatorDefault, 0));
    if (value.get() == nullptr || ::CFGetTypeID(value.get()) != ::CFStringGetTypeID()) {
        return fail("not_found", "IOPlatformUUID not available");
    }
    std::array<char, 128> buf{};
    if (!::CFStringGetCString(static_cast<CFStringRef>(value.get()), buf.data(), static_cast<CFIndex>(buf.size()),
                              kCFStringEncodingUTF8)) {
        return fail("io", "IOPlatformUUID could not be read");
    }
    std::string out(buf.data(), ::strnlen(buf.data(), buf.size()));
    if (out.size() != 36) return fail("io", "unexpected IOPlatformUUID format");
    return out;
}

}   // namespace astrala::proc

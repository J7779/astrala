// System information on Windows: GlobalMemoryStatusEx, GetPerformanceInfo, memory resource notifications,
// GetProcessMemoryInfo, GetLogicalProcessorInformationEx, the registry (processor name, system model, MachineGuid),
// RtlGetVersion, GetDiskFreeSpaceExW. The macOS figures they stand in for are named in sysinfo.hpp.
#include <windows.h>
// after windows.h:
#include <psapi.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <vector>

#include "astrala/proc/sysinfo.hpp"
#include "win_util.hpp"

namespace astrala::proc {
namespace {

std::string trim(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// A REG_SZ value of HKEY_LOCAL_MACHINE (64-bit view), "" if missing.
std::string registry_string(const wchar_t* key, const wchar_t* value) {
    std::array<wchar_t, 512> buf{};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    if (::RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf.data(), &size) !=
        ERROR_SUCCESS) {
        return {};
    }
    std::size_t n = size / sizeof(wchar_t);
    while (n > 0 && buf[n - 1] == L'\0') --n;
    return trim(win::narrow(std::wstring_view(buf.data(), n)));
}

}   // namespace

Result<SystemMemory> system_memory() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (::GlobalMemoryStatusEx(&ms) == 0) return fail("io", "GlobalMemoryStatusEx failed: " + win::last_error_text());
    PERFORMANCE_INFORMATION pi{};
    pi.cb = sizeof pi;
    const bool have_perf = ::K32GetPerformanceInfo(&pi, sizeof pi) != 0;
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    SystemMemory m;
    m.total = ms.ullTotalPhys;
    m.available = std::min<std::uint64_t>(ms.ullAvailPhys, m.total);   // standby (file cache) + free + zeroed pages
    m.used = m.total - m.available;
    m.page_size = si.dwPageSize;
    if (have_perf) {
        const std::uint64_t page = pi.PageSize;
        m.file_backed = std::min<std::uint64_t>(std::uint64_t{pi.SystemCache} * page, m.available);
        m.wired = std::uint64_t{pi.KernelNonpaged} * page;   // nonpaged pool: never paged out
    }
    m.free = m.available - m.file_backed;
    m.compressed = 0;   // the memory compression store is not exposed by a public API
    return m;
}

MemoryPressure memory_pressure() noexcept {
    // The system's own low-memory signal (set when available memory runs short), else the load percentage.
    static const HANDLE low = ::CreateMemoryResourceNotification(LowMemoryResourceNotification);
    BOOL is_low = FALSE;
    if (low != nullptr && ::QueryMemoryResourceNotification(low, &is_low) != 0 && is_low != 0) return MemoryPressure::critical;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (::GlobalMemoryStatusEx(&ms) == 0) return MemoryPressure::unknown;
    if (ms.dwMemoryLoad >= 90) return MemoryPressure::warning;
    return MemoryPressure::normal;
}

Result<ProcessMemory> process_memory(pid_t pid) {
    if (pid <= 0 || pid > 0xFFFFFFFFLL) return fail("invalid", "invalid pid");
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return fail("not_found", "no such process");
    win::Handle owned(h);
    DWORD code = 0;
    if (::GetExitCodeProcess(owned.get(), &code) != 0 && code != STILL_ACTIVE &&
        ::WaitForSingleObject(owned.get(), 0) == WAIT_OBJECT_0) {
        return fail("not_found", "no such process");
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (::K32GetProcessMemoryInfo(owned.get(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc) == 0) {   // the _EX form
        return fail("not_found", "no such process");
    }
    ProcessMemory m;
    m.resident = pmc.WorkingSetSize;
    m.footprint = pmc.PrivateUsage;   // private committed memory (the nearest figure to the physical footprint)
    m.lifetime_max_footprint = std::max<std::uint64_t>({pmc.PeakPagefileUsage, pmc.PeakWorkingSetSize, m.footprint, m.resident});
    return m;
}

CpuInfo cpu_info() {
    CpuInfo c;
    c.logical = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    DWORD len = 0;
    (void)::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    std::vector<std::byte> buf(len);
    if (len > 0 && ::GetLogicalProcessorInformationEx(RelationProcessorCore,
                                                      reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data()),
                                                      &len) != 0) {   // variable-size records in one buffer
        std::vector<BYTE> classes;
        for (std::size_t off = 0; off < len;) {
            const auto* rec = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
            if (rec->Size == 0) break;
            if (rec->Relationship == RelationProcessorCore) classes.push_back(rec->Processor.EfficiencyClass);
            off += rec->Size;
        }
        c.physical = static_cast<unsigned>(classes.size());
        if (!classes.empty()) {
            const auto [lo, hi] = std::ranges::minmax(classes);
            if (lo != hi) {   // hybrid processor: the highest class is the performance cores
                c.performance = static_cast<unsigned>(std::ranges::count(classes, hi));
                c.efficiency = c.physical - c.performance;
            }
        }
    }
    if (c.physical == 0) c.physical = c.logical;
    c.brand = registry_string(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
    c.model = registry_string(L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName");
    if (c.brand.empty()) {
        SYSTEM_INFO si{};
        ::GetNativeSystemInfo(&si);
        c.brand = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "ARM64" : "x86-64";
    }
    if (c.model.empty()) c.model = "PC";
    return c;
}

std::string os_version() {
    // RtlGetVersion reports the real version (GetVersionEx is capped by the application manifest).
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return {};
    const auto fn = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlGetVersion")));   // exported C function
    if (fn == nullptr) return {};
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (fn(&v) != 0) return {};
    return std::format("{}.{}.{}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
}

Result<DiskSpace> disk_space(const std::filesystem::path& path) {
    ULARGE_INTEGER avail{}, total{}, free_all{};
    if (::GetDiskFreeSpaceExW(path.c_str(), &avail, &total, &free_all) == 0) {
        const DWORD e = ::GetLastError();
        const bool missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME;
        return fail(missing ? "not_found" : "io", "GetDiskFreeSpaceEx failed: " + win::error_text(e));
    }
    DiskSpace d;
    d.total = total.QuadPart;
    d.free = avail.QuadPart;   // what this user may still use (quotas applied), as shutil.disk_usage reports
    return d;
}

GpuMemory gpu_memory() { return {}; }   // discrete GPU memory is not part of system memory here (nullopt = unknown)

// The installation's machine id: HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid (64-bit view), upper-case in the
// 8-4-4-4-12 form of IOPlatformUUID. Stable across runs and reboots; a reinstall of Windows (or sysprep) makes a new
// one. Error "not_found" if the value is missing or malformed.
Result<std::string> hardware_uuid() {
    std::string id = registry_string(L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid");
    std::erase(id, '-');
    std::erase(id, '{');
    std::erase(id, '}');
    if (id.size() != 32 || !std::ranges::all_of(id, [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; })) {
        return fail("not_found", "This system has no machine id: the registry value "
                                 "HKLM\\SOFTWARE\\Microsoft\\Cryptography\\MachineGuid is missing or malformed.");
    }
    std::string out;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) out += '-';
        out += static_cast<char>(std::toupper(static_cast<unsigned char>(id[i])));
    }
    return out;
}

}   // namespace astrala::proc

// Item 35 (2026-12-09): this process's own listening sockets, declared in the guarded clients' registry
// (netclient::own_listeners(); Python netguard.register_own_listener in server.py and lanserve). Without it, a
// guarded fetch in local mode (loopback is the owner there) could read or change the owner's data through the
// app's own API, e.g. a crawl redirected to /api/export/sessions.
#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#endif

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <system_error>
#include <vector>
#include <cstring>
#include <format>
#include <mutex>

#include "astrala/app/pipeline.hpp"
#include "internal.hpp"

#if ASTRALA_HAVE_NETCLIENT
#include "astrala/netclient/guard.hpp"
#endif

namespace astrala::app {

Status register_own_listener(std::string_view host, std::uint16_t port) {
    if (port == 0) return fail("io", "The listening port is not known, so it cannot be protected from the app's own tools.");
#if ASTRALA_HAVE_NETCLIENT
    netclient::own_listeners().add(host, port);
    if (!netclient::own_listeners().has_port(port))
        return fail("io", std::format("Could not protect port {} from the app's own tools.", port));
#else
    (void)host;   // no guarded client exists in this build: nothing could reach the port through one
#endif
    return {};
}

void unregister_own_listener(std::string_view host, std::uint16_t port) noexcept {
#if ASTRALA_HAVE_NETCLIENT
    netclient::own_listeners().remove(host, port);
#else
    (void)host;
    (void)port;
#endif
}

std::vector<std::pair<std::string, std::uint16_t>> own_listener_list() {
#if ASTRALA_HAVE_NETCLIENT
    return netclient::own_listeners().list();
#else
    return {};
#endif
}

std::vector<std::uint16_t> listening_ports_of_this_process() {
    std::vector<std::uint16_t> out;
#if ASTRALA_WINDOWS
    // No descriptor table to walk: the system TCP tables list every listening socket with its owning process.
    const DWORD self = ::GetCurrentProcessId();
    for (const ULONG family : {static_cast<ULONG>(AF_INET), static_cast<ULONG>(AF_INET6)}) {
        std::vector<unsigned char> buf;
        DWORD size = 0;
        DWORD rc = ERROR_INSUFFICIENT_BUFFER;
        for (int attempt = 0; attempt < 4 && rc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
            buf.resize(static_cast<std::size_t>(size) + 4096);
            size = static_cast<DWORD>(buf.size());
            rc = ::GetExtendedTcpTable(buf.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_LISTENER, 0);
        }
        if (rc != NO_ERROR) continue;
        // C API boundary: the buffer holds a MIB_TCP(6)TABLE_OWNER_PID of dwNumEntries rows.
        if (family == AF_INET) {
            const auto* t = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
            const MIB_TCPROW_OWNER_PID* rows = &t->table[0];   // declared [ANY_SIZE]: index through a pointer
            for (DWORD i = 0; i < t->dwNumEntries; ++i) {
                const auto& row = rows[i];
                if (row.dwOwningPid != self) continue;
                const auto port = ntohs(static_cast<u_short>(row.dwLocalPort & 0xFFFFu));
                if (port != 0) out.push_back(port);
            }
        } else {
            const auto* t = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
            const MIB_TCP6ROW_OWNER_PID* rows = &t->table[0];
            for (DWORD i = 0; i < t->dwNumEntries; ++i) {
                const auto& row = rows[i];
                if (row.dwOwningPid != self) continue;
                const auto port = ntohs(static_cast<u_short>(row.dwLocalPort & 0xFFFFu));
                if (port != 0) out.push_back(port);
            }
        }
    }
#elif defined(__APPLE__)
    // macOS has no getsockopt(SO_ACCEPTCONN); the kernel's own per-descriptor socket info says LISTEN and the port.
    const pid_t self = ::getpid();
    const int bytes = ::proc_pidinfo(self, PROC_PIDLISTFDS, 0, nullptr, 0);
    if (bytes <= 0) return out;
    std::vector<proc_fdinfo> fds(static_cast<std::size_t>(bytes) / sizeof(proc_fdinfo) + 16);
    const int got = ::proc_pidinfo(self, PROC_PIDLISTFDS, 0, fds.data(), static_cast<int>(fds.size() * sizeof(proc_fdinfo)));
    if (got <= 0) return out;
    fds.resize(static_cast<std::size_t>(got) / sizeof(proc_fdinfo));
    for (const proc_fdinfo& fd : fds) {
        if (fd.proc_fdtype != PROX_FDTYPE_SOCKET) continue;
        socket_fdinfo info{};
        if (::proc_pidfdinfo(self, fd.proc_fd, PROC_PIDFDSOCKETINFO, &info, sizeof info) < static_cast<int>(sizeof info)) continue;
        if (info.psi.soi_kind != SOCKINFO_TCP || info.psi.soi_proto.pri_tcp.tcpsi_state != TSI_S_LISTEN) continue;
        const auto port = ntohs(static_cast<std::uint16_t>(info.psi.soi_proto.pri_tcp.tcpsi_ini.insi_lport));
        if (port != 0) out.push_back(port);
    }
#else
    // Every open descriptor: /proc/self/fd on Linux (the descriptor limit can be very large in containers), else
    // 0 .. getdtablesize().
    std::vector<int> candidates;
#if ASTRALA_LINUX
    {
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator("/proc/self/fd", ec); !ec && it != std::filesystem::directory_iterator();
             it.increment(ec)) {
            const std::string name = it->path().filename().string();
            int fd = -1;
            const auto [end, err] = std::from_chars(name.data(), name.data() + name.size(), fd);
            if (err == std::errc{} && end == name.data() + name.size() && fd >= 0) candidates.push_back(fd);
        }
    }
#endif
    if (candidates.empty()) {
        const int top = ::getdtablesize();
        for (int fd = 0; fd < top; ++fd) candidates.push_back(fd);
    }
    for (const int fd : candidates) {
        int accepting = 0;
        socklen_t len = sizeof accepting;
        if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &len) != 0 || accepting == 0) continue;
        sockaddr_storage ss{};
        socklen_t sl = sizeof ss;
        // sockaddr_storage is the C API's own buffer for any sockaddr (getsockname); read back through memcpy.
        if (::getsockname(fd, static_cast<sockaddr*>(static_cast<void*>(&ss)), &sl) != 0) continue;
        std::uint16_t port = 0;
        if (ss.ss_family == AF_INET) {
            sockaddr_in in{};
            std::memcpy(&in, &ss, sizeof in);
            port = ntohs(in.sin_port);
        } else if (ss.ss_family == AF_INET6) {
            sockaddr_in6 in6{};
            std::memcpy(&in6, &ss, sizeof in6);
            port = ntohs(in6.sin6_port);
        }
        if (port != 0) out.push_back(port);
    }
#endif
    std::ranges::sort(out);
    const auto dup = std::ranges::unique(out);
    out.erase(dup.begin(), dup.end());
    return out;
}

// ---- the gate: no request from the network before the listeners are declared ------------------------------------

void ServicesImpl::set_listeners_ready() noexcept {
    {
        std::lock_guard lock(listeners_mutex_);
        listeners_state_ = 1;
    }
    listeners_cv_.notify_all();
}

void ServicesImpl::set_listeners_failed() noexcept {
    {
        std::lock_guard lock(listeners_mutex_);
        listeners_state_ = -1;
    }
    listeners_cv_.notify_all();
}

bool ServicesImpl::wait_listeners_ready(std::chrono::milliseconds limit) const {
    std::unique_lock lock(listeners_mutex_);
    listeners_cv_.wait_for(lock, limit, [this] { return listeners_state_ != 0; });
    return listeners_state_ == 1;
}

}   // namespace astrala::app

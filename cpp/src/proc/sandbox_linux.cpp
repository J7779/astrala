// Linux sandbox: bubblewrap (see sandbox.hpp for the mapping of SandboxPolicy).
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <format>
#include <mutex>
#include <ranges>

#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/sandbox.hpp"
#include "platform.hpp"

namespace astrala::proc {
namespace {

namespace stdfs = std::filesystem;

// What a dynamically linked program needs to start at all, read-only (Files::listed).
constexpr std::string_view kSystemPaths[] = {"/usr", "/bin", "/sbin", "/lib", "/lib32", "/lib64", "/libx32",
                                             "/etc/ld.so.cache", "/etc/ld.so.conf", "/etc/ld.so.conf.d",
                                             "/etc/localtime", "/etc/alternatives"};
// Name resolution and TLS trust, only when the policy allows network.
constexpr std::string_view kNetworkPaths[] = {"/etc/resolv.conf", "/etc/hosts", "/etc/nsswitch.conf", "/etc/gai.conf",
                                              "/etc/host.conf", "/etc/services", "/etc/protocols", "/etc/ssl",
                                              "/etc/ca-certificates", "/etc/pki"};

bool bad_path(const stdfs::path& p) {
    const auto& s = p.native();
    return !p.is_absolute() || s.find('\0') != std::string::npos || s.size() > 4096;
}

stdfs::path real(const stdfs::path& p) {
    std::error_code ec;
    auto r = stdfs::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : r;
}

std::size_t depth(const stdfs::path& p) {
    std::size_t n = 0;
    for (const auto& part : p.relative_path()) {
        if (!part.empty()) ++n;
    }
    return n;
}

void add_system_path(std::vector<std::string>& args, std::string_view path) {
    const stdfs::path p(path);
    std::error_code ec;
    const auto st = stdfs::symlink_status(p, ec);
    if (ec || !stdfs::exists(st)) return;
    if (stdfs::is_symlink(st)) {   // e.g. /bin -> usr/bin on merged-/usr systems: the same link inside
        const auto target = stdfs::read_symlink(p, ec);
        if (ec) return;
        args.insert(args.end(), {"--symlink", target.string(), p.string()});
        return;
    }
    args.insert(args.end(), {"--ro-bind", p.string(), p.string()});
}

// The seccomp program bubblewrap installs before it starts the program (classic BPF, as seccomp_export_bpf writes it).
//   deny_fork      threads only (clone with CLONE_THREAD); fork/vfork/clone otherwise EPERM, clone3 ENOSYS (its flags
//                  are in memory a filter cannot read; the C library then falls back to clone).
//   deny_outbound  Network::loopback: the program shares the host network to answer on loopback, but may not open a
//                  connection or send a datagram anywhere: connect, sendmsg, sendmmsg and sendto with an address EPERM
//                  (listening, accepting and send() on accepted sockets work).
// Always: io_uring_setup EPERM (its operations would bypass the filter); any other architecture than the one this
// program was built for is killed.
Result<std::string> seccomp_filter(bool deny_fork, bool deny_outbound) {
#if defined(__x86_64__)
    constexpr std::uint32_t kArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    constexpr std::uint32_t kArch = AUDIT_ARCH_AARCH64;
#else
    return fail("unavailable", "The sandbox has no system call filter for this processor.");
#endif
    static_assert(std::endian::native == std::endian::little);
    const auto stmt = [](std::uint16_t code, std::uint32_t k) { return sock_filter{code, 0, 0, k}; };
    const auto jump = [](std::uint16_t code, std::uint32_t k, std::uint8_t jt, std::uint8_t jf) {
        return sock_filter{code, jt, jf, k};
    };
    constexpr std::uint16_t kLd = BPF_LD | BPF_W | BPF_ABS;
    constexpr std::uint16_t kJeq = BPF_JMP | BPF_JEQ | BPF_K;
    constexpr std::uint16_t kRet = BPF_RET | BPF_K;
    const auto nr = [](long n) { return static_cast<std::uint32_t>(n); };
    const auto arg = [](std::size_t i, bool high) {
        return static_cast<std::uint32_t>(offsetof(seccomp_data, args) + i * sizeof(std::uint64_t) + (high ? 4 : 0));
    };
    const std::uint32_t eperm = SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(EPERM) & SECCOMP_RET_DATA);
    const std::uint32_t enosys = SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(ENOSYS) & SECCOMP_RET_DATA);
    std::vector<sock_filter> f = {
        stmt(kLd, offsetof(seccomp_data, arch)),
        jump(kJeq, kArch, 1, 0),
        stmt(kRet, SECCOMP_RET_KILL_PROCESS),
        stmt(kLd, offsetof(seccomp_data, nr)),
    };
#if defined(__x86_64__)
    f.push_back(jump(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1));   // x32 system calls
    f.push_back(stmt(kRet, SECCOMP_RET_KILL_PROCESS));
#endif
    const auto refuse = [&](long n, std::uint32_t ret) {
        f.push_back(jump(kJeq, nr(n), 0, 1));
        f.push_back(stmt(kRet, ret));
    };
    refuse(__NR_io_uring_setup, eperm);
    if (deny_outbound) {
        refuse(__NR_connect, eperm);
        refuse(__NR_sendmsg, eperm);
        refuse(__NR_sendmmsg, eperm);
        // sendto(fd, buf, len, flags, dest_addr, addrlen): refused unless dest_addr is NULL (both halves zero).
        f.push_back(jump(kJeq, nr(__NR_sendto), 0, 5));
        f.push_back(stmt(kLd, arg(4, false)));
        f.push_back(jump(kJeq, 0, 0, 2));
        f.push_back(stmt(kLd, arg(4, true)));
        f.push_back(jump(kJeq, 0, 1, 0));
        f.push_back(stmt(kRet, eperm));
        f.push_back(stmt(kLd, offsetof(seccomp_data, nr)));
    }
    if (deny_fork) {
#if defined(__x86_64__)
        refuse(__NR_fork, eperm);
        refuse(__NR_vfork, eperm);
#endif
        refuse(__NR_clone3, enosys);
        f.push_back(jump(kJeq, nr(__NR_clone), 0, 4));
        f.push_back(stmt(kLd, arg(0, false)));   // the low 32 bits of the flags
        f.push_back(jump(BPF_JMP | BPF_JSET | BPF_K, static_cast<std::uint32_t>(CLONE_THREAD), 0, 1));
        f.push_back(stmt(kRet, SECCOMP_RET_ALLOW));
        f.push_back(stmt(kRet, eperm));
    }
    f.push_back(stmt(kRet, SECCOMP_RET_ALLOW));
    std::string bytes(f.size() * sizeof(sock_filter), '\0');
    for (std::size_t i = 0; i < f.size(); ++i) {
        const auto raw = std::bit_cast<std::array<char, sizeof(sock_filter)>>(f[i]);
        std::ranges::copy(raw, bytes.begin() + static_cast<std::ptrdiff_t>(i * sizeof(sock_filter)));
    }
    return bytes;
}

Status probe() {
    if (::access(std::string(kBubblewrap).c_str(), X_OK) != 0) {
        return fail("unavailable", "The sandbox program bubblewrap (/usr/bin/bwrap) is not installed, so untrusted "
                                   "programs are not started.");
    }
    SandboxPolicy policy;   // the strictest form: what every sandboxed program gets
    auto args = bubblewrap_arguments(policy, "/usr/bin/true", {}, -1);
    if (!args) return std::unexpected(args.error());
    SpawnOptions o;
    o.argv = {std::string(kBubblewrap)};
    o.argv.insert(o.argv.end(), args->begin(), args->end());
    o.argv.emplace_back("/usr/bin/true");
    o.err = Stdio::pipe();
    auto p = Process::spawn(o);
    if (!p) return fail("unavailable", std::format("The sandbox (bubblewrap) cannot be started: {}", p.error().message));
    LineReader r(p->take_stderr(), {.max_line = 4096, .max_total = 64 * 1024, .split_on_cr = false});
    std::string why;
    while (true) {
        auto line = r.next(std::chrono::seconds(10));
        if (!line || !*line) break;
        if (why.empty()) why = (*line)->text;
    }
    auto status = p->wait_for(std::chrono::seconds(10));
    if (!status) {
        (void)p->stop(std::chrono::milliseconds(100));
        return fail("unavailable", "The sandbox (bubblewrap) did not answer, so untrusted programs are not started.");
    }
    if (!status->success()) {
        return fail("unavailable", std::format("The sandbox (bubblewrap) cannot create its namespaces here ({}), so "
                                               "untrusted programs are not started.",
                                               why.empty() ? std::string("no reason given") : why));
    }
    return {};
}

}   // namespace

Status sandbox_available() {
    static std::once_flag once;
    static Status result;
    std::call_once(once, [] { result = probe(); });
    return result;
}

Result<std::vector<std::string>> bubblewrap_arguments(const SandboxPolicy& policy, const stdfs::path& program,
                                                      const stdfs::path& cwd, int seccomp_fd) {
    for (const auto* list : {&policy.read, &policy.write, &policy.hide}) {
        for (const auto& p : *list) {
            if (bad_path(p)) return fail("invalid", std::format("A sandbox path must be absolute: {}", p.string()));
        }
    }
    if (bad_path(program)) return fail("invalid", "The sandboxed program must be an absolute path.");
    if (!cwd.empty() && bad_path(cwd)) return fail("invalid", "The working folder must be an absolute path.");
    for (const auto& h : policy.hide) {
        if (real(h) == stdfs::path("/")) return fail("invalid", "The sandbox cannot hide the whole file system.");
    }

    std::vector<std::string> a = {"--die-with-parent", "--new-session", "--unshare-user", "--unshare-pid",
                                  "--unshare-ipc", "--unshare-uts", "--unshare-cgroup-try", "--cap-drop", "ALL"};
    if (policy.network == SandboxPolicy::Network::none) a.emplace_back("--unshare-net");

    switch (policy.files) {
    case SandboxPolicy::Files::write_all: a.insert(a.end(), {"--bind", "/", "/"}); break;
    case SandboxPolicy::Files::read_all: a.insert(a.end(), {"--ro-bind", "/", "/"}); break;
    case SandboxPolicy::Files::listed:
        for (const auto s : kSystemPaths) add_system_path(a, s);
        if (policy.network != SandboxPolicy::Network::none) {
            for (const auto s : kNetworkPaths) add_system_path(a, s);
        }
        break;
    }
    a.insert(a.end(), {"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp"});

    // Every named path, the least specific first, so that a deeper rule wins (read < write < hide at equal depth).
    enum class Kind { read, write, hide };
    struct Mount {
        stdfs::path path;
        Kind kind;
    };
    std::vector<Mount> mounts;
    if (policy.files == SandboxPolicy::Files::listed) {
        const stdfs::path exe = real(program);
        mounts.push_back({exe, Kind::read});
        stdfs::path tools = exe;
        tools += ".d";   // the engine layout: <dir>/astrala-engine runs <dir>/astrala-engine.d/<tool>
        std::error_code ec;
        if (stdfs::is_directory(tools, ec)) mounts.push_back({tools, Kind::read});
    }
    for (const auto& p : policy.read) mounts.push_back({real(p), Kind::read});
    for (const auto& p : policy.write) mounts.push_back({real(p), Kind::write});
    for (const auto& p : policy.hide) mounts.push_back({real(p), Kind::hide});
    std::ranges::stable_sort(mounts, [](const Mount& x, const Mount& y) {
        const auto dx = depth(x.path), dy = depth(y.path);
        return dx != dy ? dx < dy : x.kind < y.kind;
    });
    std::vector<std::string> remount_ro;   // after every mount: nested mounts need their mount points made first
    for (const auto& m : mounts) {
        std::error_code ec;
        const auto st = stdfs::status(m.path, ec);
        const bool exists = !ec && stdfs::exists(st);
        const auto s = m.path.string();
        switch (m.kind) {
        case Kind::read:
            if (policy.files != SandboxPolicy::Files::listed && m.path == stdfs::path("/")) break;
            a.insert(a.end(), {"--ro-bind-try", s, s});
            break;
        case Kind::write: a.insert(a.end(), {"--bind-try", s, s}); break;
        case Kind::hide:
            if (!exists) break;   // nothing there to hide (in the listed form nothing unnamed exists anyway)
            if (stdfs::is_directory(st)) {
                a.insert(a.end(), {"--tmpfs", s});
                remount_ro.push_back(s);
            }
            else a.insert(a.end(), {"--ro-bind", "/dev/null", s});
            break;
        }
    }
    for (const auto& s : remount_ro) a.insert(a.end(), {"--remount-ro", s});
    // Listed: the sandbox's own root (a tmpfs holding the mount points) is read-only too, so nothing can be written
    // outside the listed folders (and the fresh /tmp) even where the host would never see it.
    if (policy.files == SandboxPolicy::Files::listed) a.insert(a.end(), {"--remount-ro", "/"});
    if (!cwd.empty()) a.insert(a.end(), {"--chdir", real(cwd).string()});
    if (seccomp_fd >= 0) a.insert(a.end(), {"--seccomp", std::to_string(seccomp_fd)});
    a.emplace_back("--");
    return a;
}

Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, std::string_view profile, const stdfs::path& profile_path) {
    if (profile.empty() || profile.size() > kMaxSandboxProfile || profile.find('\0') != std::string_view::npos) {
        return fail("invalid", "invalid sandbox profile");
    }
    if (options.argv.empty()) return fail("invalid", "empty argument vector");
    if (!profile_path.is_absolute()) return fail("invalid", "the profile path must be absolute");
    return fail("unavailable", "Seatbelt profiles exist only on macOS; the program is not started without its sandbox.");
}

Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, const SandboxPolicy& policy, const stdfs::path& profile_path,
                                     bool write_profile) {
    if (options.argv.empty()) return fail("invalid", "empty argument vector");
    if (!profile_path.is_absolute()) return fail("invalid", "the profile path must be absolute");
    if (auto st = sandbox_available(); !st) return std::unexpected(st.error());
    auto exe = resolve_executable(options.argv.front(), options.lookup, options.env.get("PATH").value_or(""));
    if (!exe) return std::unexpected(exe.error());
    const stdfs::path program = real(*exe);
    int seccomp_fd = -1;
    std::string file_bytes;
    if (!policy.fork || policy.network == SandboxPolicy::Network::loopback) {
        auto filter = seccomp_filter(!policy.fork, policy.network == SandboxPolicy::Network::loopback);
        if (!filter) return std::unexpected(filter.error());
        file_bytes = std::move(*filter);
        seccomp_fd = 3 + static_cast<int>(options.child_files.size());
    }
    auto args = bubblewrap_arguments(policy, program, options.cwd, seccomp_fd);
    if (!args) return std::unexpected(args.error());
    if (write_profile && !file_bytes.empty()) {
        if (auto st = detail::write_new_private_file(profile_path, file_bytes); !st) return std::unexpected(st.error());
    }
    if (seccomp_fd >= 0) options.child_files.push_back(profile_path);
    std::vector<std::string> argv = {std::string(kBubblewrap)};
    argv.insert(argv.end(), args->begin(), args->end());
    argv.push_back(program.string());
    argv.insert(argv.end(), options.argv.begin() + 1, options.argv.end());
    options.argv = std::move(argv);
    options.lookup = Lookup::absolute_only;
    return options;
}

namespace {

bool runs_bubblewrap(pid_t pid) noexcept {
    std::error_code ec;
    const auto exe = stdfs::read_symlink(std::format("/proc/{}/exe", pid), ec);
    return !ec && exe == stdfs::path(kBubblewrap);
}

}   // namespace

int signal_sandboxed(pid_t pid, int sig) noexcept {
    if (pid <= 0 || !runs_bubblewrap(pid)) return ::kill(pid, sig);
    // The processes inside the sandbox: below bubblewrap (and its pid-namespace init), bounded.
    std::vector<pid_t> inside;
    try {
        std::vector<pid_t> todo = detail::children_of(pid);
        std::size_t seen = 0;
        while (!todo.empty() && seen < 256) {
            const pid_t p = todo.back();
            todo.pop_back();
            ++seen;
            if (!runs_bubblewrap(p)) inside.push_back(p);
            for (const pid_t k : detail::children_of(p)) todo.push_back(k);
        }
    } catch (...) {
        inside.clear();
    }
    if (inside.empty()) return ::kill(pid, sig);
    int sent = 0;
    for (const pid_t p : inside)
        if (::kill(p, sig) == 0) ++sent;
    if (sent > 0) return 0;
    return ::kill(pid, sig);
}

}   // namespace astrala::proc

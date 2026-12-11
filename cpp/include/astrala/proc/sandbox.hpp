// The sandbox of untrusted programs (model engines, file readers, helpers, code interpreters, MCP servers), described
// once per caller and applied with the operating system's own mechanism:
//
//   macOS   Seatbelt: `sandbox-exec -f <profile> <program> ...`. The SBPL text is the caller's (SandboxPolicy::seatbelt,
//           rendered by the library exactly as before); the structured fields below are not used there.
//   Linux   bubblewrap (/usr/bin/bwrap): new user, pid, ipc, uts (and cgroup) namespaces, --die-with-parent,
//           --new-session, a fresh /dev, /proc and /tmp, and only the file system the policy names:
//             Files::listed     the minimal system paths (/usr, /bin, /sbin, /lib*, /etc/ld.so.*, /etc/localtime; with
//                               network also resolv.conf, hosts, nsswitch.conf, SSL certificates) read-only, the
//                               program (and an `<program>.d` folder beside it) read-only, `read` read-only,
//                               `write` writable. Nothing else exists: no home folder, no data folder.
//             Files::read_all   the whole file system read-only (macOS "(allow default)" with "(deny file-write*)"),
//                               `write` writable.
//             Files::write_all  the whole file system writable (macOS "(allow default)" alone).
//           `hide` is masked in every mode (an empty read-only folder, or /dev/null for a file). More specific paths
//           win over less specific ones (a `write` folder inside a `hide` folder is writable again).
//           Network none: --unshare-net (only a private loopback). Network full: the host network. Network loopback:
//           the host network (so the program can answer on 127.0.0.1) with a seccomp filter that refuses every
//           outgoing connection or addressed datagram (connect, sendto with an address, sendmsg, sendmmsg).
//           fork = false: a seccomp filter refuses new processes (fork, vfork, clone without CLONE_THREAD; clone3
//           answers ENOSYS); threads still work.
//           The seccomp filter reaches bwrap as a compiled BPF program in the profile file (--seccomp <fd>); it also
//           refuses io_uring (whose operations bypass system call filters).
//           Fails closed: without bubblewrap, or where it cannot create namespaces, nothing is started ("unavailable").
#pragma once

#include <sys/types.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::proc {

inline constexpr std::string_view kBubblewrap = "/usr/bin/bwrap";

struct SandboxPolicy {
    enum class Files { listed, read_all, write_all };
    enum class Network { none, loopback, full };

    Files files = Files::listed;
    std::vector<std::filesystem::path> read;    // read-only (folders: everything below; files: that file)
    std::vector<std::filesystem::path> write;   // readable and writable
    std::vector<std::filesystem::path> hide;    // neither readable nor writable
    Network network = Network::none;
    bool fork = true;                           // may the program start other processes
    std::string seatbelt;                       // macOS: the complete SBPL profile
};

// Whether untrusted programs can be sandboxed on this system (macOS: sandbox-exec exists; Linux: bubblewrap exists
// and could create its namespaces, probed once by running /usr/bin/true in a sandbox). Error "unavailable" with a
// message that says why.
[[nodiscard]] Status sandbox_available();

// Rewrites `options` to run its program in the sandbox `policy` describes. Writes the profile file `profile_path`
// (created exclusively, mode 0600, no symlink followed; the caller removes it once the process has started, or later
// if the same options start it again): macOS the SBPL text; Linux the seccomp program, only when the policy needs one
// (fork = false or Network::loopback; it is then also in options.child_files), else no file is written.
// write_profile = false computes the same options without writing anything (diagnostics, tests).
// Errors: "invalid" (bad policy/paths, empty or oversized profile), "not_found" (program), "unavailable" (no sandbox
// on this system), "io".
[[nodiscard]] Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, const SandboxPolicy& policy,
                                                   const std::filesystem::path& profile_path, bool write_profile = true);

// Linux: the bubblewrap arguments (after "bwrap", up to and including "--") for running `program` under `policy`
// (for tests and diagnostics; `seccomp_fd` < 0: no seccomp argument). Elsewhere: error "unavailable".
[[nodiscard]] Result<std::vector<std::string>> bubblewrap_arguments(const SandboxPolicy& policy,
                                                                    const std::filesystem::path& program,
                                                                    const std::filesystem::path& cwd, int seccomp_fd);

// Sends `sig` to what a sandbox runs, as kill(2) does (0, or -1 with errno). Linux: bubblewrap passes no signal on: a
// SIGTERM to it ends the sandbox and everything in it at once, so a program would never get its clean shutdown.
// For a bubblewrap process the signal goes to the processes inside the sandbox instead (not to bubblewrap's own
// processes); before the program has started, to bubblewrap itself. Any other process, and every process on macOS
// (sandbox-exec becomes the program): kill(pid, sig).
int signal_sandboxed(pid_t pid, int sig) noexcept;

}   // namespace astrala::proc

// Child processes of the Astrala core: argument vectors only (never a shell), an explicit scrubbed environment,
// posix_spawn with POSIX_SPAWN_CLOEXEC_DEFAULT (no descriptor leaks into children), own process group or session,
// wait with timeout, terminate -> grace -> kill of the whole group and every descendant, reaping (no zombies).
//
// Python reference: astrala/providers/llamacpp.py (LlamaServer.start/kill), astrala/imagegen.py (_child_env, _stop),
// astrala/terminal.py (scrub_env), astrala/tools.py (command_env, run_command), astrala/customtools.py (run_tool),
// astrala/modelsafety.py (HARDEN_ENV / harden_env).
//
// Windows (process_windows.cpp): the same API over Win32. A UniqueFd holds a kernel HANDLE (see the note at UniqueFd);
// pid_t is the process id. Every child is created suspended with CreateProcessW (an explicit, sorted UTF-16
// environment block; a command line quoted with the CommandLineToArgvW rules; never cmd.exe: .bat/.cmd files are
// refused), only its three standard handles inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), and put into its own job
// object (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, no breakaway) before it runs: the job is the process group. Windows has
// no signals: SIGTERM, SIGINT and SIGKILL end the process (signal) or the whole job (signal_group, kill_tree) at once
// and the exit is then reported as that signal (ExitStatus::signal), so stop() has no gentle phase there; 0 only
// checks that the process exists; other signals are "invalid". ResourceLimits: cpu_seconds becomes the job's
// per-process CPU time limit, no_core_dumps is the default; file_bytes and open_files have no Windows equivalent
// ("unavailable": the child is not started without them). child_files are not supported there ("unavailable").
#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

#if ASTRALA_WINDOWS
#include <csignal>
// Windows has no SIGKILL (the C runtime defines SIGINT, SIGTERM, ...): the POSIX number, understood by Process and
// signal_sandboxed() there.
#ifndef SIGKILL
#define SIGKILL 9
#endif
#endif

namespace astrala::proc {

struct SandboxPolicy;   // sandbox.hpp

// ---------------------------------------------------------------------------------------------------- descriptors

// Owns one file descriptor; closes it in the destructor. Move-only.
// Windows: holds a kernel HANDLE value instead (Windows handles fit in 32 bits; -1 is INVALID_HANDLE_VALUE), closed
// with CloseHandle. Read, write and wait on it with the functions of line_reader.hpp, not with read()/poll().
class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) reset(std::exchange(other.fd_, -1));
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() { reset(); }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    // Gives up ownership without closing.
    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
    // Closes the current descriptor (if any) and takes fd.
    void reset(int fd = -1) noexcept;

private:
    int fd_ = -1;
};

// A pipe whose two ends are close-on-exec, numbered 3 or above, and whose write end never raises SIGPIPE.
struct Pipe {
    UniqueFd read;
    UniqueFd write;
};
[[nodiscard]] Result<Pipe> make_pipe();

// Number of descriptors open in this process (for leak tests and diagnostics).
[[nodiscard]] std::size_t open_descriptor_count() noexcept;

// ---------------------------------------------------------------------------------------------------- environment

// Variable names kept by every engine child (astrala/imagegen.py _child_env, videogen.py, threed.py child_env).
inline constexpr std::string_view kEngineEnvKeys[] = {"PATH", "HOME", "TMPDIR", "LANG", "LC_ALL"};
// Custom tools also keep USER and SHELL (astrala/customtools.py run_tool).
inline constexpr std::string_view kToolEnvKeys[] = {"PATH", "HOME", "LANG", "LC_ALL", "TMPDIR", "USER", "SHELL"};
// Limits for one variable (beyond these a set() is recorded as an error).
inline constexpr std::size_t kMaxEnvName = 256;
inline constexpr std::size_t kMaxEnvValue = 128 * 1024;

// True if a variable looks like a credential by its NAME (astrala/terminal.py SECRET_ENV: KEY, TOKEN, SECRET, PASSW,
// PASSPHRASE, AUTH, CREDENTIAL, COOKIE, SESSION, PRIVATE, CERT, SIGNING, DSN anywhere, any case).
[[nodiscard]] bool env_name_looks_secret(std::string_view name) noexcept;
// True if the name starts with one of terminal.py's SECRET_PREFIX entries (ASTRALA_, AWS_, HF_, GITHUB_, ... any case).
[[nodiscard]] bool env_name_has_secret_prefix(std::string_view name) noexcept;
// True if the value carries URL credentials (terminal.py: `://[^/\s]*:[^@/\s]*@`).
[[nodiscard]] bool env_value_has_url_credentials(std::string_view value) noexcept;

// The environment of one child, built explicitly. Nothing of the parent's environment reaches a child unless it was
// named. Invalid names/values (empty, '=', NUL, over the limits) are not stored; the first one is remembered and
// Process::spawn refuses to start with it.
class Environment {
public:
    Environment() = default;   // empty

    // The named variables of this process that are set, minus any whose name looks like a credential or whose
    // value carries URL credentials (a secret is passed only by an explicit set()).
    [[nodiscard]] static Environment from_parent(std::span<const std::string_view> allow);
    [[nodiscard]] static Environment from_parent(std::initializer_list<std::string_view> allow);
    // The engines' environment: kEngineEnvKeys from the parent (imagegen.py / videogen.py child_env).
    [[nodiscard]] static Environment engine();
    // terminal.py scrub_env(): the whole parent environment minus credential-like names, secret prefixes and URL
    // credentials, plus TERM=dumb NO_COLOR=1 PAGER=cat GIT_PAGER=cat GIT_TERMINAL_PROMPT=0 CI(=1 unless set)
    // PYTHONUNBUFFERED=1.
    [[nodiscard]] static Environment scrubbed_parent();
    // tools.py command_env(): scrubbed_parent() with TERM, NO_COLOR, CI taken from the parent (removed if unset there).
    [[nodiscard]] static Environment command();
    // Same rules as scrubbed_parent() applied to an explicit list of "NAME=value" entries (for tests).
    [[nodiscard]] static Environment scrubbed(std::span<const std::string> entries);

    // Adds or replaces a variable. An explicit set() may pass a secret (the caller asked for it).
    Environment& set(std::string_view name, std::string_view value);
    // Removes a variable if present.
    Environment& remove(std::string_view name);
    // Copies one variable from this process if it is set (no secret filter: the caller named it explicitly).
    Environment& inherit(std::string_view name);
    // modelsafety.py harden_env(): TORCH_FORCE_WEIGHTS_ONLY_LOAD=1, HF_HUB_DISABLE_TELEMETRY=1,
    // HF_HUB_DISABLE_IMPLICIT_TOKEN=1; removes TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD and HF_HUB_TRUST_REMOTE_CODE.
    Environment& harden_for_models();

    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;
    [[nodiscard]] bool contains(std::string_view name) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return vars_.size(); }
    // "NAME=value" entries in insertion order.
    [[nodiscard]] std::vector<std::string> entries() const;
    // The first invalid set(), if any.
    [[nodiscard]] const std::optional<Error>& error() const noexcept { return error_; }

private:
    std::vector<std::pair<std::string, std::string>> vars_;
    std::optional<Error> error_;
};

// ---------------------------------------------------------------------------------------------------- arguments

struct ArgumentPolicy {
    bool allow_leading_dash = false;    // a user value must not be taken for an option
    bool allow_empty = false;
    std::size_t max_bytes = 64 * 1024;
};
// True if a user-influenced value is safe to place in an argument vector: valid UTF-8, no NUL, no other control
// characters except tab, no leading '-' unless allowed, not empty unless allowed, within max_bytes.
[[nodiscard]] bool is_safe_argument(std::string_view value, const ArgumentPolicy& policy = {}) noexcept;

// How argv[0] is found. `absolute_only`: it must be an absolute path to an executable regular file.
// `path_lookup`: a bare name is searched in the PATH of the child's environment, absolute PATH entries only
// (empty, "." and relative entries are skipped); a name containing '/' must still be absolute.
enum class Lookup { absolute_only, path_lookup };
// Resolves an executable without PATH surprises. Errors: "invalid" (relative path, NUL), "not_found".
[[nodiscard]] Result<std::filesystem::path> resolve_executable(std::string_view name, Lookup lookup,
                                                               std::string_view path_value = {});

// ---------------------------------------------------------------------------------------------------- spawning

struct Stdio {
    enum class Kind { null, pipe, file, inherit, to_stdout, fd };
    Kind kind = Kind::null;
    std::filesystem::path path;   // Kind::file
    bool append = false;          // Kind::file: append instead of truncate
    int fd = -1;                  // Kind::fd: borrowed; duplicated into the child

    [[nodiscard]] static Stdio null() { return {}; }
    [[nodiscard]] static Stdio pipe() { return {Kind::pipe, {}, false, -1}; }
    // Output files are created with mode 0600.
    [[nodiscard]] static Stdio file(std::filesystem::path p, bool append_to = false) {
        return {Kind::file, std::move(p), append_to, -1};
    }
    [[nodiscard]] static Stdio inherit() { return {Kind::inherit, {}, false, -1}; }
    // For stderr only: the same destination as stdout (2>&1).
    [[nodiscard]] static Stdio to_stdout() { return {Kind::to_stdout, {}, false, -1}; }
    [[nodiscard]] static Stdio from_fd(int borrowed) { return {Kind::fd, {}, false, borrowed}; }
};

enum class Group {
    new_session,   // setsid: own session and process group (Python start_new_session=True; the default)
    new_group,     // own process group in this session
    inherit,       // this process's group (the child cannot be stopped as a group)
};

// setrlimit values applied before exec (astrala/interpreter.py sets these). Unset = unchanged.
struct ResourceLimits {
    std::optional<std::uint64_t> cpu_seconds;    // RLIMIT_CPU (soft; hard = soft + 1, as interpreter.py)
    std::optional<std::uint64_t> file_bytes;     // RLIMIT_FSIZE
    std::optional<std::uint64_t> open_files;     // RLIMIT_NOFILE
    bool no_core_dumps = false;                  // RLIMIT_CORE 0
    [[nodiscard]] bool any() const noexcept {
        return cpu_seconds || file_bytes || open_files || no_core_dumps;
    }
};

// posix_spawn cannot set resource limits; when `limits.any()`, the child is started through the exec-limits mode
// of `trampoline` (a binary whose main() calls run_builtin_mode(), see guardian.hpp; default: this executable).
struct SpawnOptions {
    std::vector<std::string> argv;               // argv[0]: absolute path (or a bare name with Lookup::path_lookup)
    Lookup lookup = Lookup::absolute_only;
    Environment env;                             // exactly this environment (empty by default)
    std::filesystem::path cwd;                   // empty: this process's working directory
    Stdio in = Stdio::null();
    Stdio out = Stdio::null();
    Stdio err = Stdio::null();
    Group group = Group::new_session;
    // When the child exits, SIGKILL whatever is left of its process group (before reaping it, so the group id
    // cannot have been reused). Ignored for Group::inherit.
    bool kill_group_on_exit = true;
    ResourceLimits limits;
    std::filesystem::path trampoline;
    // Files opened read-only in the child at these descriptor numbers (3 and up, in order, no gaps), after the
    // streams; every other descriptor from 3 up is closed (the Linux sandbox passes its seccomp program this way).
    std::vector<std::filesystem::path> child_files;
#if ASTRALA_WINDOWS
    // The sandbox wrap_in_sandbox() asked for (sandbox.hpp). Windows applies it when the process is created (an
    // AppContainer or a restricted token, access entries for the run), so it travels with the options.
    std::shared_ptr<const SandboxPolicy> sandbox;
#endif
};

// Limits for spawn.
inline constexpr std::size_t kMaxArgs = 4096;
inline constexpr std::size_t kMaxArgBytesTotal = 512 * 1024;   // arguments + environment (ARG_MAX is 1 MiB)
// Grace period between SIGTERM and SIGKILL used by stop() when the caller passes none (imagegen.py _stop: 5 s).
inline constexpr std::chrono::milliseconds kDefaultGrace{5000};
// How long stop()/the destructor wait for the kernel to deliver SIGKILL before reaping blocks.
inline constexpr std::chrono::milliseconds kKillWait{5000};

struct ExitStatus {
    bool exited = false;      // normal exit: `code` is valid
    int code = -1;
    int signal = 0;           // killed by this signal (0 if exited)
    [[nodiscard]] bool success() const noexcept { return exited && code == 0; }
    // Python's Popen.returncode convention: the exit code, or -signal.
    [[nodiscard]] int returncode() const noexcept { return exited ? code : -signal; }
};

// One child process. The destructor never leaves anything behind: if the child still runs it kills the whole
// group and every descendant (SIGKILL) and reaps the child. All member functions are safe to call from several
// threads at once (signals are never sent to a pid that was already reaped).
class Process {
public:
    // Starts a child. Errors: "invalid" (bad argv/env/cwd/limits), "not_found" (executable), "io" (spawn failed).
    [[nodiscard]] static Result<Process> spawn(const SpawnOptions& options);

    Process(Process&&) noexcept;
    Process& operator=(Process&&) noexcept;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process();

    [[nodiscard]] pid_t pid() const noexcept;
    // The child's process group (== pid for new_session/new_group), 0 for Group::inherit.
    [[nodiscard]] pid_t pgid() const noexcept;

    // The parent's ends of Stdio::pipe() streams (non-blocking, close-on-exec). Each can be taken once.
    [[nodiscard]] UniqueFd take_stdin() noexcept;
    [[nodiscard]] UniqueFd take_stdout() noexcept;
    [[nodiscard]] UniqueFd take_stderr() noexcept;

    // Reaps the child if it has exited; never blocks.
    [[nodiscard]] std::optional<ExitStatus> try_wait();
    // Waits up to `timeout` for the child to exit and reaps it. Error "timeout" if it still runs.
    [[nodiscard]] Result<ExitStatus> wait_for(std::chrono::milliseconds timeout);
    // Waits until the child exits and reaps it.
    ExitStatus wait();
    // True until the child has exited (reaps it when it has).
    [[nodiscard]] bool running() { return !try_wait().has_value(); }

    // Sends a signal to the child only (not if it was already reaped). Error "io" if the kernel refuses.
    [[nodiscard]] Status signal(int sig);
    // Sends a signal to the child's process group (also after the leader exited, while members remain).
    // Error "invalid" for Group::inherit.
    [[nodiscard]] Status signal_group(int sig);
    // SIGKILL to every descendant still attached to the child (found by parent pid, frozen with SIGSTOP first so
    // none can fork away) and to the child's group. Does not wait.
    void kill_tree() noexcept;
    // SIGTERM to the group (or the child) -> wait `grace` -> kill_tree() -> reap. Always returns with the child
    // reaped. Members of the group that outlive the leader are killed too.
    ExitStatus stop(std::chrono::milliseconds grace = kDefaultGrace);

    // Peak resident size of the child in bytes (wait4 ru_maxrss), once it has been reaped.
    [[nodiscard]] std::optional<std::uint64_t> peak_rss() const;

    struct State;

private:
    explicit Process(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> state_;
};

// ---------------------------------------------------------------------------------------------------- run to end

// What run_capture() keeps of the output (tools.py run_command: the first 20000 and the last 10000 bytes).
struct CaptureLimits {
    std::chrono::milliseconds timeout{120'000};
    std::size_t head_bytes = 20'000;
    std::size_t tail_bytes = 10'000;
    std::string stdin_data;            // written to the child's stdin, then closed (empty: stdin is /dev/null)
};
struct CaptureResult {
    ExitStatus status;
    bool timed_out = false;
    bool cancelled = false;
    std::string head;                  // the first head_bytes of stdout+stderr
    std::string tail;                  // the last tail_bytes after the head
    std::size_t total_bytes = 0;       // everything the child wrote
    std::size_t omitted_bytes = 0;     // total_bytes - head - tail
};
// Runs a child to its end with stdout and stderr merged into one pipe (options.out/err/in are replaced). On
// timeout or a stop request the whole group is killed (SIGKILL, as tools.py). When the child ends, members of its
// group that still run are killed as well (nothing outlives the call).
[[nodiscard]] Result<CaptureResult> run_capture(SpawnOptions options, const CaptureLimits& limits,
                                                std::stop_token stop = {});

// ---------------------------------------------------------------------------------------------------- sandbox

inline constexpr std::string_view kSandboxExec = "/usr/bin/sandbox-exec";
inline constexpr std::size_t kMaxSandboxProfile = 256 * 1024;
// Rewrites `options` to run its program under Seatbelt: writes `profile` to `profile_path` (created exclusively,
// mode 0600, no symlink followed; the caller picks a path in a directory only it controls and removes the file
// afterwards) and makes argv {"/usr/bin/sandbox-exec", "-f", <profile_path>, <resolved program>, <args...>}. No shell
// is involved (astrala/interpreter.py passes its profile inline with -p; here it is a file the core wrote).
// Errors: "invalid" (empty/oversized profile, NUL), "not_found" (program or sandbox-exec), "io" (file exists, ...).
// Off macOS there is no Seatbelt: error "unavailable" (use the SandboxPolicy overload of sandbox.hpp).
[[nodiscard]] Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, std::string_view profile,
                                                   const std::filesystem::path& profile_path);

// The direct children of `parent` that exist (zombies included; pids > 1).
[[nodiscard]] std::vector<pid_t> child_pids(pid_t parent);

// True if a process with this pid exists (ours or not, zombie included). guardian.py alive().
[[nodiscard]] bool pid_alive(pid_t pid) noexcept;

}   // namespace astrala::proc

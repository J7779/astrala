// Spawning, waiting, signalling and reaping child processes.
// Matches: astrala/providers/llamacpp.py (LlamaServer.start/kill: terminate, wait 6 s, kill), astrala/imagegen.py
// (start_new_session, _stop: SIGTERM/SIGKILL to the process group), astrala/customtools.py (killpg SIGKILL),
// astrala/guardian.py (alive()).
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>
#include <mutex>
#include <thread>

#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "platform.hpp"

namespace astrala::proc {

void UniqueFd::reset(int fd) noexcept {
    if (fd_ >= 0 && fd_ != fd) ::close(fd_);
    fd_ = fd;
}

namespace {

std::string errno_text(int err) { return std::string(std::strerror(err)); }

// Moves a descriptor to number >= 3 (so it can never collide with the child's 0..2) and sets close-on-exec.
Result<UniqueFd> high_cloexec(int fd) {
    UniqueFd owned(fd);
    if (fd < 3) {
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (moved < 0) return fail("io", "fcntl(F_DUPFD_CLOEXEC) failed: " + errno_text(errno));
        owned.reset(moved);
    } else if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        return fail("io", "fcntl(FD_CLOEXEC) failed: " + errno_text(errno));
    }
    return owned;
}

Status set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return fail("io", "fcntl(O_NONBLOCK) failed: " + errno_text(errno));
    }
    return {};
}

// RAII owners of the posix_spawn attribute objects.
class SpawnAttr {
public:
    SpawnAttr() noexcept { ok_ = ::posix_spawnattr_init(&attr_) == 0; }
    ~SpawnAttr() {
        if (ok_) ::posix_spawnattr_destroy(&attr_);
    }
    SpawnAttr(const SpawnAttr&) = delete;
    SpawnAttr& operator=(const SpawnAttr&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    posix_spawnattr_t* get() noexcept { return &attr_; }

private:
    posix_spawnattr_t attr_{};
    bool ok_ = false;
};

class FileActions {
public:
    FileActions() noexcept { ok_ = ::posix_spawn_file_actions_init(&fa_) == 0; }
    ~FileActions() {
        if (ok_) ::posix_spawn_file_actions_destroy(&fa_);
    }
    FileActions(const FileActions&) = delete;
    FileActions& operator=(const FileActions&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    posix_spawn_file_actions_t* get() noexcept { return &fa_; }

private:
    posix_spawn_file_actions_t fa_{};
    bool ok_ = false;
};

ExitStatus decode(int raw) noexcept {
    ExitStatus s;
    if (WIFEXITED(raw)) {
        s.exited = true;
        s.code = WEXITSTATUS(raw);
    } else if (WIFSIGNALED(raw)) {
        s.signal = WTERMSIG(raw);
    }
    return s;
}

constexpr std::size_t kMaxTree = 4096;                      // descendants frozen and killed by kill_tree()
constexpr std::chrono::milliseconds kWaitSlice{100};        // longest single kernel sleep in wait_for()

}   // namespace

Result<Pipe> make_pipe() {
    std::array<int, 2> fds{-1, -1};
    if (::pipe(fds.data()) != 0) return fail("io", "pipe() failed: " + errno_text(errno));
    auto r = high_cloexec(fds[0]);
    auto w = high_cloexec(fds[1]);
    if (!r) return std::unexpected(r.error());
    if (!w) return std::unexpected(w.error());
    detail::no_sigpipe(w->get());
    return Pipe{std::move(*r), std::move(*w)};
}

std::size_t open_descriptor_count() noexcept {
    const int max = ::getdtablesize();
    std::size_t n = 0;
    for (int fd = 0; fd < max; ++fd) {
        if (::fcntl(fd, F_GETFD) != -1) ++n;
    }
    return n;
}

std::vector<pid_t> child_pids(pid_t parent) { return detail::children_of(parent); }

bool pid_alive(pid_t pid) noexcept {
    if (pid <= 0) return false;
    if (::kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

// ------------------------------------------------------------------------------------------------- Process::State

struct Process::State {
    pid_t pid = -1;
    pid_t pgid = 0;
    bool kill_group_on_exit = true;
    bool sandboxed = false;       // Linux: pid is bubblewrap (sandbox.hpp)
    detail::ExitWatch exits;      // kernel exit notification for pid
    std::mutex mu;                 // guards everything below; held while signalling pid (never signal after reaping)
    bool reaped = false;
    ExitStatus status;
    std::optional<std::uint64_t> peak;
    UniqueFd in, out, err;

    // Reaps the child if it has exited (mu held). Before reaping, while the zombie still holds the pid (so the group
    // id cannot have been reused), the rest of its group is killed.
    bool reap_locked() {
        if (reaped) return true;
        siginfo_t info{};
        int rc = 0;
        do {
            rc = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
        } while (rc != 0 && errno == EINTR);
        if (rc != 0) {
            if (errno == ECHILD) {   // reaped elsewhere (should not happen): treat as gone
                reaped = true;
                return true;
            }
            return false;
        }
        if (info.si_pid != pid) return false;
        if (kill_group_on_exit && pgid > 0) (void)::killpg(pgid, SIGKILL);
        int raw = 0;
        struct rusage ru {};
        pid_t got = 0;
        do {
            got = ::wait4(pid, &raw, WNOHANG, &ru);
        } while (got < 0 && errno == EINTR);
        if (got == pid) {
            reaped = true;
            status = decode(raw);
            if (const auto b = detail::maxrss_bytes(ru); b > 0) peak = b;
            return true;
        }
        if (got < 0 && errno == ECHILD) {
            reaped = true;
            return true;
        }
        return false;
    }

    void freeze_and_kill_locked() {
        if (!reaped) {
            std::vector<pid_t> tree;
            std::vector<pid_t> frontier{pid};
            (void)::kill(pid, SIGSTOP);   // a stopped parent cannot fork or reap: its children's pids stay valid
            while (!frontier.empty() && tree.size() < kMaxTree) {
                std::vector<pid_t> next;
                for (const pid_t p : frontier) {
                    for (const pid_t c : detail::children_of(p)) {
                        if (std::ranges::find(tree, c) != tree.end() || tree.size() >= kMaxTree) continue;
                        (void)::kill(c, SIGSTOP);
                        tree.push_back(c);
                        next.push_back(c);
                    }
                }
                frontier = std::move(next);
            }
            if (pgid > 0) (void)::killpg(pgid, SIGKILL);
            for (const pid_t c : tree) (void)::kill(c, SIGKILL);
            (void)::kill(pid, SIGKILL);
        }
    }
};

Process::Process(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
Process::Process(Process&&) noexcept = default;

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        Process old(std::move(*this));   // the previous child is stopped by old's destructor
        state_ = std::move(other.state_);
    }
    return *this;
}

Process::~Process() {
    if (!state_) return;
    {
        std::lock_guard lock(state_->mu);
        if (state_->reap_locked()) return;
        state_->freeze_and_kill_locked();
    }
    if (!wait_for(kKillWait)) (void)wait();
}

pid_t Process::pid() const noexcept { return state_ ? state_->pid : -1; }
pid_t Process::pgid() const noexcept { return state_ ? state_->pgid : 0; }

UniqueFd Process::take_stdin() noexcept {
    if (!state_) return {};
    std::lock_guard lock(state_->mu);
    return std::move(state_->in);
}
UniqueFd Process::take_stdout() noexcept {
    if (!state_) return {};
    std::lock_guard lock(state_->mu);
    return std::move(state_->out);
}
UniqueFd Process::take_stderr() noexcept {
    if (!state_) return {};
    std::lock_guard lock(state_->mu);
    return std::move(state_->err);
}

std::optional<ExitStatus> Process::try_wait() {
    if (!state_) return ExitStatus{};
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked()) return state_->status;
    return std::nullopt;
}

Result<ExitStatus> Process::wait_for(std::chrono::milliseconds timeout) {
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    while (true) {
        if (auto s = try_wait()) return *s;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start);
        if (elapsed >= timeout) return fail("timeout", "the process is still running");
        const auto slice = std::min(timeout - elapsed, kWaitSlice);
        if (state_->exits.valid()) {
            (void)state_->exits.wait(slice);
        } else {
            std::this_thread::sleep_for(slice);
        }
    }
}

ExitStatus Process::wait() {
    while (true) {
        if (auto r = wait_for(std::chrono::hours(1))) return *r;
    }
}

Status Process::signal(int sig) {
    if (!state_) return fail("invalid", "no process");
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked()) return {};
    if (::kill(state_->pid, sig) != 0 && errno != ESRCH) return fail("io", "kill() failed: " + errno_text(errno));
    return {};
}

Status Process::signal_group(int sig) {
    if (!state_) return fail("invalid", "no process");
    if (state_->pgid <= 0) return fail("invalid", "the process has no group of its own");
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked()) return {};   // the group was killed when the leader was reaped
    if (::killpg(state_->pgid, sig) != 0 && errno != ESRCH) {
        return fail("io", "killpg() failed: " + errno_text(errno));
    }
    return {};
}

void Process::kill_tree() noexcept {
    if (!state_) return;
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked()) return;
    state_->freeze_and_kill_locked();
}

ExitStatus Process::stop(std::chrono::milliseconds grace) {
    if (!state_) return {};
    if (auto s = try_wait()) return *s;
    if (state_->sandboxed) {
        // Linux: SIGTERM to bubblewrap would end the sandbox at once; the program inside gets it (sandbox.hpp).
        std::lock_guard lock(state_->mu);
        if (!state_->reap_locked()) (void)signal_sandboxed(state_->pid, SIGTERM);
    } else if (state_->pgid > 0) {
        (void)signal_group(SIGTERM);
    } else {
        (void)signal(SIGTERM);
    }
    if (auto r = wait_for(grace)) return *r;
    kill_tree();
    if (auto r = wait_for(kKillWait)) return *r;
    return wait();
}

std::optional<std::uint64_t> Process::peak_rss() const {
    if (!state_) return std::nullopt;
    std::lock_guard lock(state_->mu);
    return state_->peak;
}

// ------------------------------------------------------------------------------------------------- spawn

namespace {

struct Prepared {
    UniqueFd child_end;     // what the child gets (closed in the parent after spawn)
    UniqueFd parent_end;    // what the caller keeps (pipes)
    bool inherit = false;
    bool null = false;
    bool to_stdout = false;
    int borrowed = -1;
};

Result<Prepared> prepare(const Stdio& s, int target) {
    Prepared p;
    switch (s.kind) {
    case Stdio::Kind::null:
        p.null = true;
        return p;
    case Stdio::Kind::inherit:
        p.inherit = true;
        return p;
    case Stdio::Kind::to_stdout:
        if (target != 2) return fail("invalid", "only stderr can go to stdout");
        p.to_stdout = true;
        return p;
    case Stdio::Kind::fd:
        if (s.fd < 0 || ::fcntl(s.fd, F_GETFD) == -1) return fail("invalid", "invalid descriptor for a child stream");
        p.borrowed = s.fd;
        return p;
    case Stdio::Kind::pipe: {
        auto pipe = make_pipe();
        if (!pipe) return std::unexpected(pipe.error());
        if (target == 0) {
            p.child_end = std::move(pipe->read);
            p.parent_end = std::move(pipe->write);
        } else {
            p.child_end = std::move(pipe->write);
            p.parent_end = std::move(pipe->read);
        }
        if (auto st = set_nonblocking(p.parent_end.get()); !st) return std::unexpected(st.error());
        return p;
    }
    case Stdio::Kind::file: {
        if (s.path.empty()) return fail("invalid", "empty path for a child stream");
        const int flags = target == 0 ? O_RDONLY : (O_WRONLY | O_CREAT | (s.append ? O_APPEND : O_TRUNC));
        const int fd = ::open(s.path.c_str(), flags | O_CLOEXEC | O_NOCTTY, 0600);
        if (fd < 0) return fail("io", std::format("cannot open {}: {}", s.path.string(), errno_text(errno)));
        auto owned = high_cloexec(fd);
        if (!owned) return std::unexpected(owned.error());
        p.child_end = std::move(*owned);
        return p;
    }
    }
    return fail("invalid", "unknown stream kind");
}

int add_stream(posix_spawn_file_actions_t* fa, const Prepared& p, int target) {
    if (p.null) return ::posix_spawn_file_actions_addopen(fa, target, "/dev/null", target == 0 ? O_RDONLY : O_WRONLY, 0);
#if ASTRALA_MACOS
    if (p.inherit) return ::posix_spawn_file_actions_addinherit_np(fa, target);
#else
    if (p.inherit) return 0;   // 0..2 are not closed by the closefrom(3) action (no close-on-exec default here)
#endif
    if (p.to_stdout) return ::posix_spawn_file_actions_adddup2(fa, 1, 2);
    const int src = p.borrowed >= 0 ? p.borrowed : p.child_end.get();
#if ASTRALA_MACOS
    if (src == target) return ::posix_spawn_file_actions_addinherit_np(fa, target);
#endif
    // glibc: dup2 onto the same number clears close-on-exec (POSIX 2024)
    return ::posix_spawn_file_actions_adddup2(fa, src, target);
}

std::string limit_text(const std::optional<std::uint64_t>& v) { return v ? std::to_string(*v) : std::string("-"); }

}   // namespace

Result<Process> Process::spawn(const SpawnOptions& options) {
    if (options.argv.empty()) return fail("invalid", "empty argument vector");
    if (options.argv.size() > kMaxArgs) return fail("invalid", "too many arguments");
    std::size_t total = 0;
    for (const auto& a : options.argv) {
        if (a.find('\0') != std::string::npos) return fail("invalid", "an argument contains a NUL byte");
        if (__builtin_add_overflow(total, a.size() + 1, &total)) return fail("invalid", "arguments too long");
    }
    if (const auto& e = options.env.error()) return std::unexpected(*e);
    const auto env_entries = options.env.entries();
    for (const auto& e : env_entries) {
        if (__builtin_add_overflow(total, e.size() + 1, &total)) return fail("invalid", "environment too long");
    }
    if (total > kMaxArgBytesTotal) return fail("invalid", "arguments and environment are too long");

    const auto path_value = options.env.get("PATH").value_or("");
    auto exe = resolve_executable(options.argv.front(), options.lookup, path_value);
    if (!exe) return std::unexpected(exe.error());

    if (!options.cwd.empty()) {
        struct stat st {};
        if (::stat(options.cwd.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            return fail("invalid", "the working directory does not exist");
        }
    }

    // The final argument vector (through the exec-limits trampoline when limits are asked for).
    std::vector<std::string> argv;
    std::filesystem::path spawn_path = *exe;
    if (options.limits.any()) {
        std::filesystem::path tramp = options.trampoline;
        if (tramp.empty()) {
            auto self = current_executable();
            if (!self) return std::unexpected(self.error());
            tramp = *self;
        }
        auto t = resolve_executable(tramp.string(), Lookup::absolute_only);
        if (!t) return std::unexpected(t.error());
        spawn_path = *t;
        argv = {t->string(), std::string(kExecLimitsMode), limit_text(options.limits.cpu_seconds),
                limit_text(options.limits.file_bytes), limit_text(options.limits.open_files),
                options.limits.no_core_dumps ? "0" : "-", "--", exe->string()};
        argv.insert(argv.end(), options.argv.begin(), options.argv.end());
    } else {
        argv = options.argv;
    }

    auto in = prepare(options.in, 0);
    if (!in) return std::unexpected(in.error());
    auto out = prepare(options.out, 1);
    if (!out) return std::unexpected(out.error());
    auto err = prepare(options.err, 2);
    if (!err) return std::unexpected(err.error());

    FileActions fa;
    SpawnAttr attr;
    if (!fa.ok() || !attr.ok()) return fail("io", "posix_spawn setup failed");
    if (add_stream(fa.get(), *in, 0) != 0 || add_stream(fa.get(), *out, 1) != 0 || add_stream(fa.get(), *err, 2) != 0) {
        return fail("io", "posix_spawn file actions failed");
    }
#if ASTRALA_MACOS
    if (!options.cwd.empty() && ::posix_spawn_file_actions_addchdir(fa.get(), options.cwd.c_str()) != 0) {
        return fail("io", "posix_spawn chdir action failed");
    }
    short flags = POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
#else
    if (!options.cwd.empty() && ::posix_spawn_file_actions_addchdir_np(fa.get(), options.cwd.c_str()) != 0) {
        return fail("io", "posix_spawn chdir action failed");
    }
    // No POSIX_SPAWN_CLOEXEC_DEFAULT on Linux: after the streams are in place every descriptor from 3 up is closed
    // in the child before exec (glibc closefrom action), so nothing of the parent leaks.
    if (::posix_spawn_file_actions_addclosefrom_np(fa.get(), 3) != 0) return fail("io", "posix_spawn file actions failed");
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
#endif
    {
        // After the closing action: these land on 3, 4, ... in the child.
        int next_fd = 3;
        for (const auto& f : options.child_files) {
            if (!f.is_absolute() || f.native().find('\0') != std::string::npos) {
                return fail("invalid", "a child file must be an absolute path");
            }
            if (::posix_spawn_file_actions_addopen(fa.get(), next_fd++, f.c_str(), O_RDONLY | O_NOFOLLOW, 0) != 0) {
                return fail("io", "posix_spawn file actions failed");
            }
        }
    }
    if (options.group == Group::new_session) flags = static_cast<short>(flags | POSIX_SPAWN_SETSID);
    if (options.group == Group::new_group) flags = static_cast<short>(flags | POSIX_SPAWN_SETPGROUP);
    sigset_t defaults;
    sigfillset(&defaults);
    sigdelset(&defaults, SIGKILL);
    sigdelset(&defaults, SIGSTOP);
    sigset_t mask;
    sigemptyset(&mask);
    if (::posix_spawnattr_setflags(attr.get(), flags) != 0 || ::posix_spawnattr_setsigdefault(attr.get(), &defaults) != 0 ||
        ::posix_spawnattr_setsigmask(attr.get(), &mask) != 0 ||
        (options.group == Group::new_group && ::posix_spawnattr_setpgroup(attr.get(), 0) != 0)) {
        return fail("io", "posix_spawn attributes failed");
    }

    // C API boundary: posix_spawn takes NULL-terminated arrays of mutable C strings; the strings live in `argv` and
    // `envs` until the call returns.
    std::vector<std::string> envs = env_entries;
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto& a : argv) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    std::vector<char*> cenv;
    cenv.reserve(envs.size() + 1);
    for (auto& e : envs) cenv.push_back(e.data());
    cenv.push_back(nullptr);

    pid_t pid = -1;
    const auto do_spawn = [&] { return ::posix_spawn(&pid, spawn_path.c_str(), fa.get(), attr.get(), cargv.data(), cenv.data()); };
    // A sandbox (Linux bubblewrap, --die-with-parent) is started from a thread that lasts as long as the process.
    const int rc = *exe == std::filesystem::path(kBubblewrap) ? detail::on_lasting_thread(do_spawn) : do_spawn();
    if (rc != 0) return fail(rc == ENOENT ? "not_found" : "io", std::format("cannot start {}: {}", argv.front(), errno_text(rc)));

    auto state = std::make_unique<State>();
    state->pid = pid;
    state->pgid = options.group == Group::inherit ? 0 : pid;
    state->kill_group_on_exit = options.kill_group_on_exit;
#if !ASTRALA_MACOS
    state->sandboxed = *exe == std::filesystem::path(kBubblewrap);   // also through the exec-limits trampoline
#endif
    state->in = std::move(in->parent_end);
    state->out = std::move(out->parent_end);
    state->err = std::move(err->parent_end);
    (void)state->exits.add(pid);
    return Process(std::move(state));
}

}   // namespace astrala::proc

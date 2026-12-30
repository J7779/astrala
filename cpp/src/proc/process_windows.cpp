// Windows: spawning, waiting, terminating and reaping child processes (the mapping is described in process.hpp).
//
//   * CreateProcessW / CreateProcessAsUserW (sandbox), created suspended, put into a job object of its own
//     (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | DIE_ON_UNHANDLED_EXCEPTION, no breakaway) and only then resumed: nothing of
//     the child runs outside its job. Closing the job handle (the Process is destroyed, or this process dies however
//     it dies) kills everything in it, which is what the guardian and process groups do on POSIX.
//   * Exactly the three standard handles are inherited (STARTUPINFOEXW + PROC_THREAD_ATTRIBUTE_HANDLE_LIST); the
//     inheritable copies exist only around the CreateProcess call.
//   * The environment block is built from SpawnOptions::env alone (sorted, UTF-16); SystemRoot is added when the
//     caller did not name it (Windows' own libraries fail without it; it is not a secret).
//   * The command line is quoted with the rules CommandLineToArgvW and the C runtime use to split it again; argv[0]
//     follows the simpler program-name rule (it may not contain '"'). .bat and .cmd files are refused: Windows would
//     run them through cmd.exe, which parses the arguments again with its own rules.
//   * "Signals": a process ended by Process (or by signal_sandboxed) exits with kEndedBase | signal, and that exit code
//     is reported as ExitStatus::signal, as POSIX reports a death by signal.
#include <windows.h>
// after windows.h:
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <atomic>
#include <cerrno>
#include <cwctype>
#include <format>
#include <mutex>
#include <thread>

#include "astrala/base/ids.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "process_windows.hpp"
#include "sandbox_windows.hpp"
#include "win_util.hpp"

namespace astrala::proc {

void UniqueFd::reset(int fd) noexcept {
    if (fd_ >= 0 && fd_ != fd) ::CloseHandle(win::to_handle(fd_));
    fd_ = fd;
}

namespace detail {

DWORD ended_exit_code(int sig) noexcept { return kEndedBase | (static_cast<DWORD>(sig) & 0xFFu); }

ExitStatus decode_exit_code(DWORD code) noexcept {
    ExitStatus s;
    if ((code & 0xFFFFFF00u) == kEndedBase && (code & 0xFFu) != 0) {
        s.signal = static_cast<int>(code & 0xFFu);
    } else {
        s.exited = true;
        s.code = static_cast<int>(code);   // NTSTATUS crash codes (0xC0000005, ...) become negative, as Python shows them
    }
    return s;
}

bool is_ending_signal(int sig) noexcept { return sig == SIGTERM || sig == SIGKILL || sig == SIGINT || sig == SIGBREAK; }

}   // namespace detail

namespace {

constexpr std::chrono::milliseconds kWaitSlice{100};
constexpr DWORD kPipeBuffer = 64 * 1024;
constexpr std::size_t kMaxCommandLine = 32767;   // CreateProcessW's limit in UTF-16 units, terminator included

std::atomic<std::uint64_t> g_pipe_counter{0};

struct PipeEnds {
    win::Handle server;
    win::Handle client;
};

// A named pipe used as an anonymous one: unique unguessable name, one instance (FILE_FLAG_FIRST_PIPE_INSTANCE: a
// squatter that created the name first makes this fail instead of receiving the data), local clients only, private
// DACL. The server end is overlapped (the parent's end); the client end is overlapped only when asked.
Result<PipeEnds> named_pipe(bool server_reads, bool client_overlapped) {
    auto sec = win::PrivateSecurity::make();
    if (!sec) return std::unexpected(sec.error());
    const auto name8 = std::format("\\\\.\\pipe\\astrala-{}-{}-{}", ::GetCurrentProcessId(), ++g_pipe_counter, ids::token_hex(12));
    const auto name = win::widen(name8);
    if (!name) return fail("io", "invalid pipe name");
    const DWORD open_mode = (server_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) | FILE_FLAG_OVERLAPPED |
                            FILE_FLAG_FIRST_PIPE_INSTANCE;
    HANDLE s = ::CreateNamedPipeW(name->c_str(), open_mode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                  1, kPipeBuffer, kPipeBuffer, 0, sec->attributes());
    if (s == INVALID_HANDLE_VALUE) return fail("io", "CreateNamedPipe failed: " + win::last_error_text());
    PipeEnds ends;
    ends.server.reset(s);
    const DWORD access = server_reads ? (GENERIC_WRITE | FILE_READ_ATTRIBUTES) : (GENERIC_READ | FILE_WRITE_ATTRIBUTES);
    HANDLE c = ::CreateFileW(name->c_str(), access, 0, sec->attributes(), OPEN_EXISTING,
                             (client_overlapped ? FILE_FLAG_OVERLAPPED : 0u) | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
    if (c == INVALID_HANDLE_VALUE) return fail("io", "cannot open the pipe: " + win::last_error_text());
    ends.client.reset(c);
    OVERLAPPED ov{};
    win::Handle event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ov.hEvent = event.get();
    if (::ConnectNamedPipe(ends.server.get(), &ov) == 0) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_IO_PENDING) {
            DWORD ignored = 0;
            if (::GetOverlappedResult(ends.server.get(), &ov, &ignored, TRUE) == 0) {
                return fail("io", "ConnectNamedPipe failed: " + win::last_error_text());
            }
        } else if (e != ERROR_PIPE_CONNECTED) {
            return fail("io", "ConnectNamedPipe failed: " + win::error_text(e));
        }
    }
    return ends;
}

Result<UniqueFd> to_unique(win::Handle h) {
    const int fd = win::to_fd(h.get());
    if (fd < 0) return fail("io", "handle value out of range");
    (void)h.release();
    return UniqueFd(fd);
}

}   // namespace

Result<Pipe> make_pipe() {
    auto ends = named_pipe(true, true);
    if (!ends) return std::unexpected(ends.error());
    auto r = to_unique(std::move(ends->server));
    if (!r) return std::unexpected(r.error());
    auto w = to_unique(std::move(ends->client));
    if (!w) return std::unexpected(w.error());
    return Pipe{std::move(*r), std::move(*w)};
}

std::size_t open_descriptor_count() noexcept {
    DWORD n = 0;
    if (::GetProcessHandleCount(::GetCurrentProcess(), &n) == 0) return 0;
    return n;
}

std::vector<pid_t> child_pids(pid_t parent) {
    std::vector<pid_t> out;
    win::Handle snap(::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap.valid()) return out;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = ::Process32FirstW(snap.get(), &e); ok != 0; ok = ::Process32NextW(snap.get(), &e)) {
        if (static_cast<pid_t>(e.th32ParentProcessID) == parent && e.th32ProcessID > 1 &&
            static_cast<pid_t>(e.th32ProcessID) != parent) {
            out.push_back(static_cast<pid_t>(e.th32ProcessID));
        }
    }
    return out;
}

bool pid_alive(pid_t pid) noexcept {
    if (pid <= 0 || pid > 0xFFFFFFFFLL) return false;
    HANDLE h = ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return ::GetLastError() == ERROR_ACCESS_DENIED;   // exists, but not ours to open
    win::Handle owned(h);
    return ::WaitForSingleObject(owned.get(), 0) == WAIT_TIMEOUT;
}

// ------------------------------------------------------------------------------------------------- Process::State

struct Process::State {
    win::Handle process;
    win::Handle job;
    pid_t pid = -1;
    pid_t pgid = 0;
    bool kill_group_on_exit = true;
    std::mutex mu;   // guards everything below
    bool reaped = false;
    ExitStatus status;
    std::optional<std::uint64_t> peak;
    UniqueFd in, out, err;
    detail::SandboxRunPtr sandbox;   // undone once the program has ended

    bool reap_locked() {
        if (reaped) return true;
        if (::WaitForSingleObject(process.get(), 0) != WAIT_OBJECT_0) return false;
        // The program's own exit code first: ending what it left in the job could replace it.
        DWORD code = 0;
        (void)::GetExitCodeProcess(process.get(), &code);
        if (kill_group_on_exit) (void)::TerminateJobObject(job.get(), detail::ended_exit_code(SIGKILL));
        status = detail::decode_exit_code(code);
        PROCESS_MEMORY_COUNTERS pmc{};
        pmc.cb = sizeof pmc;
        if (::K32GetProcessMemoryInfo(process.get(), &pmc, sizeof pmc) != 0 && pmc.PeakWorkingSetSize > 0) {
            peak = static_cast<std::uint64_t>(pmc.PeakWorkingSetSize);
        }
        reaped = true;
        if (kill_group_on_exit) sandbox.reset();   // nothing of the sandbox runs any more
        return true;
    }

    void kill_all_locked(int sig) {
        if (!reaped) (void)::TerminateJobObject(job.get(), detail::ended_exit_code(sig));
    }
};

Process::Process(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
Process::Process(Process&&) noexcept = default;

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        Process old(std::move(*this));
        state_ = std::move(other.state_);
    }
    return *this;
}

Process::~Process() {
    if (!state_) return;
    {
        std::lock_guard lock(state_->mu);
        if (!state_->reap_locked()) state_->kill_all_locked(SIGKILL);
    }
    if (!wait_for(kKillWait)) (void)wait();
    // state_ goes: the job handle closes (KILL_ON_JOB_CLOSE ends anything left), then the sandbox is undone.
    std::lock_guard lock(state_->mu);
    state_->job.reset();
    state_->sandbox.reset();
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
        (void)::WaitForSingleObject(state_->process.get(), static_cast<DWORD>(std::max<long long>(slice.count(), 0)));
    }
}

ExitStatus Process::wait() {
    while (true) {
        if (auto r = wait_for(std::chrono::hours(1))) return *r;
    }
}

Status Process::signal(int sig) {
    if (!state_) return fail("invalid", "no process");
    if (sig != 0 && !detail::is_ending_signal(sig)) {
        return fail("invalid", std::format("signal {} has no Windows equivalent", sig));
    }
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked() || sig == 0) return {};
    if (::TerminateProcess(state_->process.get(), detail::ended_exit_code(sig)) == 0 &&
        ::WaitForSingleObject(state_->process.get(), 0) != WAIT_OBJECT_0) {
        return fail("io", "TerminateProcess failed: " + win::last_error_text());
    }
    return {};
}

Status Process::signal_group(int sig) {
    if (!state_) return fail("invalid", "no process");
    if (state_->pgid <= 0) return fail("invalid", "the process has no group of its own");
    if (sig != 0 && !detail::is_ending_signal(sig)) {
        return fail("invalid", std::format("signal {} has no Windows equivalent", sig));
    }
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked() || sig == 0) return {};
    if (::TerminateJobObject(state_->job.get(), detail::ended_exit_code(sig)) == 0) {
        return fail("io", "TerminateJobObject failed: " + win::last_error_text());
    }
    return {};
}

void Process::kill_tree() noexcept {
    if (!state_) return;
    std::lock_guard lock(state_->mu);
    if (state_->reap_locked()) return;
    state_->kill_all_locked(SIGKILL);
}

ExitStatus Process::stop(std::chrono::milliseconds) {
    if (!state_) return {};
    if (auto s = try_wait()) return *s;
    {
        // No gentle request exists for a console-less child: the whole job ends at once, reported as SIGTERM.
        std::lock_guard lock(state_->mu);
        if (!state_->reap_locked()) state_->kill_all_locked(SIGTERM);
    }
    if (auto r = wait_for(kKillWait)) return *r;
    kill_tree();
    return wait();
}

std::optional<std::uint64_t> Process::peak_rss() const {
    if (!state_) return std::nullopt;
    std::lock_guard lock(state_->mu);
    return state_->peak;
}

// ------------------------------------------------------------------------------------------------- spawn

namespace {

// What one standard stream of the child is: the child's handle (not inheritable; an inheritable copy is made around
// CreateProcess) and the parent's end of a pipe.
struct Prepared {
    win::Handle child;
    UniqueFd parent_end;
    bool to_stdout = false;
};

Result<win::Handle> open_nul(bool read) {
    HANDLE h = ::CreateFileW(L"NUL", read ? GENERIC_READ : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail("io", "cannot open NUL: " + win::last_error_text());
    return win::Handle(h);
}

Result<win::Handle> duplicate(HANDLE h, bool inheritable) {
    HANDLE copy = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &copy, 0, inheritable ? TRUE : FALSE,
                          DUPLICATE_SAME_ACCESS) == 0) {
        return fail("io", "DuplicateHandle failed: " + win::last_error_text());
    }
    return win::Handle(copy);
}

Result<Prepared> prepare(const Stdio& s, int target) {
    Prepared p;
    switch (s.kind) {
    case Stdio::Kind::null: {
        auto h = open_nul(target == 0);
        if (!h) return std::unexpected(h.error());
        p.child = std::move(*h);
        return p;
    }
    case Stdio::Kind::inherit: {
        const HANDLE mine = ::GetStdHandle(target == 0 ? STD_INPUT_HANDLE : target == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
        auto h = (mine == nullptr || mine == INVALID_HANDLE_VALUE) ? open_nul(target == 0) : duplicate(mine, false);
        if (!h) return std::unexpected(h.error());
        p.child = std::move(*h);
        return p;
    }
    case Stdio::Kind::to_stdout:
        if (target != 2) return fail("invalid", "only stderr can go to stdout");
        p.to_stdout = true;
        return p;
    case Stdio::Kind::fd: {
        if (s.fd < 0) return fail("invalid", "invalid descriptor for a child stream");
        auto h = duplicate(win::to_handle(s.fd), false);
        if (!h) return fail("invalid", "invalid descriptor for a child stream");
        p.child = std::move(*h);
        return p;
    }
    case Stdio::Kind::pipe: {
        // The parent's end is the overlapped server end; the child's end is a plain synchronous handle.
        auto ends = named_pipe(target != 0, false);
        if (!ends) return std::unexpected(ends.error());
        auto parent = to_unique(std::move(ends->server));
        if (!parent) return std::unexpected(parent.error());
        p.parent_end = std::move(*parent);
        p.child = std::move(ends->client);
        return p;
    }
    case Stdio::Kind::file: {
        if (s.path.empty()) return fail("invalid", "empty path for a child stream");
        Result<win::Handle> h = target == 0 ? win::open_file(s.path, GENERIC_READ, OPEN_EXISTING, false)
                                : s.append  ? win::open_file(s.path, FILE_APPEND_DATA | SYNCHRONIZE | FILE_READ_ATTRIBUTES, OPEN_ALWAYS, false)
                                            : win::open_file(s.path, GENERIC_WRITE, OPEN_ALWAYS, false);
        if (!h) return fail("io", std::format("cannot open {}: {}", s.path.string(), h.error().message));
        if (target != 0 && !s.append && ::SetEndOfFile(h->get()) == 0) {
            return fail("io", std::format("cannot truncate {}: {}", s.path.string(), win::last_error_text()));
        }
        p.child = std::move(*h);
        return p;
    }
    }
    return fail("invalid", "unknown stream kind");
}

// One argument as CommandLineToArgvW / the C runtime read it back (2n backslashes + quote -> n backslashes and a
// quote toggle; 2n+1 backslashes + quote -> n backslashes and a literal quote; other backslashes are literal).
// Programs of Cygwin and MSYS2 (their Git too) also expand {}, *, ?, [], ~, ' and a leading @ outside quotes
// ("stash@{0}" would arrive as "stash@0"): arguments with those are quoted, which changes nothing for other programs.
void append_quoted(std::wstring& out, const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"'{}[]*?~@") == std::wstring::npos) {
        out += a;
        return;
    }
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t c : a) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
        } else {
            out.append(backslashes, L'\\');
        }
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
}

Result<std::wstring> command_line(const std::vector<std::string>& argv) {
    std::wstring line;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        auto w = win::widen(argv[i]);
        if (!w) return fail("invalid", "an argument is not valid UTF-8");
        if (i == 0) {
            // The program name is read up to the next space, or between quotes, with no escapes at all.
            if (w->find(L'"') != std::wstring::npos) return fail("invalid", "the program name contains a quote");
            if (w->empty() || w->find_first_of(L" \t") != std::wstring::npos) {
                line += L'"' + *w + L'"';
            } else {
                line += *w;
            }
            continue;
        }
        line.push_back(L' ');
        append_quoted(line, *w);
    }
    if (line.size() >= kMaxCommandLine) return fail("invalid", "arguments and environment are too long");
    return line;
}

int compare_names(const std::wstring& a, const std::wstring& b) {
    const auto na = a.substr(0, a.find(L'='));
    const auto nb = b.substr(0, b.find(L'='));
    const int r = ::CompareStringOrdinal(na.data(), static_cast<int>(na.size()), nb.data(), static_cast<int>(nb.size()), TRUE);
    return r - CSTR_EQUAL;
}

// The UTF-16 environment block: "NAME=value\0...\0\0", sorted by name without regard to case (as Windows wants it).
Result<std::wstring> environment_block(std::vector<std::string> entries) {
    std::vector<std::wstring> wide;
    bool has_root = false;
    for (const auto& e : entries) {
        auto w = win::widen(e);
        if (!w) return fail("invalid", "an environment entry is not valid UTF-8");
        const auto name = w->substr(0, w->find(L'='));
        if (::CompareStringOrdinal(name.data(), static_cast<int>(name.size()), L"SystemRoot", 10, TRUE) == CSTR_EQUAL) has_root = true;
        wide.push_back(std::move(*w));
    }
    if (!has_root) {
        std::array<wchar_t, MAX_PATH + 1> buf{};
        const DWORD n = ::GetEnvironmentVariableW(L"SystemRoot", buf.data(), static_cast<DWORD>(buf.size()));
        if (n > 0 && n < buf.size()) wide.push_back(L"SystemRoot=" + std::wstring(buf.data(), n));
    }
    std::ranges::stable_sort(wide, [](const std::wstring& a, const std::wstring& b) { return compare_names(a, b) < 0; });
    std::wstring block;
    for (const auto& w : wide) {
        block += w;
        block.push_back(L'\0');
    }
    if (wide.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

bool is_batch_file(const std::filesystem::path& p) {
    std::wstring ext = p.extension().native();
    std::ranges::transform(ext, ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return ext == L".bat" || ext == L".cmd";
}

// RAII owner of a PROC_THREAD_ATTRIBUTE_LIST.
class AttributeList {
public:
    explicit AttributeList(DWORD count) {
        SIZE_T size = 0;
        (void)::InitializeProcThreadAttributeList(nullptr, count, 0, &size);
        storage_.resize(size);
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());   // opaque storage
        ok_ = size > 0 && ::InitializeProcThreadAttributeList(list_, count, 0, &size) != 0;
    }
    ~AttributeList() {
        if (ok_) ::DeleteProcThreadAttributeList(list_);
    }
    AttributeList(const AttributeList&) = delete;
    AttributeList& operator=(const AttributeList&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }
    bool add(DWORD_PTR attribute, void* value, SIZE_T size) {
        return ::UpdateProcThreadAttribute(list_, 0, attribute, value, size, nullptr, nullptr) != 0;
    }

private:
    std::vector<std::byte> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
    bool ok_ = false;
};

Result<win::Handle> make_job(const SpawnOptions& options, bool sandboxed, bool deny_children) {
    win::Handle job(::CreateJobObjectW(nullptr, nullptr));
    if (!job.valid()) return fail("io", "CreateJobObject failed: " + win::last_error_text());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (options.limits.cpu_seconds) {
        const std::uint64_t s = std::min<std::uint64_t>(*options.limits.cpu_seconds, 100'000'000ULL);
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_TIME;
        limits.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = static_cast<LONGLONG>(s * 10'000'000ULL);
    }
    if (deny_children) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        limits.BasicLimitInformation.ActiveProcessLimit = 1;
    }
    if (::SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits) == 0) {
        return fail("io", "SetInformationJobObject failed: " + win::last_error_text());
    }
    if (sandboxed) {
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS |
                                 JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                 JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
        if (::SetInformationJobObject(job.get(), JobObjectBasicUIRestrictions, &ui, sizeof ui) == 0) {
            return fail("unavailable", "The sandbox's job limits cannot be set: " + win::last_error_text());
        }
    }
    return job;
}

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
    auto env_entries = options.env.entries();
    for (const auto& e : env_entries) {
        if (__builtin_add_overflow(total, e.size() + 1, &total)) return fail("invalid", "environment too long");
    }
    if (total > kMaxArgBytesTotal) return fail("invalid", "arguments and environment are too long");
    if (options.limits.file_bytes || options.limits.open_files) {
        return fail("unavailable", "Windows has no per-process file size or open file limit; the program is not started "
                                   "without the limits it asked for.");
    }
    if (!options.child_files.empty()) return fail("unavailable", "child_files are not supported on Windows");

    const auto path_value = options.env.get("PATH").value_or("");
    auto exe = resolve_executable(options.argv.front(), options.lookup, path_value);
    if (!exe) return std::unexpected(exe.error());
    if (is_batch_file(*exe)) {
        return fail("invalid", "batch files (.bat, .cmd) are not started: cmd.exe would parse their arguments again");
    }
    std::filesystem::path cwd = options.cwd;
    if (!cwd.empty()) {
        std::error_code ec;
        if (!std::filesystem::is_directory(cwd, ec) || win::is_special_path(cwd)) {
            return fail("invalid", "the working directory does not exist");
        }
    }

    auto in = prepare(options.in, 0);
    if (!in) return std::unexpected(in.error());
    auto out = prepare(options.out, 1);
    if (!out) return std::unexpected(out.error());
    auto err = prepare(options.err, 2);
    if (!err) return std::unexpected(err.error());

    detail::SandboxLaunch launch;
    if (options.sandbox) {
        auto l = detail::prepare_sandbox(*options.sandbox, *exe, cwd);
        if (!l) return std::unexpected(l.error());
        launch = std::move(*l);
        for (const auto& [k, v] : launch.env) {
            std::erase_if(env_entries, [&](const std::string& e) {
                const auto name = e.substr(0, e.find('='));
                return name.size() == k.size() && std::ranges::equal(name, k, [](char a, char b) {
                           return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
                       });
            });
            env_entries.push_back(k + "=" + v);
        }
        if (cwd.empty()) cwd = launch.cwd;
    }

    auto line = command_line(options.argv);
    if (!line) return std::unexpected(line.error());
    auto block = environment_block(env_entries);
    if (!block) return std::unexpected(block.error());
    if (line->size() + block->size() > kMaxArgBytesTotal) return fail("invalid", "arguments and environment are too long");

    auto job = make_job(options, static_cast<bool>(options.sandbox), launch.deny_children);
    if (!job) return std::unexpected(job.error());

    // Inheritable copies of exactly the three child handles, for the duration of the call.
    auto in_h = duplicate(in->child.get(), true);
    if (!in_h) return std::unexpected(in_h.error());
    auto out_h = duplicate(out->child.get(), true);
    if (!out_h) return std::unexpected(out_h.error());
    Result<win::Handle> err_h = err->to_stdout ? win::Handle() : duplicate(err->child.get(), true);
    if (!err_h) return std::unexpected(err_h.error());
    const HANDLE err_handle = err->to_stdout ? out_h->get() : err_h->get();
    std::vector<HANDLE> inherit = {in_h->get(), out_h->get()};
    if (!err->to_stdout) inherit.push_back(err_h->get());

    DWORD child_policy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    AttributeList attrs(3);
    if (!attrs.ok() || !attrs.add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(), inherit.size() * sizeof(HANDLE))) {
        return fail("io", "cannot set the inherited handles: " + win::last_error_text());
    }
    if (launch.capabilities != nullptr &&
        !attrs.add(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, launch.capabilities, sizeof(SECURITY_CAPABILITIES))) {
        return fail("unavailable", "The sandbox (AppContainer) cannot be applied: " + win::last_error_text());
    }
    if (launch.deny_children && !attrs.add(PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &child_policy, sizeof child_policy)) {
        return fail("unavailable", "The sandbox's child-process policy cannot be applied: " + win::last_error_text());
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_h->get();
    si.StartupInfo.hStdOutput = out_h->get();
    si.StartupInfo.hStdError = err_handle;
    si.lpAttributeList = attrs.get();
    DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (options.group != Group::inherit) flags |= DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;

    std::wstring cmd = *line;   // CreateProcessW may write into the command line buffer
    std::wstring env_block = *block;
    PROCESS_INFORMATION pi{};
    BOOL ok = FALSE;
    if (launch.token != nullptr) {
        ok = ::CreateProcessAsUserW(launch.token, exe->c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, env_block.data(),
                                    cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
    } else {
        ok = ::CreateProcessW(exe->c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, env_block.data(),
                              cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
    }
    if (ok == 0) {
        const DWORD e = ::GetLastError();
        const bool missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
        if (options.sandbox && !missing) {
            return fail("unavailable", std::format("The program cannot be started in its sandbox: {}", win::error_text(e)));
        }
        return fail(missing ? "not_found" : "io", std::format("cannot start {}: {}", options.argv.front(), win::error_text(e)));
    }
    win::Handle process(pi.hProcess);
    win::Handle thread(pi.hThread);
    if (::AssignProcessToJobObject(job->get(), process.get()) == 0) {
        const std::string why = win::last_error_text();
        (void)::TerminateProcess(process.get(), detail::ended_exit_code(SIGKILL));
        (void)::WaitForSingleObject(process.get(), 5000);
        return fail(options.sandbox ? "unavailable" : "io", "cannot put the child into its job object: " + why);
    }
    if (::ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        const std::string why = win::last_error_text();
        (void)::TerminateJobObject(job->get(), detail::ended_exit_code(SIGKILL));
        return fail("io", "cannot start the child: " + why);
    }

    auto state = std::make_unique<State>();
    state->process = std::move(process);
    state->job = std::move(*job);
    state->pid = static_cast<pid_t>(pi.dwProcessId);
    state->pgid = options.group == Group::inherit ? 0 : state->pid;
    state->kill_group_on_exit = options.kill_group_on_exit;
    state->in = std::move(in->parent_end);
    state->out = std::move(out->parent_end);
    state->err = std::move(err->parent_end);
    state->sandbox = std::move(launch.run);
    return Process(std::move(state));
}

}   // namespace astrala::proc

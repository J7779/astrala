// astrala-gpu-lock: run one command while holding the machine-wide "one heavy GPU job" lock.
// Port of tools/gpu_lock.py (same lock file, same flock(2) lock, same file contents), so a builder using the
// Python tool and one using this program exclude each other.
//
//     astrala-gpu-lock -- <command> [args...]
//
// The lock is <repo>/.test-data/gpu.lock (ASTRALA_GPU_LOCK_FILE overrides it; tests only). It is an exclusive
// flock on an open descriptor: the kernel releases it when this process ends, however it ends. The descriptor is
// close-on-exec, so the command itself does not hold the lock (as Python's non-inheritable files).
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

extern char** environ;

namespace {

constexpr std::size_t kCommandEcho = 200;   // Python: ' '.join(args)[:200]
constexpr int kPollSeconds = 1;
constexpr int kWaitNoticeEvery = 60;

constexpr std::string_view kUsage =
    "Run one command while holding the machine-wide \"one heavy GPU job\" lock.\n\n"
    "    astrala-gpu-lock -- <command> [args...]\n\n"
    "Development helper: several workers (or test runs) that each start a real generation at the same time saturate\n"
    "the GPU and can make the whole desktop unresponsive. Everything that loads a real model or runs a real generation\n"
    "outside the app goes through this lock, so only one runs at a time. The lock is a file lock\n"
    "(<repo>/.test-data/gpu.lock, shared with tools/gpu_lock.py): it is released when the command ends, however it ends.\n";

std::atomic<pid_t> g_child{0};

// Python's call() kills the child when the waiting parent is interrupted; do the same for INT/TERM/HUP.
extern "C" void on_signal(int) {
    const pid_t c = g_child.load();
    if (c > 0) kill(c, SIGKILL);
}

std::filesystem::path lock_path() {
    if (const char* o = std::getenv("ASTRALA_GPU_LOCK_FILE"); o != nullptr && o[0] == '/') return o;
    return std::filesystem::path(ASTRALA_REPO_ROOT) / ".test-data" / "gpu.lock";
}

void write_all(int fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t n = ::write(fd, text.data(), text.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
}

// Truncates the lock file and writes `text` at its start.
void set_contents(int fd, std::string_view text) {
    (void)::ftruncate(fd, 0);
    (void)::lseek(fd, 0, SEEK_SET);
    write_all(fd, text);
    (void)::fsync(fd);
}

}   // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args.front() == "--") args.erase(args.begin());
    if (args.empty()) {
        std::fputs(kUsage.data(), stdout);
        return 2;
    }
    const std::filesystem::path lock = lock_path();
    std::error_code ec;
    std::filesystem::create_directories(lock.parent_path(), ec);
    const int fd = ::open(lock.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        std::fputs(std::format("[gpu_lock] cannot open {}: {}\n", lock.string(), std::strerror(errno)).c_str(), stderr);
        return 1;
    }
    const auto t0 = std::chrono::steady_clock::now();
    while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
        if (waited % kWaitNoticeEvery == 0) {
            std::fputs(std::format("[gpu_lock] waiting for another heavy job ({} s)\n", waited).c_str(), stderr);
            std::fflush(stderr);
        }
        std::this_thread::sleep_for(std::chrono::seconds(kPollSeconds));
    }
    std::string joined;
    for (const auto& a : args) {
        if (!joined.empty()) joined += ' ';
        joined += a;
    }
    if (joined.size() > kCommandEcho) joined.resize(kCommandEcho);   // Python slices code points; ASCII commands agree
    set_contents(fd, std::format("{} {}\n", ::getpid(), joined));

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &sa, nullptr);

    std::vector<char*> cargv;
    cargv.reserve(args.size() + 1);
    for (auto& a : args) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, cargv[0], nullptr, nullptr, cargv.data(), environ);
    int code = 0;
    if (rc != 0) {
        // Python: FileNotFoundError escapes subprocess.call -> traceback, exit status 1.
        std::fputs(std::format("[gpu_lock] cannot run {}: {}\n", args.front(), std::strerror(rc)).c_str(), stderr);
        code = 1;
    } else {
        g_child.store(pid);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        g_child.store(0);
        // subprocess.call returns -signal for a killed child; sys.exit(-n) gives the status (-n) & 0xFF.
        if (WIFEXITED(status)) code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) code = (256 - WTERMSIG(status)) & 0xFF;
        else code = 1;
    }
    set_contents(fd, {});
    ::close(fd);   // releases the lock
    return code;
}

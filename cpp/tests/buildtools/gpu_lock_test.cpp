// astrala-gpu-lock (port of tools/gpu_lock.py): exclusion, the lock file's contents, exit codes, release.
#include <cstdlib>
#include <thread>

#include "astrala/proc/guardian.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala::buildtools::test_support;

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace {
std::vector<std::pair<std::string, std::string>> lock_env(const stdfs::path& lock) {
    return {{"ASTRALA_GPU_LOCK_FILE", lock.string()}};
}
bool lock_is_free(const stdfs::path& lock) {
    const int fd = ::open(lock.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return true;
    const bool free = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
    ::close(fd);
    return free;
}
}   // namespace

TEST(gpu_lock_usage_without_a_command) {
    auto r = run({tool("astrala-gpu-lock").string()});
    CHECK_EQ(r.code, 2);
    CHECK(contains(r.output, "astrala-gpu-lock -- <command>"));
    auto r2 = run({tool("astrala-gpu-lock").string(), "--"});
    CHECK_EQ(r2.code, 2);
}

TEST(gpu_lock_runs_the_command_and_returns_its_status) {
    const auto dir = scratch("gpulock-status");
    const auto lock = dir / "gpu.lock";
    auto ok = run({tool("astrala-gpu-lock").string(), "--", "/bin/echo", "hello"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(ok.code, 0);
    CHECK(contains(ok.output, "hello"));
    auto seven = run({tool("astrala-gpu-lock").string(), "--", "/bin/sh", "-c", "exit 7"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(seven.code, 7);
    // Python: subprocess.call -> -9 -> sys.exit(-9) -> status 247.
    auto killed = run({tool("astrala-gpu-lock").string(), "--", "/bin/sh", "-c", "kill -9 $$"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(killed.code, 247);
    auto missing = run({tool("astrala-gpu-lock").string(), "--", "/nonexistent/program"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(missing.code, 1);
    CHECK(read(lock).empty());          // emptied after the command
    CHECK(lock_is_free(lock));
}

TEST(gpu_lock_excludes_a_second_holder_and_records_the_holder) {
    const auto dir = scratch("gpulock-excl");
    const auto lock = dir / "gpu.lock";
    std::jthread first([&] {
        (void)run({tool("astrala-gpu-lock").string(), "--", "/bin/sleep", "2"}, std::chrono::seconds(30), lock_env(lock));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const std::string holder = read(lock);
    CHECK(contains(holder, " /bin/sleep 2\n"));
    CHECK(!lock_is_free(lock));
    const auto t0 = std::chrono::steady_clock::now();
    auto second = run({tool("astrala-gpu-lock").string(), "--", "/bin/echo", "second"}, std::chrono::seconds(30), lock_env(lock));
    const auto waited = std::chrono::steady_clock::now() - t0;
    CHECK_EQ(second.code, 0);
    CHECK(contains(second.output, "[gpu_lock] waiting for another heavy job (0 s)"));
    CHECK(waited >= std::chrono::milliseconds(1000));
    first.join();
    CHECK(lock_is_free(lock));
}

TEST(gpu_lock_waits_for_a_lock_held_by_another_process) {
    // A holder that is not this tool (as tools/gpu_lock.py would be): plain flock on the same file.
    const auto dir = scratch("gpulock-foreign");
    const auto lock = dir / "gpu.lock";
    const int fd = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(::flock(fd, LOCK_EX) == 0);
    std::jthread release([fd] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        ::flock(fd, LOCK_UN);
        ::close(fd);
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto r = run({tool("astrala-gpu-lock").string(), "--", "/bin/echo", "after"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(r.code, 0);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(1400));
}

TEST(gpu_lock_default_path_is_the_python_tools_lock_file) {
    // Same file as tools/gpu_lock.py: <repo>/.test-data/gpu.lock (the string is compiled into the tool).
    auto strings = run({"/usr/bin/strings", tool("astrala-gpu-lock").string()});
    CHECK(contains(strings.output, ".test-data"));
    CHECK(contains(strings.output, "gpu.lock"));
}

#else   // ASTRALA_WINDOWS

// Windows: the commands are Windows programs (cmd.exe, and this test program as a 2-second holder); a foreign
// holder is a LockFileEx lock on the same file (what the tool itself takes).
#include <windows.h>

namespace {
std::vector<std::pair<std::string, std::string>> lock_env(const stdfs::path& lock, std::string_view sleep_ms = {}) {
    std::vector<std::pair<std::string, std::string>> env{{"ASTRALA_GPU_LOCK_FILE", lock.string()}};
    if (!sleep_ms.empty()) env.emplace_back("ASTRALA_GPU_LOCK_TEST_SLEEP_MS", std::string(sleep_ms));
    return env;
}
HANDLE open_lock(const stdfs::path& lock, DWORD disposition) {
    return ::CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}
bool lock_is_free(const stdfs::path& lock) {
    HANDLE h = open_lock(lock, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE) return true;
    OVERLAPPED ov{};
    const bool free = ::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &ov) != 0;
    if (free) (void)::UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov);
    ::CloseHandle(h);
    return free;
}
std::string self() {
    auto p = astrala::proc::current_executable();
    return p ? p->string() : std::string();
}
}   // namespace

// The 2-second holder: this program run by the tool with ASTRALA_GPU_LOCK_TEST_SLEEP_MS set (does nothing otherwise).
TEST(gpu_lock_helper_sleep) {
    if (const char* ms = std::getenv("ASTRALA_GPU_LOCK_TEST_SLEEP_MS"); ms != nullptr)
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(ms)));
}

TEST(gpu_lock_usage_without_a_command) {
    auto r = run({tool("astrala-gpu-lock").string()});
    CHECK_EQ(r.code, 2);
    CHECK(contains(r.output, "astrala-gpu-lock -- <command>"));
    auto r2 = run({tool("astrala-gpu-lock").string(), "--"});
    CHECK_EQ(r2.code, 2);
}

TEST(gpu_lock_runs_the_command_and_returns_its_status) {
    const auto dir = scratch("gpulock-status");
    const auto lock = dir / "gpu.lock";
    auto ok = run({tool("astrala-gpu-lock").string(), "--", "cmd.exe", "/c", "echo hello"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(ok.code, 0);
    CHECK(contains(ok.output, "hello"));
    auto seven = run({tool("astrala-gpu-lock").string(), "--", "cmd.exe", "/c", "exit 7"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(seven.code, 7);
    // (POSIX also checks a command killed by SIGKILL -> 247; Windows has no signals.)
    auto missing = run({tool("astrala-gpu-lock").string(), "--", "C:\\nonexistent\\program.exe"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(missing.code, 1);
    CHECK(read(lock).empty());          // emptied after the command
    CHECK(lock_is_free(lock));
}

TEST(gpu_lock_excludes_a_second_holder_and_records_the_holder) {
    const auto dir = scratch("gpulock-excl");
    const auto lock = dir / "gpu.lock";
    const std::string me = self();
    REQUIRE(!me.empty());
    std::jthread first([&] {
        (void)run({tool("astrala-gpu-lock").string(), "--", me, "gpu_lock_helper_sleep"}, std::chrono::seconds(60), lock_env(lock, "2000"));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    const std::string holder = read(lock);
    if (!contains(holder, " " + me + " gpu_lock_helper_sleep\n")) std::fprintf(stderr, "  the lock file says: %s\n", holder.c_str());
    CHECK(contains(holder, " " + me + " gpu_lock_helper_sleep\n"));
    CHECK(!lock_is_free(lock));
    const auto t0 = std::chrono::steady_clock::now();
    auto second = run({tool("astrala-gpu-lock").string(), "--", "cmd.exe", "/c", "echo second"}, std::chrono::seconds(60), lock_env(lock));
    const auto waited = std::chrono::steady_clock::now() - t0;
    CHECK_EQ(second.code, 0);
    CHECK(contains(second.output, "[gpu_lock] waiting for another heavy job (0 s)"));
    CHECK(waited >= std::chrono::milliseconds(500));
    first.join();
    CHECK(lock_is_free(lock));
}

TEST(gpu_lock_waits_for_a_lock_held_by_another_process) {
    const auto dir = scratch("gpulock-foreign");
    const auto lock = dir / "gpu.lock";
    HANDLE h = open_lock(lock, OPEN_ALWAYS);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    OVERLAPPED ov{};
    REQUIRE(::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov) != 0);
    std::jthread release([h] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        OVERLAPPED o{};
        (void)::UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &o);
        ::CloseHandle(h);
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto r = run({tool("astrala-gpu-lock").string(), "--", "cmd.exe", "/c", "echo after"}, std::chrono::seconds(30), lock_env(lock));
    CHECK_EQ(r.code, 0);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(1400));
}

TEST(gpu_lock_default_path_is_the_python_tools_lock_file) {
    // The string compiled into the tool (POSIX reads it with strings(1); here the program's bytes are searched).
    const std::string bytes = read(tool("astrala-gpu-lock"));
    CHECK(contains(bytes, ".test-data"));
    CHECK(contains(bytes, "gpu.lock"));
}

#endif

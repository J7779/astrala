// One heavy generation at a time (in-process gate with a FIFO queue) and file locks across processes.
//
// Python reference: astrala/gpu_jobs.py (heavy(kind, label), status()), tools/gpu_lock.py (flock on
// .test-data/gpu.lock, the owner written into the file, released however the holder ends).
#pragma once

#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::proc {

inline constexpr std::size_t kHeavyLabelMax = 120;   // gpu_jobs.py label[:120] (characters; here UTF-8 code points)

class HeavyGate;

// Holds the gate while alive; releasing (destruction or release()) lets the next waiter in.
class HeavyLease {
public:
    HeavyLease() noexcept = default;
    HeavyLease(HeavyLease&& other) noexcept;
    HeavyLease& operator=(HeavyLease&& other) noexcept;
    HeavyLease(const HeavyLease&) = delete;
    HeavyLease& operator=(const HeavyLease&) = delete;
    ~HeavyLease() { release(); }
    // Releases the gate (idempotent).
    void release() noexcept;
    [[nodiscard]] bool held() const noexcept { return gate_ != nullptr; }

private:
    friend class HeavyGate;
    explicit HeavyLease(HeavyGate* gate) noexcept : gate_(gate) {}
    HeavyGate* gate_ = nullptr;
};

struct HeavyStatus {
    bool busy = false;
    std::string kind;          // "image", "video", "audio", "3d", ...
    std::string label;         // may quote another account's prompt: show only to its owner / admins
    double seconds = 0;        // held for, rounded to 0.1 (gpu_jobs.py)
    std::size_t waiting = 0;
};

// First come, first served: one holder at a time, waiters admitted in arrival order. Thread-safe.
// A lease must not outlive its gate.
class HeavyGate {
public:
    HeavyGate() = default;
    HeavyGate(const HeavyGate&) = delete;
    HeavyGate& operator=(const HeavyGate&) = delete;
    ~HeavyGate() = default;

    // Waits for the gate. Errors: "timeout", "cancelled" (the waiter leaves the queue; order of the others kept).
    [[nodiscard]] Result<HeavyLease> acquire(std::string_view kind, std::string_view label,
                                             std::chrono::milliseconds timeout = std::chrono::milliseconds::max(),
                                             std::stop_token stop = {});
    // The gate if it is free and nobody waits; std::nullopt otherwise.
    [[nodiscard]] std::optional<HeavyLease> try_acquire(std::string_view kind, std::string_view label);
    [[nodiscard]] HeavyStatus status() const;

private:
    friend class HeavyLease;
    void release() noexcept;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    // Invariant: serving_ <= next_ticket_; the holder (if busy_) has ticket serving_ - 1; waiters hold tickets in
    // [serving_, next_ticket_) minus abandoned_ ones, which are skipped when their turn comes.
    std::uint64_t next_ticket_ = 0;
    std::uint64_t serving_ = 0;
    std::vector<std::uint64_t> abandoned_;
    bool busy_ = false;
    std::size_t waiting_ = 0;
    std::string kind_;
    std::string label_;
    std::chrono::steady_clock::time_point since_{};
};

// The gate of this process (gpu_jobs.heavy()).
[[nodiscard]] HeavyGate& heavy_gate();

// ------------------------------------------------------------------------------------------------- file locks

enum class LockMode { exclusive, shared };

// An flock() on an open file: held until destruction or unlock(), released by the kernel when the process ends
// however it ends. Two FileLock objects of one process on the same file also exclude each other.
class FileLock {
public:
    FileLock() noexcept = default;
    FileLock(FileLock&&) noexcept = default;
    FileLock& operator=(FileLock&&) noexcept = default;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock() = default;   // closing the descriptor releases the lock

    // Takes the lock if it is free now (file created 0600 if missing). Error "busy" if held elsewhere, "io".
    [[nodiscard]] static Result<FileLock> try_lock(const std::filesystem::path& path, LockMode mode = LockMode::exclusive);
    // Waits for the lock (polling, as tools/gpu_lock.py). Errors: "timeout", "cancelled", "io".
    [[nodiscard]] static Result<FileLock> lock(const std::filesystem::path& path, LockMode mode = LockMode::exclusive,
                                               std::chrono::milliseconds timeout = std::chrono::milliseconds::max(),
                                               std::stop_token stop = {});
    // Replaces the file's content with `text` (gpu_lock.py writes "<pid> <command>"). Error "io".
    [[nodiscard]] Status write_owner(std::string_view text);
    // Releases the lock and empties nothing (gpu_lock.py truncates the owner text itself: call write_owner("")).
    void unlock() noexcept { fd_.reset(); }
    [[nodiscard]] bool held() const noexcept { return fd_.valid(); }

private:
    explicit FileLock(UniqueFd fd) noexcept : fd_(std::move(fd)) {}
    UniqueFd fd_;
};

// The machine-wide "one heavy GPU job" lock file of tools/gpu_lock.py: <repo>/.test-data/gpu.lock.
[[nodiscard]] std::filesystem::path gpu_lock_path(const std::filesystem::path& repo_root);
// Interval between attempts of FileLock::lock().
inline constexpr std::chrono::milliseconds kFileLockPoll{100};

}   // namespace astrala::proc

// Ports astrala/gpu_jobs.py (heavy, status, STATE) with a FIFO ticket queue (review6 crosscut X2 fix: first come,
// first served, cancellable while waiting).
#include "astrala/feat_providers/gpu_jobs.hpp"

#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>

#include "astrala/base/clock.hpp"
#include "internal.hpp"

namespace astrala::feat_providers {
namespace {

struct GpuState {
    std::mutex mu;                       // guards everything below
    std::condition_variable_any cv;
    std::deque<std::uint64_t> queue;     // waiting tickets in arrival order
    std::optional<std::uint64_t> holder; // ticket holding the machine
    std::uint64_t next = 1;
    std::string kind, label;
    std::optional<double> since;
};

GpuState& state() {
    static GpuState s;
    return s;
}

void release(std::uint64_t ticket) {
    GpuState& s = state();
    {
        std::lock_guard lock(s.mu);
        if (s.holder != ticket) return;
        s.holder.reset();
        s.kind.clear();
        s.label.clear();
        s.since.reset();
    }
    s.cv.notify_all();
}

}   // namespace

HeavyJob& HeavyJob::operator=(HeavyJob&& other) noexcept {
    if (this != &other) {
        if (ticket_) release(*ticket_);
        ticket_ = std::exchange(other.ticket_, std::nullopt);
    }
    return *this;
}

HeavyJob::~HeavyJob() {
    if (ticket_) release(*ticket_);
}

Result<HeavyJob> heavy(std::string_view kind, std::string_view label, std::stop_token stop) {
    GpuState& s = state();
    std::unique_lock lock(s.mu);
    const std::uint64_t ticket = s.next++;
    s.queue.push_back(ticket);
    const bool got = s.cv.wait(lock, stop, [&] { return !s.holder && s.queue.front() == ticket; });
    if (!got) {
        std::erase(s.queue, ticket);
        lock.unlock();
        s.cv.notify_all();   // the next ticket may be first now
        return fail("cancelled", "The job was cancelled while it waited for its turn.", 499);
    }
    s.queue.pop_front();
    s.holder = ticket;
    s.kind = std::string(kind);
    s.label = cut_utf8(label, kGpuLabelMax);
    s.since = now_unix();
    return HeavyJob(ticket);
}

Json gpu_status() {
    GpuState& s = state();
    std::lock_guard lock(s.mu);
    const bool busy = s.since.has_value();
    return Json::object({{"busy", busy}, {"kind", busy ? Json(s.kind) : Json()}, {"label", busy ? Json(s.label) : Json()},
                         {"seconds", busy ? Json(round_to(now_unix() - *s.since, 1)) : Json(0)},
                         {"waiting", static_cast<long long>(s.queue.size())}});
}

}   // namespace astrala::feat_providers

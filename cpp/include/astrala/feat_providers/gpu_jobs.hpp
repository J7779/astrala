// One heavy generation at a time (WP-04). Ports astrala/gpu_jobs.py: image, video, 3D, speech and music jobs hold
// the machine through heavy(); waiters are served first come, first served (a ticket queue, so a worker that
// releases and re-acquires cannot jump the queue: review6 crosscut X2), and a waiter can be cancelled by its stop
// token. Process-wide; thread-safe.
#pragma once

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_providers {

inline constexpr std::size_t kGpuLabelMax = 120;   // label[:120]

// Holding the machine; releasing = destruction (also on error paths).
class HeavyJob {
public:
    HeavyJob() = default;
    HeavyJob(HeavyJob&& other) noexcept : ticket_(std::exchange(other.ticket_, std::nullopt)) {}
    HeavyJob& operator=(HeavyJob&& other) noexcept;
    HeavyJob(const HeavyJob&) = delete;
    HeavyJob& operator=(const HeavyJob&) = delete;
    ~HeavyJob();
    [[nodiscard]] bool held() const noexcept { return ticket_.has_value(); }

private:
    friend Result<HeavyJob> heavy(std::string_view, std::string_view, std::stop_token);
    explicit HeavyJob(std::uint64_t ticket) : ticket_(ticket) {}
    std::optional<std::uint64_t> ticket_;
};

// Waits its turn and holds the machine for one job. Error "cancelled" when `stop` is requested while waiting.
[[nodiscard]] Result<HeavyJob> heavy(std::string_view kind, std::string_view label, std::stop_token stop = {});
// {"busy", "kind", "label", "seconds", "waiting"} (the label may quote a prompt: never return it to other accounts).
[[nodiscard]] Json gpu_status();

}   // namespace astrala::feat_providers

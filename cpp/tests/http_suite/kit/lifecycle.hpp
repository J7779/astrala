// Test kit (NP-08): bookkeeping of everything a test starts (server processes, fake servers, child processes), so
// the runner can report anything that was not stopped, or that outlived its stop, as a failure ("LEFT BEHIND").
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace astrala::kit {

// Registers a live resource; returns its id. Unregister when it is stopped.
[[nodiscard]] std::uint64_t lifecycle_register(std::string description);
void lifecycle_unregister(std::uint64_t id) noexcept;
// Records something that survived a stop (a process, a listening port); it stays a failure until the end.
void lifecycle_leftover(std::string description);
// Everything still registered plus every recorded leftover.
[[nodiscard]] std::vector<std::string> lifecycle_leftovers();

}   // namespace astrala::kit

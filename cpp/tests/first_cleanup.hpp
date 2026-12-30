// Waits for the first clean-up of old records, which an app starts in the background as soon as it has started.
// It deletes rows older than the retention period, so also the ones a test dates long ago (now = 0): tests that start
// an app in their own process begin when it is over.
#pragma once

#include <chrono>
#include <thread>

#include "astrala/app/services.hpp"

namespace astrala::testing {

template <class App>
void wait_first_cleanup(App& app) {
    // After a critical feature failed, nothing is started and no clean-up will come: a short wait then.
    const auto limit = std::chrono::seconds(app.feature_report().errors.empty() ? 30 : 2);
    const auto end = std::chrono::steady_clock::now() + limit;
    while (app.services().status().get("feature_maintenance").is_null() && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

}   // namespace astrala::testing

// Shared test support for cpp/tests/feat_helpers.
#pragma once
#include <chrono>
#include <filesystem>
#include <print>
#include <string>
#include <thread>

#include "astrala/base/fs.hpp"
#include "astrala/feat_helpers/host.hpp"

namespace wp25 {

inline std::filesystem::path repo() { return std::filesystem::weakly_canonical(ASTRALA_REPO_ROOT); }
inline std::filesystem::path scratch(const std::string& name) {
    std::filesystem::path p = std::filesystem::weakly_canonical(ASTRALA_WP25_SCRATCH) / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    (void)astrala::fs::create_directories(p, 0700);
    return std::filesystem::canonical(p);
}

inline astrala::feat_helpers::HostOptions host_options(const std::string& name, bool sandbox = true) {
    auto base = scratch(name);
    astrala::feat_helpers::HostOptions o;
    o.root = repo();
    o.logs = base / "logs";
    (void)astrala::fs::create_directories(o.logs, 0700);
    o.work = base / "work";
    o.sandbox = sandbox;
    o.tune = [](astrala::proc::HelperConfig& c) {
        c.start_timeout = std::chrono::milliseconds{20'000};
        c.heartbeat_interval = std::chrono::milliseconds{300};
        c.heartbeat_timeout = std::chrono::milliseconds{2'000};
        c.backoff_initial = std::chrono::milliseconds{50};
        c.backoff_max = std::chrono::milliseconds{200};
        c.shutdown_grace = std::chrono::milliseconds{2'000};
    };
    return o;
}

inline astrala::app::HelperSpec fake_spec(const std::string& name = "fake") {
    astrala::app::HelperSpec s;
    s.name = name;
    s.request_timeout = std::chrono::milliseconds{20'000};
    return s;
}

}   // namespace wp25

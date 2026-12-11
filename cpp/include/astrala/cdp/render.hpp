// astrala::cdp::render — the `browser` helper's work, port of cpp/helpers/browser.py (2026-12-09), on cdp::Browser
// instead of Playwright. Runs in the helper process only (cpp/src/cdp/browser_main.cpp); the SSRF decision and every
// fetch stay in the core: each request the page makes is paused and asked of the core with ask("fetch", ...)
// (feat_devtools::browser::FetchBroker answers), which checks it (netguard rules, own listeners, link-local,
// guarded or local mode), fetches it and writes the body to a file in this helper's temp folder. Any ask error is a
// refusal. The browser also gets an unreachable proxy (127.0.0.1:9, loopback included), so a request that slipped
// past the interception (a WebSocket, a preconnect) fails. Chromium's own sandbox stays on.
//
//   available {}                                 -> {available, detail, sandbox}
//   render {url, timeout, screenshot}            -> {url, final_url, title, text, truncated, screenshot_path, blocked,
//                                                    requests, bytes, error, sandbox}
//   ask "fetch" {method, url, headers, body_path, navigation, timeout} -> {status, headers, body_path, final_url}
#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/cdp/browser.hpp"

namespace astrala::cdp::render {

// browser.py constants.
inline constexpr double kDefaultTimeout = 25.0;
inline constexpr double kMinTimeout = 1.0, kMaxTimeout = 120.0;
inline constexpr std::size_t kMaxText = 40'000;            // code points, as Python's text[:MAX_TEXT]
inline constexpr std::size_t kMaxTitle = 300;
inline constexpr std::size_t kMaxRequests = 300;
inline constexpr std::size_t kMaxTotalBytes = 25u * 1024 * 1024;
inline constexpr std::size_t kMaxResponseBytes = 8u * 1024 * 1024;
inline constexpr std::size_t kMaxBlocked = 50;
inline constexpr std::size_t kMaxUrl = 4096;               // render's url parameter
inline constexpr double kRequestTimeout = 15.0;             // min(15.0, timeout) per fetch question
inline constexpr std::chrono::milliseconds kAskTimeout{20'000};
inline constexpr std::chrono::milliseconds kScreenshotTimeout{8'000};
inline constexpr int kViewportWidth = 1280, kViewportHeight = 800;
inline constexpr std::string_view kUserAgent = "Mozilla/5.0 (Macintosh) AstralaBrowser/1";
inline constexpr std::string_view kDeadProxy = "http://127.0.0.1:9";

// What render needs from the helper runtime (helperkit::Request in the program; a fake in tests).
struct Host {
    // Asks the core; every error is a refusal.
    std::function<Result<Json>(std::string_view question, const Json& data, std::chrono::milliseconds timeout)> ask;
    std::filesystem::path tmpdir;   // the helper's private temp folder (ASTRALA_HELPER_TMP)
    std::stop_token stop;           // the request was cancelled
    FindOptions find;               // where to look for the browser
};

// browser.py available(): is a browser there, and is its sandbox on (always, or the tool is unavailable).
[[nodiscard]] Json available(const FindOptions& find = {});

// browser.py render_method(): validates params ("bad_request" "expected a URL"), renders, returns the result object.
// "unavailable" when no browser can be started.
[[nodiscard]] Result<Json> render(const Host& host, const Json& params);

// Python's text[:n] on code points, and len(text) > n.
[[nodiscard]] std::string clip_code_points(std::string_view text, std::size_t n, bool* truncated = nullptr);
// Python's str.strip() for the whitespace innerText produces (ASCII whitespace and U+00A0 are both stripped).
[[nodiscard]] std::string strip(std::string_view text);

}   // namespace astrala::cdp::render

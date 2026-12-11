// Named limits of the application core (WP-01). Python sources: server.py (ANONYMOUS_BODY_BYTES, LOCAL_BODY_BYTES,
// _credential_checks_out, timeout_graceful_shutdown), docs ARCHITECTURE.md §1.1–§1.3.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace astrala::app {

// ---- connections (ARCHITECTURE §1.1)
inline constexpr std::size_t kMaxConnections = 512;                    // above it: 503 and close (http library)
inline constexpr std::chrono::seconds kHeaderReadTimeout{30};
inline constexpr std::chrono::seconds kIdleKeepAliveTimeout{75};
inline constexpr std::chrono::seconds kBodyReadTimeout{120};
inline constexpr std::chrono::seconds kWriteTimeout{120};
inline constexpr std::chrono::seconds kShutdownGrace{20};              // uvicorn timeout_graceful_shutdown

// ---- request bodies (server.py _body_limit)
inline constexpr std::uint64_t kAnonymousBodyBytes = 1024ULL * 1024;          // server mode, no checked credential
inline constexpr std::uint64_t kLocalBodyBytes = 512ULL * 1024 * 1024;        // local mode
inline constexpr std::size_t kMaxCredentialTokenBytes = 700;                  // longer tokens are not looked at
inline constexpr std::size_t kMaxCookieHeaderBytes = 8192;                    // longer Cookie headers are not looked at

// ---- runs (ARCHITECTURE §1.2; Python has no cap: these bound memory only)
inline constexpr std::size_t kMaxActiveRuns = 256;
inline constexpr std::size_t kMaxActiveRunsPerOwner = 32;
inline constexpr std::chrono::seconds kSseIdlePing{15};                // publish.py ": ping" while idle
inline constexpr std::size_t kMaxRequestIdBytes = 64;                  // a client-chosen request id longer than this is replaced

// ---- background (ARCHITECTURE §1.3)
inline constexpr std::size_t kBackgroundWorkers = 8;
inline constexpr std::size_t kBackgroundQueue = 256;                   // queued one-shot jobs; more -> "limit"
inline constexpr std::chrono::seconds kDefaultPurgeInterval{86'400};   // ASTRALA_PURGE_INTERVAL default
inline constexpr std::chrono::seconds kParentWatchInterval{2};         // ASTRALA_PARENT_PID poll

// ---- files the core reads
inline constexpr std::size_t kMaxSettingsFileBytes = 16ULL * 1024 * 1024;     // data/config.json
inline constexpr std::size_t kMaxConfigFileBytes = 4ULL * 1024 * 1024;        // astrala.toml
inline constexpr std::size_t kMaxTemplateBytes = 1024ULL * 1024;              // resources/templates/*.html
inline constexpr std::size_t kMaxStaticGzipBytes = 8ULL * 1024 * 1024;        // static files compressed in memory above 1 KiB
inline constexpr std::size_t kGzipMinimumBytes = 1024;                        // GZipMiddleware(minimum_size=1024)

}   // namespace astrala::app

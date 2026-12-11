// Limits of the HTTP/1.1 server. Every number a hostile client could push on has a named default here; the server
// takes a `Limits` value so the application can change them (ServerOptions::limits).
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace astrala::http {

inline constexpr std::size_t kMaxLineBytes = 8 * 1024;              // request line, one header line, one chunk-size line
inline constexpr std::size_t kMaxHeaderCount = 100;                 // header fields per request (and per trailer block)
inline constexpr std::size_t kMaxHeaderBytes = 64 * 1024;           // request line + all headers + final CRLF
inline constexpr std::size_t kMaxMethodBytes = 20;
inline constexpr std::size_t kMaxQueryParams = 256;
inline constexpr std::size_t kMaxPathSegments = 128;
inline constexpr std::uint64_t kDefaultBodyLimit = 16ull * 1024 * 1024;   // per route; routes may raise it
inline constexpr std::size_t kMaxDrainBytes = 64 * 1024;           // unread body we still read to keep a connection
inline constexpr std::size_t kMaxTrailerBytes = 8 * 1024;           // chunked trailers (ignored)
inline constexpr std::size_t kMaxLeadingEmptyLines = 4;             // CRLFs tolerated before a request line
inline constexpr std::size_t kMaxCookies = 100;                     // cookie pairs parsed from Cookie headers
inline constexpr std::size_t kDefaultMaxConnections = 512;
inline constexpr std::size_t kMaxRequestsPerConnection = 10000;
inline constexpr std::chrono::milliseconds kBodyRateGrace{10'000};   // before a route's minimum upload rate applies

struct Limits {
    std::size_t max_line_bytes = kMaxLineBytes;
    std::size_t max_header_count = kMaxHeaderCount;
    std::size_t max_header_bytes = kMaxHeaderBytes;
    std::size_t max_query_params = kMaxQueryParams;
    std::uint64_t default_body_limit = kDefaultBodyLimit;
    std::size_t max_drain_bytes = kMaxDrainBytes;
    std::size_t max_requests_per_connection = kMaxRequestsPerConnection;
};

struct Timeouts {
    std::chrono::milliseconds header{10'000};   // whole request head, from its first byte (slow-loris bound)
    std::chrono::milliseconds idle{5'000};      // keep-alive wait for the next request (uvicorn timeout_keep_alive=5)
    std::chrono::milliseconds read{30'000};     // longest wait for more body bytes
    std::chrono::milliseconds write{30'000};    // longest wait for the client to accept more response bytes
};

}   // namespace astrala::http

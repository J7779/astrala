// Outbound HTTP(S) over libcurl (macOS SDK), always through the guard: every hop is planned by plan_hop, the
// connection is pinned to a checked address (CURLOPT_CONNECT_TO with an IP literal, verified again in the socket-open
// callback), redirects are followed here (never by libcurl), TLS verification is always on.
//
//   Client client(Policy::public_only());
//   auto r = client.fetch({.url = "https://example.com/"}, Limits{});              // buffered, size capped
//   client.stream(req, limits, {.on_head = ..., .on_data = ...}, stop_token);      // chunks as they arrive
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/netclient/guard.hpp"

namespace astrala::netclient {

inline constexpr std::size_t kDefaultMaxBody = 2 * 1024 * 1024;        // netguard.DEFAULT_MAX_BYTES
inline constexpr std::size_t kDefaultMaxHeaderBytes = 64 * 1024;       // all response header lines of one response
inline constexpr std::size_t kMaxHeaderCount = 256;                    // response header lines of one response
inline constexpr std::size_t kMaxRequestHeaderBytes = 64 * 1024;       // all request headers together
inline constexpr int kDefaultMaxRedirects = 5;                         // netguard.safe_fetch
inline constexpr int kMaxRedirectsCeiling = 20;
inline constexpr std::string_view kDefaultUserAgent = "Astrala/3 (+web fetch)";   // netguard.USER_AGENT

struct Header {
    std::string name;    // responses: lower case
    std::string value;
};

struct Request {
    std::string method = "GET";
    std::string url;
    std::vector<Header> headers;   // names are tokens, values without CR/LF/NUL (else error "invalid")
    std::string body;              // sent as is (with Content-Length)
    // Upload from a reader instead of `body`: returns the bytes written into the span (0 = end) or an error.
    std::function<Result<std::size_t>(std::span<char>)> body_reader;
    std::optional<std::uint64_t> body_size;   // with body_reader: known length (else chunked)
};

struct Stall {
    std::size_t min_bytes = 0;                      // 0 = no stall detection
    std::chrono::milliseconds window{30'000};       // abort when fewer than min_bytes arrive in any such window
};

struct Limits {
    std::size_t max_body = kDefaultMaxBody;         // buffered fetch only
    bool truncate_oversize = true;                  // false: error "limit" "The response is too large."
    std::size_t max_header_bytes = kDefaultMaxHeaderBytes;
    int max_redirects = kDefaultMaxRedirects;       // 0 = redirects are an error
    bool follow_redirects = true;                   // false: a 3xx answer is returned as the response
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds total_timeout{15'000};   // whole operation incl. redirects; 0 = none
    Stall stall;
};

struct ResponseHead {
    std::string url;          // final URL (after redirects)
    int status = 0;
    std::vector<Header> headers;
    std::string peer;         // the address the connection reached
    // All values of this header joined with ", " (case-insensitive name), or nullopt.
    [[nodiscard]] std::optional<std::string> header(std::string_view name) const;
};

struct Response : ResponseHead {
    std::string body;
    bool truncated = false;   // the body was cut at Limits::max_body (also header x-astrala-truncated: 1)
};

struct StreamHandlers {
    // Called once for the final (non-redirect) response before any data; return false to stop (no error).
    std::function<bool(const ResponseHead&)> on_head;
    // Called per received chunk of the final response body; return false to stop (no error).
    std::function<bool(std::span<const char>)> on_data;
};

// Endpoint the test seam connects to instead of a checked address.
struct Endpoint {
    IpAddress ip;
    std::uint16_t port = 0;
};

// TEST SEAM (tests only; production code never sets it). Everything else stays in force.
struct TestSeam {
    // Maps the checked, pinned address and port to the endpoint actually connected to. Only loopback endpoints
    // are accepted (anything else is refused with error "blocked"); return nullopt to connect normally.
    std::function<std::optional<Endpoint>(const IpAddress&, std::uint16_t)> connect_override;
    // Additional trust anchor file (PEM) for https tests against a loopback server; verification stays on.
    std::string ca_file;
};

struct ClientOptions {
    std::string user_agent = std::string(kDefaultUserAgent);
    std::shared_ptr<Resolver> resolver;   // nullptr = system_resolver()
    TestSeam test;
};

// libcurl's version, TLS backend and whether HTTP/2 is available (for status reports and tests).
struct CurlInfo {
    std::string version, ssl_backend;
    bool http2 = false;
};
[[nodiscard]] CurlInfo curl_info();

class Client {
public:
    explicit Client(Policy policy, ClientOptions options = {});

    // GET/HEAD/POST/... with a buffered, capped body (netguard.safe_fetch / open_fetch). Errors: "blocked",
    // "invalid", "timeout", "stalled", "cancelled", "limit", "io".
    [[nodiscard]] Result<Response> fetch(const Request& request, const Limits& limits, std::stop_token stop = {}) const;

    // Same, but the final response body goes to `handlers` as it arrives (Limits::max_body does not apply).
    // The returned head is the final response's.
    [[nodiscard]] Result<ResponseHead> stream(const Request& request, const Limits& limits, const StreamHandlers& handlers,
                                              std::stop_token stop = {}) const;

    [[nodiscard]] const Policy& policy() const noexcept { return policy_; }

private:
    Policy policy_;
    ClientOptions options_;
};

}   // namespace astrala::netclient

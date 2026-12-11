// Plain-HTTP port that only redirects to HTTPS (server mode with built-in TLS). Port of astrala/tlsredirect.py.
//
// Every request, any method, gets `308 Permanent Redirect` to the same path on the HTTPS address, with exactly the
// headers Content-Length: 0, Connection: close, Cache-Control: no-store, X-Content-Type-Options: nosniff, Location.
// No cookie is read or set, nothing of the application is reachable. Target: the https `public_url` origin, else the
// Host header when it is a plain DNS name or a bracketed IPv6 literal (with the HTTPS port unless 443); no safe
// target, or a malformed / oversized / slow request head → 400. Above kMaxConnections concurrent connections → 503.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::tls {

inline constexpr std::size_t kRedirectMaxHeadBytes = 8192;                     // MAX_HEAD_BYTES
inline constexpr std::chrono::milliseconds kRedirectReadTimeout{5'000};       // READ_TIMEOUT_S
inline constexpr std::size_t kRedirectMaxConnections = 200;                   // MAX_CONNECTIONS
inline constexpr std::size_t kRedirectMaxPath = 2048;                         // longer targets go to "/"
inline constexpr std::size_t kRedirectMaxHostName = 253;

// `https://host[:port]` to redirect to, or nullopt when no safe target is known (tlsredirect.https_base).
[[nodiscard]] std::optional<std::string> https_base(std::string_view public_url, std::string_view host_header,
                                                    std::uint16_t https_port);

// The redirect target for a request target: base + path when the path is a plain absolute path of printable ASCII
// (no "//" start, no backslash, at most kRedirectMaxPath), base + "/" otherwise (tlsredirect.location_for).
[[nodiscard]] std::string location_for(std::string_view target, std::string_view base);

// The full response for one request head (bytes up to and including the blank line): the 308, or the 400.
[[nodiscard]] std::string redirect_response(std::string_view head, std::string_view public_url, std::uint16_t https_port);

struct RedirectOptions {
    std::string host = "127.0.0.1";   // numeric IPv4 or IPv6 address
    std::uint16_t port = 0;           // 0 = let the system pick
    std::string public_url;           // server.public_url (only an https one is used)
    std::uint16_t https_port = 443;   // the HTTPS listener's port
};

class RedirectListener {
public:
    // Binds, listens and starts the accept thread. Errors: "invalid" (host not numeric), "io" (bind/listen failed).
    [[nodiscard]] static Result<std::unique_ptr<RedirectListener>> start(RedirectOptions options);
    RedirectListener(const RedirectListener&) = delete;
    RedirectListener& operator=(const RedirectListener&) = delete;
    // stop().
    ~RedirectListener();
    // The bound port.
    [[nodiscard]] std::uint16_t port() const noexcept;
    // Stops accepting, wakes every connection thread (each ends within ~100 ms) and joins them all. Idempotent.
    void stop() noexcept;

    struct Impl;
    explicit RedirectListener(std::unique_ptr<Impl> impl) noexcept;   // internal: use start()

private:
    std::unique_ptr<Impl> impl_;
};

}   // namespace astrala::tls

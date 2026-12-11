// WebSocket opening handshake (RFC 6455 section 4): validating an upgrade request on the server side (with an Origin
// check that refuses cross-origin requests by default), building a client request for a ws:// / wss:// URL and
// verifying the server's response. No extensions are ever offered or accepted.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::ws {

inline constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
inline constexpr std::size_t kKeyBytes = 16;              // Sec-WebSocket-Key decodes to 16 bytes
inline constexpr std::size_t kKeyBase64Length = 24;
inline constexpr std::size_t kMaxResponseHead = 16 * 1024;   // client: bytes of the server's 101 response head
inline constexpr std::size_t kMaxResponseHeaders = 64;
inline constexpr std::size_t kMaxSubprotocols = 16;

struct Header {
    std::string name;
    std::string value;
};

// base64 (RFC 4648, standard alphabet, padded).
[[nodiscard]] std::string base64_encode(std::span<const std::byte> data);
// Strict base64 decode: standard alphabet, padding required, no whitespace; fails ("invalid") otherwise.
[[nodiscard]] Result<std::vector<std::byte>> base64_decode(std::string_view text);

// Sec-WebSocket-Accept for a Sec-WebSocket-Key: base64(SHA-1(key + GUID)).
[[nodiscard]] std::string compute_accept(std::string_view key);

// ---------------------------------------------------------------- server side

struct ServerPolicy {
    // Origins allowed in addition to the same origin, compared case-insensitively as "scheme://host[:port]".
    std::vector<std::string> allowed_origins;
    // An Origin whose host[:port] equals the Host header is allowed (same origin).
    bool allow_same_origin = true;
    // A request without an Origin header (not from a browser) is allowed.
    bool allow_missing_origin = true;
    // If set, replaces the checks above: called with the Origin value ("" when absent) and the Host header.
    std::function<bool(std::string_view origin, std::string_view host)> origin_check;
    // Subprotocols the server speaks, most preferred first. Empty: none is selected.
    std::vector<std::string> subprotocols;
};

struct Accepted {
    std::string accept;                 // Sec-WebSocket-Accept value
    std::string subprotocol;            // selected subprotocol, "" if none
    std::vector<Header> response_headers;   // Upgrade, Connection, Sec-WebSocket-Accept[, Sec-WebSocket-Protocol]
    std::string response;               // the complete "HTTP/1.1 101 Switching Protocols" head, ready to write
};

// Validates an upgrade request (method, Host, Upgrade, Connection, Sec-WebSocket-Version 13, a key that decodes to
// 16 bytes, Origin per policy) and selects a subprotocol. Errors carry the HTTP status to answer with: 405 wrong
// method, 400 malformed, 426 wrong version (answer with refusal_response, which adds Sec-WebSocket-Version: 13),
// 403 origin refused.
[[nodiscard]] Result<Accepted> accept_upgrade(std::string_view method, std::span<const Header> headers,
                                              const ServerPolicy& policy);

// An HTTP response head refusing an upgrade for the error returned by accept_upgrade (Content-Length: 0,
// Connection: close; Sec-WebSocket-Version: 13 for 426).
[[nodiscard]] std::string refusal_response(const Error& error);

// ---------------------------------------------------------------- client side

struct Url {
    bool secure = false;           // wss
    std::string host;              // without brackets for IPv6 literals
    std::uint16_t port = 80;
    std::string target;            // path and query, at least "/"
    std::string host_header;       // Host header value: host[:port] (port omitted when default), IPv6 in brackets
};

// Parses ws:// and wss:// URLs. Refused ("invalid"): other schemes, user info, fragments, empty host, bad ports,
// control characters or spaces.
[[nodiscard]] Result<Url> parse_url(std::string_view url);

struct ClientHandshake {
    std::string request;           // the complete GET request head
    std::string key;               // Sec-WebSocket-Key sent
    std::vector<std::string> offered_subprotocols;
};

// Builds the request for url with a fresh random key. extra_headers (e.g. Origin, Authorization) must not contain
// CR/LF/NUL and must not set Host, Upgrade, Connection or Sec-WebSocket-*; fails ("invalid") otherwise.
[[nodiscard]] Result<ClientHandshake> build_client_request(const Url& url, std::span<const Header> extra_headers,
                                                           std::span<const std::string> subprotocols = {});

struct ResponseHead {
    int status = 0;
    std::vector<Header> headers;
};

// Parses an HTTP/1.1 response head (status line + headers, ending at the empty line, which must be included).
[[nodiscard]] Result<ResponseHead> parse_response_head(std::string_view head);

// Checks the server's response: 101, Upgrade websocket, Connection upgrade, the accept value for our key, no
// extensions, and a subprotocol only if it is one we offered. Returns the selected subprotocol ("" if none).
[[nodiscard]] Result<std::string> verify_response(const ResponseHead& response, const ClientHandshake& handshake);

// Case-insensitive lookup of the first header named `name`; nullptr if absent.
[[nodiscard]] const Header* find_header(std::span<const Header> headers, std::string_view name) noexcept;

}   // namespace astrala::ws

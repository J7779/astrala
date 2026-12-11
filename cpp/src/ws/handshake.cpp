// WebSocket opening handshake, RFC 6455 section 4 (implemented from the RFC text); base64 from RFC 4648.
// Python reference: none serves WebSockets. Behaviour to keep from the Python app: astrala/lanserve.py refuses every
// upgrade on the LAN listener (that check belongs to the HTTP server / lanserve port, not here).
#include "astrala/ws/handshake.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#else
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/hash.hpp"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <format>
#include <optional>

#include "astrala/ws/frame.hpp"
#include "random.hpp"

namespace astrala::ws {

namespace {

constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

[[nodiscard]] char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) { return lower(x) == lower(y); });
}

[[nodiscard]] std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

[[nodiscard]] std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// Every comma-separated token of every header named `name`.
[[nodiscard]] std::vector<std::string_view> tokens(std::span<const Header> headers, std::string_view name) {
    std::vector<std::string_view> out;
    for (const auto& h : headers) {
        if (!iequals(h.name, name)) continue;
        std::string_view rest = h.value;
        while (true) {
            const auto comma = rest.find(',');
            const auto tok = trim(rest.substr(0, comma));
            if (!tok.empty()) out.push_back(tok);
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    return out;
}

[[nodiscard]] bool has_token(std::span<const Header> headers, std::string_view name, std::string_view token) {
    return std::ranges::any_of(tokens(headers, name), [&](std::string_view t) { return iequals(t, token); });
}

[[nodiscard]] std::size_t count_headers(std::span<const Header> headers, std::string_view name) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(headers, [&](const Header& h) { return iequals(h.name, name); }));
}

[[nodiscard]] bool token_char(char c) noexcept {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    return std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

[[nodiscard]] bool valid_token(std::string_view s) noexcept { return !s.empty() && std::ranges::all_of(s, token_char); }

[[nodiscard]] bool valid_header_value(std::string_view s) noexcept {
    return std::ranges::none_of(s, [](char c) { return c == '\r' || c == '\n' || c == '\0'; });
}

// "host[:port]" with the default port of `scheme` added when absent, lower-cased.
[[nodiscard]] std::string with_port(std::string_view authority, std::string_view scheme) {
    std::string a = to_lower(authority);
    const auto close = a.rfind(']');
    const auto colon = a.rfind(':');
    const bool has_port = colon != std::string::npos && (close == std::string::npos || colon > close);
    if (!has_port) a += (scheme == "https" || scheme == "wss") ? ":443" : ":80";
    return a;
}

[[nodiscard]] bool origin_allowed(std::string_view origin, bool present, std::string_view host, const ServerPolicy& p) {
    if (p.origin_check) return p.origin_check(present ? origin : std::string_view(), host);
    if (!present) return p.allow_missing_origin;
    for (const auto& allowed : p.allowed_origins) {
        if (iequals(trim(allowed), origin)) return true;
    }
    if (!p.allow_same_origin) return false;
    const auto sep = origin.find("://");
    if (sep == std::string_view::npos || sep == 0) return false;
    const auto scheme = to_lower(origin.substr(0, sep));
    if (scheme != "http" && scheme != "https") return false;
    const auto authority = origin.substr(sep + 3);
    if (authority.empty() || authority.find_first_of("/?#@ ") != std::string_view::npos || host.empty()) return false;
    return with_port(authority, scheme) == with_port(host, scheme);
}

}   // namespace

// ---------------------------------------------------------------- base64 / accept

std::string base64_encode(std::span<const std::byte> data) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= data.size(); i += 3) {
        const std::uint32_t v = (std::to_integer<std::uint32_t>(data[i]) << 16) |
                                (std::to_integer<std::uint32_t>(data[i + 1]) << 8) | std::to_integer<std::uint32_t>(data[i + 2]);
        for (int s = 18; s >= 0; s -= 6) out.push_back(kAlphabet[(v >> s) & 0x3Fu]);
    }
    const std::size_t rest = data.size() - i;
    if (rest == 1) {
        const std::uint32_t v = std::to_integer<std::uint32_t>(data[i]) << 16;
        out.push_back(kAlphabet[(v >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12) & 0x3Fu]);
        out += "==";
    } else if (rest == 2) {
        const std::uint32_t v = (std::to_integer<std::uint32_t>(data[i]) << 16) | (std::to_integer<std::uint32_t>(data[i + 1]) << 8);
        out.push_back(kAlphabet[(v >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 6) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

Result<std::vector<std::byte>> base64_decode(std::string_view text) {
    if (text.size() % 4 != 0) return fail("invalid", "base64 length is not a multiple of 4");
    std::vector<std::byte> out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        std::uint32_t v = 0;
        std::size_t pad = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const char c = text[i + j];
            std::uint32_t d = 0;
            if (c == '=') {
                if (i + 4 != text.size() || j < 2) return fail("invalid", "misplaced base64 padding");
                ++pad;
            } else {
                if (pad != 0) return fail("invalid", "misplaced base64 padding");
                const auto at = kAlphabet.find(c);
                if (at == std::string_view::npos) return fail("invalid", "not a base64 character");
                d = static_cast<std::uint32_t>(at);
            }
            v = (v << 6) | d;
        }
        out.push_back(std::byte{static_cast<std::uint8_t>((v >> 16) & 0xFFu)});
        if (pad < 2) out.push_back(std::byte{static_cast<std::uint8_t>((v >> 8) & 0xFFu)});
        if (pad < 1) out.push_back(std::byte{static_cast<std::uint8_t>(v & 0xFFu)});
        // non-canonical encodings (unused bits set) are refused
        if ((pad == 1 && (v & 0xFFu) != 0) || (pad == 2 && (v & 0xFFFFu) != 0)) return fail("invalid", "non-canonical base64");
    }
    return out;
}

std::string compute_accept(std::string_view key) {
    std::string input(key);
    input += kGuid;
#if ASTRALA_MACOS
    std::array<unsigned char, CC_SHA1_DIGEST_LENGTH> digest{};
    // CC_LONG is 32 bits; keys are short (checked by callers), and the input is bounded here anyway.
    const auto len = std::in_range<CC_LONG>(input.size()) ? static_cast<CC_LONG>(input.size()) : CC_LONG{0};
    CC_SHA1(input.data(), len, digest.data());
    return base64_encode(std::as_bytes(std::span(digest)));
#else
    return base64_encode(crypto::sha1(input));
#endif
}

const Header* find_header(std::span<const Header> headers, std::string_view name) noexcept {
    for (const auto& h : headers)
        if (iequals(h.name, name)) return &h;
    return nullptr;
}

// ---------------------------------------------------------------- server

Result<Accepted> accept_upgrade(std::string_view method, std::span<const Header> headers, const ServerPolicy& policy) {
    if (method != "GET") return fail("invalid", "WebSocket upgrade requires GET", 405);
    if (count_headers(headers, "host") != 1) return fail("invalid", "exactly one Host header required", 400);
    if (!has_token(headers, "upgrade", "websocket")) return fail("invalid", "Upgrade: websocket required", 400);
    if (!has_token(headers, "connection", "upgrade")) return fail("invalid", "Connection: Upgrade required", 400);
    const auto versions = tokens(headers, "sec-websocket-version");
    if (versions.size() != 1 || versions.front() != "13") return fail("invalid", "Sec-WebSocket-Version 13 required", 426);
    if (count_headers(headers, "sec-websocket-key") != 1) return fail("invalid", "exactly one Sec-WebSocket-Key required", 400);
    const auto key = trim(find_header(headers, "sec-websocket-key")->value);
    if (key.size() != kKeyBase64Length) return fail("invalid", "Sec-WebSocket-Key has the wrong length", 400);
    auto raw = base64_decode(key);
    if (!raw || raw->size() != kKeyBytes) return fail("invalid", "Sec-WebSocket-Key is not 16 bytes of base64", 400);

    const auto origins = count_headers(headers, "origin");
    if (origins > 1) return fail("forbidden", "more than one Origin header", 403);
    const Header* origin = find_header(headers, "origin");
    const auto host = trim(find_header(headers, "host")->value);
    if (!origin_allowed(origin ? trim(origin->value) : std::string_view(), origin != nullptr, host, policy))
        return fail("forbidden", "origin not allowed", 403);

    Accepted out;
    out.accept = compute_accept(key);
    const auto offered = tokens(headers, "sec-websocket-protocol");
    for (const auto& mine : policy.subprotocols) {
        if (std::ranges::find(offered, std::string_view(mine)) != offered.end()) {
            out.subprotocol = mine;
            break;
        }
    }
    out.response_headers = {{"Upgrade", "websocket"}, {"Connection", "Upgrade"}, {"Sec-WebSocket-Accept", out.accept}};
    if (!out.subprotocol.empty()) out.response_headers.push_back({"Sec-WebSocket-Protocol", out.subprotocol});
    out.response = "HTTP/1.1 101 Switching Protocols\r\n";
    for (const auto& h : out.response_headers) out.response += std::format("{}: {}\r\n", h.name, h.value);
    out.response += "\r\n";
    return out;
}

std::string refusal_response(const Error& error) {
    int status = error.status == 0 ? 400 : error.status;
    std::string_view reason = "Bad Request";
    switch (status) {
        case 403: reason = "Forbidden"; break;
        case 405: reason = "Method Not Allowed"; break;
        case 426: reason = "Upgrade Required"; break;
        default: status = 400; break;
    }
    std::string out = std::format("HTTP/1.1 {} {}\r\n", status, reason);
    if (status == 426) out += "Sec-WebSocket-Version: 13\r\n";
    if (status == 405) out += "Allow: GET\r\n";
    out += "Content-Length: 0\r\nConnection: close\r\n\r\n";
    return out;
}

// ---------------------------------------------------------------- client

Result<Url> parse_url(std::string_view text) {
    Url url;
    std::string_view rest;
    const auto sep = text.find("://");
    if (sep == std::string_view::npos) return fail("invalid", "not a ws:// or wss:// URL");
    const auto scheme = to_lower(text.substr(0, sep));
    if (scheme == "ws") {
        url.secure = false;
        url.port = 80;
    } else if (scheme == "wss") {
        url.secure = true;
        url.port = 443;
    } else {
        return fail("invalid", "not a ws:// or wss:// URL");
    }
    rest = text.substr(sep + 3);
    if (std::ranges::any_of(rest, [](char c) { return static_cast<unsigned char>(c) <= 0x20 || c == 0x7F || static_cast<unsigned char>(c) >= 0x80; }))
        return fail("invalid", "URL contains spaces, control or non-ASCII characters");
    if (rest.find('#') != std::string_view::npos) return fail("invalid", "fragments are not allowed in WebSocket URLs");
    const auto path_at = rest.find_first_of("/?");
    const auto authority = rest.substr(0, path_at);
    url.target = path_at == std::string_view::npos ? "/" : std::string(rest.substr(path_at));
    if (url.target.front() == '?') url.target.insert(0, "/");
    if (authority.find('@') != std::string_view::npos) return fail("invalid", "user info is not allowed");
    std::string_view host = authority;
    std::optional<std::string_view> port;
    if (!authority.empty() && authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return fail("invalid", "unterminated IPv6 literal");
        host = authority.substr(1, close - 1);
        const auto after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != ':') return fail("invalid", "bad authority");
            port = after.substr(1);
        }
        if (host.empty() || host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string_view::npos)
            return fail("invalid", "bad IPv6 literal");
    } else {
        const auto colon = authority.find(':');
        if (colon != std::string_view::npos) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
        }
        if (host.empty() || !std::ranges::all_of(host, [](char c) { return token_char(c) && c != '%'; }))
            return fail("invalid", "bad host");
    }
    if (port) {
        const std::string_view digits = *port;
        unsigned value = 0;
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (digits.empty() || ec != std::errc() || end != digits.data() + digits.size() || value == 0 || value > 65535)
            return fail("invalid", "bad port");
        url.port = static_cast<std::uint16_t>(value);
    }
    url.host = to_lower(host);
    const bool v6 = url.host.find(':') != std::string::npos;
    url.host_header = v6 ? std::format("[{}]", url.host) : url.host;
    if (url.port != (url.secure ? 443 : 80)) url.host_header += std::format(":{}", url.port);
    return url;
}

Result<ClientHandshake> build_client_request(const Url& url, std::span<const Header> extra_headers,
                                             std::span<const std::string> subprotocols) {
    static constexpr std::array<std::string_view, 6> kReserved = {"host", "upgrade", "connection", "sec-websocket-key",
                                                                  "sec-websocket-version", "sec-websocket-accept"};
    if (subprotocols.size() > kMaxSubprotocols) return fail("invalid", "too many subprotocols");
    ClientHandshake hs;
    std::array<std::byte, kKeyBytes> nonce{};
    random_bytes(nonce);
    hs.key = base64_encode(nonce);
    hs.request = std::format("GET {} HTTP/1.1\r\nHost: {}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                             "Sec-WebSocket-Key: {}\r\nSec-WebSocket-Version: 13\r\n",
                             url.target, url.host_header, hs.key);
    if (!subprotocols.empty()) {
        std::string list;
        for (const auto& p : subprotocols) {
            if (!valid_token(p)) return fail("invalid", "subprotocol is not a token");
            if (!list.empty()) list += ", ";
            list += p;
            hs.offered_subprotocols.push_back(p);
        }
        hs.request += std::format("Sec-WebSocket-Protocol: {}\r\n", list);
    }
    for (const auto& h : extra_headers) {
        if (!valid_token(h.name) || !valid_header_value(h.value)) return fail("invalid", "header contains invalid characters");
        const auto name = to_lower(h.name);
        if (std::ranges::find(kReserved, std::string_view(name)) != kReserved.end() || name.starts_with("sec-websocket-"))
            return fail("invalid", "header is set by the WebSocket handshake");
        hs.request += std::format("{}: {}\r\n", h.name, h.value);
    }
    hs.request += "\r\n";
    return hs;
}

Result<ResponseHead> parse_response_head(std::string_view head) {
    if (head.size() > kMaxResponseHead) return fail("limit", "response head too large");
    if (!head.ends_with("\r\n\r\n")) return fail("parse", "response head not terminated");
    ResponseHead out;
    std::string_view rest = head.substr(0, head.size() - 2);
    auto line_end = rest.find("\r\n");
    const auto status_line = rest.substr(0, line_end);
    rest.remove_prefix(line_end + 2);
    // "HTTP/1.1 101 Switching Protocols"
    if (!status_line.starts_with("HTTP/1.1 ") || status_line.size() < 12 || (status_line.size() > 12 && status_line[12] != ' '))
        return fail("parse", "bad status line");
    const auto code = status_line.substr(9, 3);
    if (!std::ranges::all_of(code, [](char c) { return c >= '0' && c <= '9'; })) return fail("parse", "bad status code");
    out.status = (code[0] - '0') * 100 + (code[1] - '0') * 10 + (code[2] - '0');
    while (!rest.empty()) {
        line_end = rest.find("\r\n");
        if (line_end == std::string_view::npos) return fail("parse", "bad header line");
        const auto line = rest.substr(0, line_end);
        rest.remove_prefix(line_end + 2);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || !valid_token(line.substr(0, colon))) return fail("parse", "bad header line");
        const auto value = trim(line.substr(colon + 1));
        if (!valid_header_value(value)) return fail("parse", "bad header value");
        if (out.headers.size() >= kMaxResponseHeaders) return fail("limit", "too many response headers");
        out.headers.push_back({std::string(line.substr(0, colon)), std::string(value)});
    }
    return out;
}

Result<std::string> verify_response(const ResponseHead& response, const ClientHandshake& hs) {
    if (response.status != 101) return fail("refused", std::format("server answered {} instead of 101", response.status));
    if (!has_token(response.headers, "upgrade", "websocket")) return fail("protocol", "response lacks Upgrade: websocket");
    if (!has_token(response.headers, "connection", "upgrade")) return fail("protocol", "response lacks Connection: Upgrade");
    if (count_headers(response.headers, "sec-websocket-accept") != 1 ||
        trim(find_header(response.headers, "sec-websocket-accept")->value) != compute_accept(hs.key))
        return fail("protocol", "Sec-WebSocket-Accept does not match");
    if (find_header(response.headers, "sec-websocket-extensions") != nullptr)
        return fail("protocol", "server selected an extension that was not offered");
    const auto selected = tokens(response.headers, "sec-websocket-protocol");
    if (selected.empty()) return std::string();
    if (selected.size() != 1 || std::ranges::find(hs.offered_subprotocols, selected.front()) == hs.offered_subprotocols.end())
        return fail("protocol", "server selected a subprotocol that was not offered");
    return std::string(selected.front());
}

}   // namespace astrala::ws

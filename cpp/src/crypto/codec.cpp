// Strict base64 / base64url / hex / base32 for the crypto formats.
// Python reference: base64.b64encode/b64decode(validate=True) (astrala/auth/passwords.py, astrala/appupdate.py),
// urlsafe_b64encode().rstrip("=") (astrala/publish.py, astrala/auth/oidc.py, secrets.token_urlsafe),
// b32encode/b32decode (astrala/auth/totp.py).
#include "astrala/crypto/codec.hpp"

#include <array>
#include <cstdint>

namespace astrala::crypto::codec {
namespace {

constexpr std::string_view kStd = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view kUrl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view kB32 = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
constexpr std::string_view kHex = "0123456789abcdef";

std::string encode64(ByteView data, std::string_view alphabet, bool pad) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= data.size(); i += 3) {
        const std::uint32_t v = (std::to_integer<std::uint32_t>(data[i]) << 16) |
                                (std::to_integer<std::uint32_t>(data[i + 1]) << 8) | std::to_integer<std::uint32_t>(data[i + 2]);
        out.push_back(alphabet[(v >> 18) & 63]);
        out.push_back(alphabet[(v >> 12) & 63]);
        out.push_back(alphabet[(v >> 6) & 63]);
        out.push_back(alphabet[v & 63]);
    }
    const std::size_t rest = data.size() - i;
    if (rest == 1) {
        const std::uint32_t v = std::to_integer<std::uint32_t>(data[i]) << 16;
        out.push_back(alphabet[(v >> 18) & 63]);
        out.push_back(alphabet[(v >> 12) & 63]);
        if (pad) out.append("==");
    } else if (rest == 2) {
        const std::uint32_t v = (std::to_integer<std::uint32_t>(data[i]) << 16) | (std::to_integer<std::uint32_t>(data[i + 1]) << 8);
        out.push_back(alphabet[(v >> 18) & 63]);
        out.push_back(alphabet[(v >> 12) & 63]);
        out.push_back(alphabet[(v >> 6) & 63]);
        if (pad) out.push_back('=');
    }
    return out;
}

int value_in(std::string_view alphabet, char c) noexcept {
    const auto pos = alphabet.find(c);
    return pos == std::string_view::npos ? -1 : static_cast<int>(pos);
}

// Decodes unpadded symbols (length mod 4 != 1); trailing bits must be zero.
Result<Bytes> decode64_body(std::string_view body, std::string_view alphabet) {
    if (body.size() % 4 == 1) return fail("parse", "Invalid base64 length.");
    Bytes out;
    out.reserve(body.size() / 4 * 3 + 2);
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : body) {
        const int v = value_in(alphabet, c);
        if (v < 0) return fail("parse", "Invalid base64 character.");
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::byte>((acc >> bits) & 0xFF));
        }
        acc &= (1u << bits) - 1;
    }
    if (acc != 0) return fail("parse", "Non-canonical base64 (trailing bits).");
    return out;
}

}   // namespace

std::string base64_encode(ByteView data) { return encode64(data, kStd, true); }
std::string base64url_encode(ByteView data) { return encode64(data, kUrl, false); }

Result<Bytes> base64_decode(std::string_view text) {
    if (text.size() > kMaxDecodeInput) return fail("limit", "Input too long.");
    if (text.size() % 4 != 0) return fail("parse", "Invalid base64 padding.");
    std::size_t pad = 0;
    while (pad < 2 && pad < text.size() && text[text.size() - 1 - pad] == '=') ++pad;
    const std::string_view body = text.substr(0, text.size() - pad);
    if (pad > 0 && body.size() % 4 != 4 - pad) return fail("parse", "Invalid base64 padding.");
    return decode64_body(body, kStd);
}

Result<Bytes> base64url_decode(std::string_view text) {
    if (text.size() > kMaxDecodeInput) return fail("limit", "Input too long.");
    return decode64_body(text, kUrl);
}

std::string hex_encode(ByteView data) {
    std::string out;
    out.reserve(data.size() * 2);
    for (const std::byte b : data) {
        const auto v = std::to_integer<unsigned>(b);
        out.push_back(kHex[v >> 4]);
        out.push_back(kHex[v & 15]);
    }
    return out;
}

Result<Bytes> hex_decode(std::string_view text) {
    if (text.size() > kMaxDecodeInput) return fail("limit", "Input too long.");
    if (text.size() % 2 != 0) return fail("parse", "Odd-length hex.");
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    Bytes out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = nibble(text[i]);
        const int lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0) return fail("parse", "Invalid hex character.");
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    return out;
}

std::string base32_encode_unpadded(ByteView data) {
    std::string out;
    out.reserve((data.size() * 8 + 4) / 5);
    std::uint32_t acc = 0;
    int bits = 0;
    for (const std::byte b : data) {
        acc = (acc << 8) | std::to_integer<std::uint32_t>(b);
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            out.push_back(kB32[(acc >> bits) & 31]);
        }
        acc &= (1u << bits) - 1;
    }
    if (bits > 0) out.push_back(kB32[(acc << (5 - bits)) & 31]);
    return out;
}

Result<Bytes> base32_decode(std::string_view text) {
    if (text.size() > kMaxDecodeInput) return fail("limit", "Input too long.");
    std::size_t end = text.size();
    while (end > 0 && text[end - 1] == '=') --end;
    const std::string_view body = text.substr(0, end);
    if (end != text.size() && text.size() % 8 != 0) return fail("parse", "Invalid base32 padding.");
    if (end != text.size() && text.size() - end >= 8) return fail("parse", "Invalid base32 padding.");
    const std::size_t rem = body.size() % 8;
    if (rem == 1 || rem == 3 || rem == 6) return fail("parse", "Invalid base32 length.");
    Bytes out;
    out.reserve(body.size() * 5 / 8);
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : body) {
        const int v = value_in(kB32, c);
        if (v < 0) return fail("parse", "Invalid base32 character.");
        acc = (acc << 5) | static_cast<std::uint32_t>(v);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::byte>((acc >> bits) & 0xFF));
        }
        acc &= (1u << bits) - 1;
    }
    return out;
}

}   // namespace astrala::crypto::codec

// HOTP/TOTP. Python reference: astrala/auth/totp.py (same normalisation, window search, URI format);
// tests ported from tests/unit/test_passwords_totp.py.
#include "astrala/crypto/totp.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <utility>

#include "astrala/crypto/codec.hpp"

namespace astrala::crypto {
namespace {

// Python str.split() whitespace, ASCII part.
bool py_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f' || (c >= '\x1c' && c <= '\x1f');
}

// Python urllib.parse.quote(s, safe=...) on UTF-8 bytes.
std::string quote(std::string_view s, std::string_view safe) {
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                                c == '.' || c == '-' || c == '~';
        if (unreserved || safe.find(ch) != std::string_view::npos) {
            out.push_back(ch);
        } else {
            out += std::format("%{:02X}", c);
        }
    }
    return out;
}

std::string replace_colons(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c == ':') c = ' ';
    }
    return out;
}

template <HashAlg A>
std::uint32_t truncate(ByteView key, std::uint64_t counter) noexcept {
    std::array<std::byte, 8> msg{};
    for (std::size_t i = 0; i < 8; ++i) msg[i] = static_cast<std::byte>((counter >> (56 - 8 * i)) & 0xFF);
    Hmac<A> h(key);
    h.update(msg);
    const auto mac = h.finish();
    const std::size_t off = std::to_integer<std::size_t>(mac.back()) & 0x0F;   // <= 15; mac is >= 20 bytes
    return ((std::to_integer<std::uint32_t>(mac[off]) & 0x7F) << 24) | (std::to_integer<std::uint32_t>(mac[off + 1]) << 16) |
           (std::to_integer<std::uint32_t>(mac[off + 2]) << 8) | std::to_integer<std::uint32_t>(mac[off + 3]);
}

}   // namespace

Result<std::string> totp_new_secret(std::size_t nbytes) {
    if (nbytes == 0 || nbytes > 64) return fail("invalid", "TOTP secret size out of range.");
    auto raw = random_secure(nbytes);
    if (!raw) return std::unexpected(raw.error());
    return codec::base32_encode_unpadded(raw->view());
}

Result<SecureBytes> totp_key(std::string_view secret) {
    if (secret.size() > kTotpMaxSecretChars) return fail("invalid", "TOTP secret too long.");
    std::string cleaned;
    for (const char c : secret) {
        if (py_space(c) || c == '-') continue;
        cleaned.push_back(c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c);
    }
    if (cleaned.empty()) return fail("invalid", "empty secret");
    while (cleaned.size() % 8 != 0) cleaned.push_back('=');
    auto key = codec::base32_decode(cleaned);
    secure_wipe(cleaned);
    if (!key) return std::unexpected(key.error());
    SecureBytes out{ByteView(*key)};
    secure_wipe(std::span<std::byte>(*key));
    return out;
}

std::string hotp(ByteView key, std::uint64_t counter, int digits, HashAlg alg) {
    if (digits < 1) digits = 1;
    if (digits > 10) digits = 10;
    std::uint32_t value = 0;
    switch (alg) {
    case HashAlg::sha1: value = truncate<HashAlg::sha1>(key, counter); break;
    case HashAlg::sha256: value = truncate<HashAlg::sha256>(key, counter); break;
    case HashAlg::sha512: value = truncate<HashAlg::sha512>(key, counter); break;
    }
    std::uint64_t mod = 1;
    for (int i = 0; i < digits; ++i) mod *= 10;
    return std::format("{:0{}}", std::uint64_t{value} % mod, digits);
}

Result<std::string> totp_code_at(std::string_view secret, double at, int step, int digits, HashAlg alg) {
    if (step <= 0 || !std::isfinite(at)) return fail("invalid", "Bad TOTP time.");
    const double counter = std::floor(at / step);
    if (counter < 0 || counter > 9.0e15) return fail("invalid", "Bad TOTP time.");
    auto key = totp_key(secret);
    if (!key) return std::unexpected(key.error());
    return hotp(key->view(), static_cast<std::uint64_t>(counter), digits, alg);
}

std::optional<std::int64_t> totp_match_step(std::string_view secret, std::string_view code, int window, double now, int step,
                                            int digits) {
    std::string c;
    for (const char ch : code.substr(0, 64)) {
        if (!py_space(ch) && ch != '-') c.push_back(ch);
    }
    if (code.size() > 64 || std::cmp_not_equal(c.size(), digits)) return std::nullopt;
    for (const char ch : c) {
        if (ch < '0' || ch > '9') return std::nullopt;
    }
    if (window < 0 || window > kTotpMaxWindow || step <= 0 || !std::isfinite(now)) return std::nullopt;
    auto key = totp_key(secret);
    if (!key) return std::nullopt;
    const double cur = std::floor(now / step);
    if (cur < 0 || cur > 9.0e15) return std::nullopt;
    const auto current = static_cast<std::int64_t>(cur);
    std::optional<std::int64_t> found;
    for (int delta = -window; delta <= window; ++delta) {
        const std::int64_t counter = current + delta;
        if (counter < 0) continue;
        const std::string candidate = hotp(key->view(), static_cast<std::uint64_t>(counter), digits);
        if (constant_time_equal(candidate, c) && !found) found = counter;
    }
    return found;
}

bool totp_verify(std::string_view secret, std::string_view code, int window, double now) {
    return totp_match_step(secret, code, window, now).has_value();
}

bool totp_verify_now(std::string_view secret, std::string_view code, int window) {
    const auto now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    return totp_verify(secret, code, window, now);
}

std::string totp_uri(std::string_view secret, std::string_view account, std::string_view issuer) {
    const std::string iss = replace_colons(issuer.empty() ? std::string_view("Astrala") : issuer);
    const std::string label = quote(iss, "") + ":" + quote(replace_colons(account), "@");
    return std::format("otpauth://totp/{}?secret={}&issuer={}&algorithm=SHA1&digits={}&period={}", label, quote(secret, ""),
                       quote(iss, ""), kTotpDigits, kTotpStep);
}

}   // namespace astrala::crypto

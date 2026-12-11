// Byte helpers of the licensing library. No Python counterpart (Python uses base64/hashlib; note that Python's
// base64.urlsafe_b64decode is lenient, which is why licensing/reference_verify.py re-encodes and compares).
#define __STDC_WANT_LIB_EXT1__ 1
#include "astrala/license/codec.hpp"

#include "platform.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#else
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cstdio>
#include <cstdlib>
#endif

#include <algorithm>
#include <climits>
#include <cstring>
#include <string.h>
#include <utility>

namespace astrala::license {
namespace {

constexpr std::string_view kUrlAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view kStdAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view kHex = "0123456789abcdef";

int b64_value(char c, std::string_view alphabet) noexcept {
    const auto pos = alphabet.find(c);
    return pos == std::string_view::npos ? -1 : static_cast<int>(pos);
}

std::string b64_encode(ByteView data, std::string_view alphabet, bool pad) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= data.size(); i += 3) {
        const std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8) | data[i + 2];
        out.push_back(alphabet[(v >> 18) & 63]);
        out.push_back(alphabet[(v >> 12) & 63]);
        out.push_back(alphabet[(v >> 6) & 63]);
        out.push_back(alphabet[v & 63]);
    }
    const std::size_t rest = data.size() - i;
    if (rest == 1) {
        const std::uint32_t v = std::uint32_t{data[i]} << 16;
        out.push_back(alphabet[(v >> 18) & 63]);
        out.push_back(alphabet[(v >> 12) & 63]);
        if (pad) out.append("==");
    } else if (rest == 2) {
        const std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8);
        out.push_back(alphabet[(v >> 18) & 63]);
        out.push_back(alphabet[(v >> 12) & 63]);
        out.push_back(alphabet[(v >> 6) & 63]);
        if (pad) out.push_back('=');
    }
    return out;
}

// Decodes unpadded text strictly.
std::optional<Bytes> b64_decode_unpadded(std::string_view text, std::string_view alphabet, std::size_t max_out) {
    const std::size_t rem = text.size() % 4;
    if (rem == 1) return std::nullopt;
    const std::size_t out_size = text.size() / 4 * 3 + (rem == 0 ? 0 : rem - 1);
    if (out_size > max_out) return std::nullopt;
    Bytes out;
    out.reserve(out_size);
    std::uint32_t acc = 0;
    std::size_t bits = 0;
    for (const char c : text) {
        const int v = b64_value(c, alphabet);
        if (v < 0) return std::nullopt;
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFFU));
        }
    }
    // Unused low bits of the last character must be zero (one encoding per byte string).
    if (bits > 0 && (acc & ((1U << bits) - 1U)) != 0) return std::nullopt;
    return out;
}

}   // namespace

ByteView as_bytes(std::string_view text) noexcept {
    // C API boundary of the standard library: characters and bytes have the same size and alignment.
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

std::string_view as_chars(ByteView bytes) noexcept {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::string base64url_encode(ByteView data) { return b64_encode(data, kUrlAlphabet, false); }

std::optional<Bytes> base64url_decode(std::string_view text, std::size_t max_out) {
    return b64_decode_unpadded(text, kUrlAlphabet, max_out);
}

std::string base64_encode(ByteView data) { return b64_encode(data, kStdAlphabet, true); }

std::optional<Bytes> base64_decode(std::string_view text, std::size_t max_out) {
    if (text.size() % 4 != 0) return std::nullopt;
    std::size_t pad = 0;
    if (!text.empty() && text.back() == '=') ++pad;
    if (text.size() >= 2 && text[text.size() - 2] == '=') ++pad;
    if (pad == 1 && text.back() != '=') return std::nullopt;
    return b64_decode_unpadded(text.substr(0, text.size() - pad), kStdAlphabet, max_out);
}

std::string hex_lower(ByteView data) {
    std::string out;
    out.reserve(data.size() * 2);
    for (const std::uint8_t b : data) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 15U]);
    }
    return out;
}

std::optional<Bytes> hex_decode(std::string_view text, std::size_t max_out) {
    if (text.size() % 2 != 0 || text.size() / 2 > max_out) return std::nullopt;
    const auto nibble = [](char c) -> int {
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
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

bool is_lower_hex(std::string_view text, std::size_t length) noexcept {
    return text.size() == length &&
           std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

#if !ASTRALA_MACOS
namespace {
// OpenSSL can fail here only when it cannot allocate; a wrong digest must never be returned, so that aborts.
[[noreturn]] void openssl_died(const char* what) noexcept {
    std::fprintf(stderr, "astrala license: OpenSSL %s failed\n", what);
    std::abort();
}
const std::uint8_t kEmpty = 0;   // OpenSSL one-shot calls want non-null pointers even for empty inputs
}   // namespace
#endif

Digest sha256(ByteView data) noexcept {
#if !ASTRALA_MACOS
    Digest digest{};
    unsigned int len = 0;
    if (EVP_Digest(data.empty() ? &kEmpty : data.data(), data.size(), digest.data(), &len, EVP_sha256(), nullptr) != 1 ||
        len != digest.size())
        openssl_died("SHA-256");
    return digest;
#else
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    std::size_t done = 0;
    while (done < data.size()) {
        const std::size_t chunk = std::min<std::size_t>(data.size() - done, std::size_t{1} << 30);
        CC_SHA256_Update(&ctx, data.subspan(done).data(), static_cast<CC_LONG>(chunk));
        done += chunk;
    }
    Digest out{};
    CC_SHA256_Final(out.data(), &ctx);
    return out;
#endif
}

std::string sha256_hex(std::string_view text) { return hex_lower(sha256(as_bytes(text))); }

Digest hmac_sha256(ByteView key, ByteView data) noexcept {
    Digest out{};
#if ASTRALA_MACOS
    CCHmac(kCCHmacAlgSHA256, key.data(), key.size(), data.data(), data.size(), out.data());
#else
    unsigned int len = 0;
    if (key.size() > INT_MAX ||
        HMAC(EVP_sha256(), key.empty() ? &kEmpty : key.data(), static_cast<int>(key.size()),
             data.empty() ? &kEmpty : data.data(), data.size(), out.data(), &len) == nullptr ||
        len != out.size())
        openssl_died("HMAC-SHA-256");
#endif
    return out;
}

bool equal_constant_time(ByteView a, ByteView b) noexcept {
    if (a.size() != b.size()) return false;
    volatile std::uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) diff = static_cast<std::uint8_t>(diff | (a[i] ^ b[i]));
    return diff == 0;
}

void wipe(std::span<std::uint8_t> bytes) noexcept {
#if ASTRALA_MACOS
    if (!bytes.empty()) (void)memset_s(bytes.data(), bytes.size(), 0, bytes.size());
#else
    if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
#endif
}

void wipe(std::span<char> chars) noexcept {
#if ASTRALA_MACOS
    if (!chars.empty()) (void)memset_s(chars.data(), chars.size(), 0, chars.size());
#else
    if (!chars.empty()) OPENSSL_cleanse(chars.data(), chars.size());
#endif
}

std::optional<std::size_t> utf8_length(std::string_view text) noexcept {
    std::size_t count = 0;
    std::size_t i = 0;
    const auto byte = [&](std::size_t k) { return static_cast<std::uint8_t>(text[k]); };
    while (i < text.size()) {
        const std::uint8_t b = byte(i);
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if (b < 0x80) {
            len = 1;
            cp = b;
        } else if ((b & 0xE0U) == 0xC0U) {
            len = 2;
            cp = b & 0x1FU;
        } else if ((b & 0xF0U) == 0xE0U) {
            len = 3;
            cp = b & 0x0FU;
        } else if ((b & 0xF8U) == 0xF0U) {
            len = 4;
            cp = b & 0x07U;
        } else {
            return std::nullopt;
        }
        if (text.size() - i < len) return std::nullopt;
        for (std::size_t k = 1; k < len; ++k) {
            const std::uint8_t c = byte(i + k);
            if ((c & 0xC0U) != 0x80U) return std::nullopt;
            cp = (cp << 6) | (c & 0x3FU);
        }
        const bool overlong = (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000);
        if (overlong || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return std::nullopt;
        i += len;
        ++count;
    }
    return count;
}

SecureBytes::SecureBytes(std::size_t size) : bytes_(size, 0), size_(size) {}

SecureBytes::SecureBytes(ByteView copy_of) : bytes_(copy_of.begin(), copy_of.end()), size_(copy_of.size()) {}

SecureBytes::SecureBytes(SecureBytes&& other) noexcept
    : bytes_(std::move(other.bytes_)), size_(std::exchange(other.size_, 0)) {
    other.bytes_.clear();
}

SecureBytes& SecureBytes::operator=(SecureBytes&& other) noexcept {
    if (this != &other) {
        wipe(std::span<std::uint8_t>(bytes_));
        bytes_ = std::move(other.bytes_);
        size_ = std::exchange(other.size_, 0);
        other.bytes_.clear();
    }
    return *this;
}

SecureBytes::~SecureBytes() { wipe(std::span<std::uint8_t>(bytes_)); }

void SecureBytes::truncate(std::size_t size) noexcept {
    if (size >= size_) return;
    wipe(std::span<std::uint8_t>(bytes_).subspan(size));
    size_ = size;
}

void SecureBytes::clear() noexcept {
    wipe(std::span<std::uint8_t>(bytes_));
    size_ = 0;
}

}   // namespace astrala::license

// Test kit (NP-08): signing for the fakes only — Ed25519 (the update feed, appupdate_fake_feed.py) and RSA PKCS#1 v1.5
// SHA-256 (the ID tokens of mock_oidc.py). The product only VERIFIES (astrala_crypto); these sign with throwaway test
// keys. Ed25519 here is variable-time on purpose (test keys, public data) and is checked against RFC 8032 §7.1 and
// against astrala::crypto::ed25519_verify in the kit's tests. RSA keys come from Security.framework
// (SecKeyCreateRandomKey, never stored in a keychain) on macOS, from OpenSSL (EVP_PKEY_Q_keygen, in memory) elsewhere.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace astrala::kit {

// An Ed25519 key from a 32-byte seed.
class Ed25519Key {
public:
    static Ed25519Key generate();                                    // random seed
    static Ed25519Key from_seed(const std::array<std::uint8_t, 32>& seed);
    [[nodiscard]] const std::array<std::uint8_t, 32>& public_key() const noexcept { return pub_; }
    [[nodiscard]] std::string public_base64() const;                 // standard base64 of the 32 raw bytes
    [[nodiscard]] std::array<std::uint8_t, 64> sign(std::string_view message) const;

private:
    std::array<std::uint8_t, 32> seed_{}, pub_{};
};

// An in-memory RSA-2048 key for RS256 tokens.
class RsaKey {
public:
    static RsaKey generate(int bits = 2048);   // throws on failure
    RsaKey(RsaKey&&) noexcept;
    RsaKey& operator=(RsaKey&&) noexcept;
    ~RsaKey();
    [[nodiscard]] std::string sign_rs256(std::string_view message) const;   // raw signature bytes
    [[nodiscard]] std::string modulus() const;                              // big-endian n
    [[nodiscard]] std::string exponent() const;                             // big-endian e
    [[nodiscard]] std::string public_pem() const;                           // SubjectPublicKeyInfo PEM

private:
    RsaKey() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// base64url without padding / standard base64 of raw bytes.
[[nodiscard]] std::string b64url(std::string_view bytes);
[[nodiscard]] std::string b64(std::string_view bytes);
[[nodiscard]] std::string sha256_raw(std::string_view data);
[[nodiscard]] std::string hmac_sha256_raw(std::string_view key, std::string_view data);

}   // namespace astrala::kit

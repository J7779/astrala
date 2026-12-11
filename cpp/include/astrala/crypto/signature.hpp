// ECDSA P-256 and RSA signatures through Security.framework SecKey (macOS) or OpenSSL 3 (elsewhere); system-provided
// arithmetic, keys in memory only.
//
// Keys live only in memory: this library never sets kSecAttrIsPermanent, never names a keychain and never runs a
// keychain query (SecItem*). Key material is imported with SecKeyCreateWithData after this library has unwrapped
// and checked the DER (der.hpp); signatures are checked with SecKeyVerifySignature.
//   ECDSA P-256 / SHA-256: verify X9.62 DER signatures (strict DER, checked before SecKey sees them) or raw r||s
//     (JWS ES256); sign (DER or raw) with in-memory private keys (PKCS#8 / SEC1 PEM, or generated).
//   RSA: verify PKCS#1 v1.5 / SHA-256 (JWS RS256) and RSASSA-PSS / SHA-256 / MGF1-SHA-256 / 32-byte salt (JWS PS256,
//     as PyJWT signs and verifies it). Keys of kRsaMinBits..kRsaMaxBits bits only.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto {

inline constexpr std::size_t kP256ScalarSize = 32;
inline constexpr std::size_t kP256PointSize = 65;          // X9.63 uncompressed: 04 || X || Y
inline constexpr std::size_t kRsaMinBits = 1024;           // import floor; JWT additionally requires 2048 (oidc.py)
inline constexpr std::size_t kRsaMaxBits = 8192;
inline constexpr std::size_t kMaxSignedMessage = 64 * 1024 * 1024;

namespace detail {
// Move-only owner of the platform key object (SecKeyRef on macOS, EVP_PKEY* elsewhere; stored as void* so this
// header needs no platform include).
class KeyRef {
public:
    KeyRef() noexcept = default;
    explicit KeyRef(void* ref) noexcept : ref_(ref) {}
    KeyRef(const KeyRef&) = delete;
    KeyRef& operator=(const KeyRef&) = delete;
    KeyRef(KeyRef&& o) noexcept;
    KeyRef& operator=(KeyRef&& o) noexcept;
    ~KeyRef();
    [[nodiscard]] void* get() const noexcept { return ref_; }

private:
    void* ref_ = nullptr;
};
}   // namespace detail

enum class KeyType { ec_p256, rsa };

class PublicKey {
public:
    // RFC 5280 SubjectPublicKeyInfo DER of an id-ecPublicKey/prime256v1 or rsaEncryption key.
    [[nodiscard]] static Result<PublicKey> from_spki_der(ByteView der);
    // PEM "PUBLIC KEY" (SPKI) or "RSA PUBLIC KEY" (PKCS#1).
    [[nodiscard]] static Result<PublicKey> from_pem(std::string_view pem);
    // X9.63 uncompressed P-256 point (65 bytes, 04 || X || Y); SecKey rejects points not on the curve.
    [[nodiscard]] static Result<PublicKey> ec_p256_from_x963(ByteView point);
    // P-256 from 32-byte affine coordinates (JWK x / y).
    [[nodiscard]] static Result<PublicKey> ec_p256_from_coordinates(ByteView x, ByteView y);
    // RSA from big-endian modulus and exponent magnitudes (JWK n / e); odd exponent >= 3 required.
    [[nodiscard]] static Result<PublicKey> rsa_from_components(ByteView n, ByteView e);

    [[nodiscard]] KeyType type() const noexcept { return type_; }      // EC P-256 or RSA
    [[nodiscard]] std::size_t bits() const noexcept { return bits_; }  // modulus bits (RSA) or 256
    [[nodiscard]] Result<Bytes> spki_der() const;                      // SubjectPublicKeyInfo DER (as cryptography writes it)
    [[nodiscard]] Result<std::string> spki_pem() const;                // the same as PEM "PUBLIC KEY"

    // Each verify returns ok only for a valid signature by this key; error "signature" otherwise (also for a key
    // of the wrong type for the algorithm).
    [[nodiscard]] Status verify_ecdsa_sha256(ByteView message, ByteView der_signature) const;
    [[nodiscard]] Status verify_ecdsa_sha256_raw(ByteView message, ByteView raw_rs) const;   // 64 bytes (JWS ES256)
    [[nodiscard]] Status verify_rsa_pkcs1_sha256(ByteView message, ByteView signature) const;
    [[nodiscard]] Status verify_rsa_pss_sha256(ByteView message, ByteView signature) const;

private:
    PublicKey(detail::KeyRef key, KeyType type, std::size_t bits) noexcept : key_(std::move(key)), type_(type), bits_(bits) {}
    [[nodiscard]] Status verify(int algorithm, KeyType need, ByteView message, ByteView signature) const;
    detail::KeyRef key_;
    KeyType type_ = KeyType::ec_p256;
    std::size_t bits_ = 0;
};

// An in-memory ECDSA P-256 private key (tests, and the separate licence generator).
class EcPrivateKey {
public:
    // A fresh key from SecKeyCreateRandomKey (not stored anywhere).
    [[nodiscard]] static Result<EcPrivateKey> generate_p256();
    // PEM "PRIVATE KEY" (PKCS#8, unencrypted) or "EC PRIVATE KEY" (SEC1) on P-256. The SEC1 structure must carry
    // its public key (cryptography and OpenSSL always write it). NOT IMPLEMENTED: deriving a missing public point.
    [[nodiscard]] static Result<EcPrivateKey> from_pem(std::string_view pem);

    [[nodiscard]] Result<Bytes> sign_ecdsa_sha256(ByteView message) const;        // X9.62 DER (randomised k)
    [[nodiscard]] Result<Bytes> sign_ecdsa_sha256_raw(ByteView message) const;    // r || s, 64 bytes
    [[nodiscard]] Result<PublicKey> public_key() const;
    // PKCS#8 DER / PEM ("PRIVATE KEY") with the SEC1 key and its public point. The result holds the private key.
    [[nodiscard]] Result<SecureBytes> pkcs8_der() const;
    [[nodiscard]] Result<std::string> pkcs8_pem() const;

private:
    explicit EcPrivateKey(detail::KeyRef key) noexcept : key_(std::move(key)) {}
    detail::KeyRef key_;
};

}   // namespace astrala::crypto

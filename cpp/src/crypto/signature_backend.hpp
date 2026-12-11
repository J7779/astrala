// Private: the platform half of signature.cpp. signature.cpp holds every check and every encoding (identical on all
// systems); the backend only turns already-validated key bytes into a platform key object and signs/verifies with it.
//   signature_apple.cpp    Security.framework SecKey (macOS; in-memory keys only, no keychain access of any kind)
//   signature_openssl.cpp  OpenSSL 3 EVP_PKEY (Linux, Windows; in-memory keys only)
// detail::KeyRef holds the platform object (SecKeyRef / EVP_PKEY*) as void*.
#pragma once

#include "astrala/crypto/der.hpp"
#include "astrala/crypto/signature.hpp"

namespace astrala::crypto::backend {

enum Alg : int {
    ecdsa_sha256_der = 1,   // X9.62 DER ECDSA-Sig-Value over SHA-256(message)
    ecdsa_sha256_raw,       // r || s (RFC 4754 / JWS ES256)
    rsa_pkcs1_sha256,       // RSASSA-PKCS1-v1_5 / SHA-256
    rsa_pss_sha256,         // RSASSA-PSS / SHA-256 / MGF1-SHA-256 / 32-byte salt
};

// Releases a key object (null allowed).
void release(void* key) noexcept;

// An X9.63 uncompressed P-256 point (65 bytes, already checked to start with 04); the platform refuses points that
// are not on the curve ("invalid", "The key was refused.") and keys that are not P-256 ("invalid", "Not a P-256 key.").
[[nodiscard]] Result<detail::KeyRef> ec_public_from_x963(ByteView point);
// A PKCS#1 RSAPublicKey DER (built from components already checked for size, parity and exponent).
[[nodiscard]] Result<detail::KeyRef> rsa_public_from_pkcs1(ByteView pkcs1);
// 04 || X || Y || D (97 bytes; D left-padded to 32 bytes).
[[nodiscard]] Result<detail::KeyRef> ec_private_from_raw(ByteView point_and_scalar);
// A fresh in-memory P-256 key.
[[nodiscard]] Result<detail::KeyRef> ec_generate();

// The public key bytes: the X9.63 point (EC) or the PKCS#1 RSAPublicKey DER (RSA).
[[nodiscard]] Result<Bytes> public_bytes(const detail::KeyRef& key, KeyType type);
// The public point of a private EC key (X9.63, 65 bytes).
[[nodiscard]] Result<Bytes> ec_private_public_point(const detail::KeyRef& key);
// 04 || X || Y || D of a private EC key (97 bytes).
[[nodiscard]] Result<SecureBytes> ec_private_bytes(const detail::KeyRef& key);

// true for a valid signature, false for any invalid one; an error only for resource failures.
[[nodiscard]] Result<bool> verify(const detail::KeyRef& key, Alg alg, ByteView message, ByteView signature);
// An ECDSA P-256 / SHA-256 signature, X9.62 DER, randomised k.
[[nodiscard]] Result<Bytes> ecdsa_sign_der(const detail::KeyRef& key, ByteView message);

// Encodings shared by both halves.
[[nodiscard]] inline Bytes ec_algorithm_identifier() {
    return der::tlv(der::kSequence, der::concat({der::tlv(der::kOid, der::kOidEcPublicKey), der::tlv(der::kOid, der::kOidP256)}));
}
[[nodiscard]] inline Bytes rsa_algorithm_identifier() {
    return der::tlv(der::kSequence, der::concat({der::tlv(der::kOid, der::kOidRsaEncryption), der::tlv(der::kNull, {})}));
}
// SubjectPublicKeyInfo { algorithm, BIT STRING (no unused bits) key }.
[[nodiscard]] inline Bytes spki(ByteView algorithm, ByteView key) {
    Bytes bits{std::byte{0}};
    bits.insert(bits.end(), key.begin(), key.end());
    return der::tlv(der::kSequence, der::concat({algorithm, der::tlv(der::kBitString, bits)}));
}
// PKCS#8 PrivateKeyInfo of a P-256 key: version 0, ecPublicKey/prime256v1, SEC1 ECPrivateKey { 1, D, [1] point }
// (the parameters are in the algorithm identifier only, as cryptography writes it). The result holds the key.
[[nodiscard]] inline SecureBytes ec_pkcs8(ByteView point, ByteView d) {
    Bytes bits{std::byte{0}};
    bits.insert(bits.end(), point.begin(), point.end());
    const std::array<std::byte, 1> one{std::byte{1}}, zero{std::byte{0}};
    Bytes sec1 = der::tlv(der::kSequence, der::concat({der::tlv(der::kInteger, one), der::tlv(der::kOctetString, d),
                                                       der::tlv(der::kContext1, der::tlv(der::kBitString, bits))}));
    Bytes out = der::tlv(der::kSequence, der::concat({der::tlv(der::kInteger, zero), ec_algorithm_identifier(),
                                                      der::tlv(der::kOctetString, sec1)}));
    SecureBytes result{ByteView(out)};
    secure_wipe(std::span<std::byte>(out));
    secure_wipe(std::span<std::byte>(sec1));
    return result;
}

}   // namespace astrala::crypto::backend

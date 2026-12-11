// PEM certificate chains and private keys for the built-in HTTPS listener (pure C++, no Security.framework).
//
// Certificates: every `CERTIFICATE` block of the text, in file order (leaf first, then intermediates); text between
// blocks is ignored as OpenSSL does; other block labels are ignored (a combined cert+key file works).
// Private keys: exactly one of `PRIVATE KEY` (PKCS#8), `RSA PRIVATE KEY` (PKCS#1), `EC PRIVATE KEY` (SEC1); `EC
// PARAMETERS` blocks are ignored. Encrypted keys (`ENCRYPTED PRIVATE KEY`, or a `Proc-Type: 4,ENCRYPTED` header) are
// refused with a message saying how to decrypt them. RSA and EC (P-256, P-384, P-521) only: Ed25519/Ed448 keys are
// refused because Network.framework cannot use them for a TLS server.
//
// Key bytes are kept in wiped-on-release buffers; intermediate decoded buffers are wiped before they are released.
#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/crypto/bytes.hpp"

namespace astrala::tls::pem {

inline constexpr std::size_t kMaxPemFileBytes = 1024 * 1024;   // a certificate or key file larger than this is refused
inline constexpr std::size_t kMaxChainCertificates = 16;       // leaf + intermediates
inline constexpr std::size_t kMaxPemBlocks = 64;               // blocks of any label in one file
inline constexpr std::size_t kMinRsaBits = 2048;               // smaller RSA keys are refused
inline constexpr std::size_t kMaxRsaBits = 8192;

enum class KeyType { rsa, ec };

struct PrivateKey {
    KeyType type = KeyType::rsa;
    std::size_t bits = 0;                 // RSA modulus bits, or the EC curve size (256, 384, 521)
    std::size_t ec_scalar_bytes = 0;      // EC only: 32, 48 or 66
    // RSA: the PKCS#1 RSAPrivateKey DER (what SecKeyCreateWithData takes).
    // EC: the private scalar, left-padded to ec_scalar_bytes.
    crypto::SecureBytes data;
    // EC only: the X9.63 uncompressed public point (0x04 || X || Y) when the key file carries it; empty otherwise
    // (then the point is taken from the certificate and the pair is checked by a signature).
    crypto::Bytes ec_public_point;
};

// The DER of every CERTIFICATE block in order. Errors ("invalid"): no certificate, more than kMaxChainCertificates,
// a malformed block, an oversized text.
[[nodiscard]] Result<std::vector<crypto::Bytes>> parse_certificates(std::string_view pem_text);

// The one private key of `pem_text`, normalised for SecKeyCreateWithData. Errors ("invalid") name the problem:
// encrypted key, unsupported algorithm or curve, malformed DER, no key, several keys.
[[nodiscard]] Result<PrivateKey> parse_private_key(std::string_view pem_text);

}   // namespace astrala::tls::pem

// A small strict DER reader/writer and PEM codec for the key wrappers SecKey does not unwrap itself
// (SubjectPublicKeyInfo, PKCS#8, SEC1 ECPrivateKey, PKCS#1 RSAPublicKey, ECDSA-Sig-Value). Hand-written.
//
// Strict DER (X.690 §10): single-byte tags only, definite lengths in minimal form (short form below 128, no
// leading zero length octets, at most 4 length octets), every length checked against the bytes present, no
// trailing data where a structure ends, INTEGERs minimal. Views returned point into the caller's input.
#pragma once

#include <array>
#include <cstddef>
#include <initializer_list>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto::der {

inline constexpr std::size_t kMaxDerInput = 64 * 1024;    // largest DER structure accepted
inline constexpr std::size_t kMaxPemInput = 96 * 1024;    // largest PEM text accepted

inline constexpr std::uint8_t kInteger = 0x02, kBitString = 0x03, kOctetString = 0x04, kNull = 0x05, kOid = 0x06,
                              kSequence = 0x30, kContext0 = 0xA0, kContext1 = 0xA1;

// DER contents of well-known OBJECT IDENTIFIERs.
inline constexpr std::array<std::byte, 9> kOidRsaEncryption{std::byte{0x2A}, std::byte{0x86}, std::byte{0x48}, std::byte{0x86},
                                                           std::byte{0xF7}, std::byte{0x0D}, std::byte{0x01}, std::byte{0x01},
                                                           std::byte{0x01}};   // 1.2.840.113549.1.1.1
inline constexpr std::array<std::byte, 7> kOidEcPublicKey{std::byte{0x2A}, std::byte{0x86}, std::byte{0x48}, std::byte{0xCE},
                                                         std::byte{0x3D}, std::byte{0x02}, std::byte{0x01}};   // 1.2.840.10045.2.1
inline constexpr std::array<std::byte, 8> kOidP256{std::byte{0x2A}, std::byte{0x86}, std::byte{0x48}, std::byte{0xCE},
                                                  std::byte{0x3D}, std::byte{0x03}, std::byte{0x01}, std::byte{0x07}};   // 1.2.840.10045.3.1.7
inline constexpr std::array<std::byte, 3> kOidEd25519{std::byte{0x2B}, std::byte{0x65}, std::byte{0x70}};   // 1.3.101.112

struct Tlv {
    std::uint8_t tag = 0;
    ByteView value;
};

// Sequential reader over one level of DER.
class Reader {
public:
    explicit Reader(ByteView data) noexcept : rest_(data) {}
    // The next TLV, or an error for malformed / truncated encoding.
    [[nodiscard]] Result<Tlv> next() noexcept;
    // The next TLV, which must carry `tag`.
    [[nodiscard]] Result<Tlv> expect(std::uint8_t tag) noexcept;
    // The next TLV if it carries `tag`; nullopt (nothing consumed) otherwise.
    [[nodiscard]] Result<std::optional<Tlv>> optional(std::uint8_t tag) noexcept;
    [[nodiscard]] bool empty() const noexcept { return rest_.empty(); }

private:
    ByteView rest_;
};

// The magnitude of a non-negative minimal DER INTEGER (leading 0x00 sign octet removed); error if negative/non-minimal.
[[nodiscard]] Result<ByteView> unsigned_integer(ByteView integer_contents) noexcept;

struct Spki {
    ByteView algorithm;                  // OID contents
    std::optional<Tlv> parameters;       // absent, NULL or an OID (EC curve)
    ByteView public_key;                 // BIT STRING contents after the zero unused-bits octet
};
// RFC 5280 SubjectPublicKeyInfo; exactly one structure, nothing after it.
[[nodiscard]] Result<Spki> parse_spki(ByteView der) noexcept;

struct Pkcs8 {
    ByteView algorithm;
    std::optional<Tlv> parameters;
    ByteView private_key;                // OCTET STRING contents
};
// RFC 5208 / 5958 PrivateKeyInfo (version 0 or 1; attributes and public key fields after it are tolerated).
[[nodiscard]] Result<Pkcs8> parse_pkcs8(ByteView der) noexcept;

struct Sec1 {
    ByteView d;                          // private scalar octets
    std::optional<ByteView> curve;       // [0] OID contents
    std::optional<ByteView> public_point;// [1] BIT STRING contents (X9.63 point)
};
// RFC 5915 ECPrivateKey (version 1).
[[nodiscard]] Result<Sec1> parse_sec1(ByteView der) noexcept;

struct RsaPublic {
    ByteView n;                          // magnitudes, no sign octet
    ByteView e;
};
// PKCS#1 RSAPublicKey SEQUENCE { n, e }, both positive.
[[nodiscard]] Result<RsaPublic> parse_rsa_public(ByteView der) noexcept;

// ECDSA-Sig-Value SEQUENCE { r, s } for a curve of `scalar_bytes` octets → r || s (each left-padded); r, s in [1, 2^(8·scalar_bytes)).
[[nodiscard]] Result<Bytes> ecdsa_der_to_raw(ByteView der, std::size_t scalar_bytes);
// r || s → minimal DER ECDSA-Sig-Value.
[[nodiscard]] Result<Bytes> ecdsa_raw_to_der(ByteView raw);

// Writers.
// One DER TLV with a minimal definite length.
[[nodiscard]] Bytes tlv(std::uint8_t tag, ByteView value);
// A minimal non-negative INTEGER TLV for a big-endian magnitude (leading zeros dropped, sign octet added).
[[nodiscard]] Bytes unsigned_integer_tlv(ByteView magnitude);
// The parts joined in order.
[[nodiscard]] Bytes concat(std::initializer_list<ByteView> parts);

struct Pem {
    std::string label;
    Bytes der;
};
// One PEM block (RFC 7468 strict-ish: surrounding whitespace allowed, base64 lines of at most 76 characters,
// LF or CRLF line ends, END label equal to BEGIN label, nothing else in the text).
[[nodiscard]] Result<Pem> parse_pem(std::string_view text);
// PEM text with 64-character lines and a final newline.
[[nodiscard]] std::string to_pem(std::string_view label, ByteView der);

}   // namespace astrala::crypto::der

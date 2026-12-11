// ECDSA P-256 and RSA signatures: every check and encoding, the same on all systems. The key objects and the
// arithmetic come from the platform (signature_backend.hpp: Security.framework SecKey on macOS, OpenSSL 3
// elsewhere); keys live only in memory.
// Python reference: cryptography's ec/rsa primitives as PyJWT uses them for RS256/PS256/ES256 in
// astrala/auth/oidc.py (_usable_key, _validate_id_token).
#include "astrala/crypto/signature.hpp"

#include <algorithm>
#include <bit>
#include <utility>

#include "astrala/crypto/der.hpp"
#include "signature_backend.hpp"

namespace astrala::crypto {

namespace detail {
KeyRef::KeyRef(KeyRef&& o) noexcept : ref_(std::exchange(o.ref_, nullptr)) {}
KeyRef& KeyRef::operator=(KeyRef&& o) noexcept {
    if (this != &o) {
        backend::release(ref_);
        ref_ = std::exchange(o.ref_, nullptr);
    }
    return *this;
}
KeyRef::~KeyRef() { backend::release(ref_); }
}   // namespace detail

namespace {

Status sig_fail() { return fail("signature", "The signature is not valid for this key."); }

std::size_t bit_length(ByteView magnitude) noexcept {
    while (!magnitude.empty() && magnitude[0] == std::byte{0}) magnitude = magnitude.subspan(1);
    if (magnitude.empty()) return 0;
    return (magnitude.size() - 1) * 8 + static_cast<std::size_t>(std::bit_width(std::to_integer<unsigned>(magnitude[0])));
}

Result<PublicKey> rsa_from_pkcs1(ByteView pkcs1);

}   // namespace

// ---------------------------------------------------------------- public keys

Result<PublicKey> PublicKey::ec_p256_from_x963(ByteView point) {
    if (point.size() != kP256PointSize || point[0] != std::byte{0x04}) return fail("invalid", "Not an uncompressed P-256 point.");
    auto k = backend::ec_public_from_x963(point);
    if (!k) return std::unexpected(k.error());
    return PublicKey(std::move(*k), KeyType::ec_p256, 256);
}

Result<PublicKey> PublicKey::ec_p256_from_coordinates(ByteView x, ByteView y) {
    if (x.size() != kP256ScalarSize || y.size() != kP256ScalarSize) return fail("invalid", "P-256 coordinates must be 32 bytes.");
    const std::array<std::byte, 1> tag{std::byte{0x04}};
    return ec_p256_from_x963(der::concat({tag, x, y}));
}

Result<PublicKey> PublicKey::rsa_from_components(ByteView n, ByteView e) {
    while (!n.empty() && n[0] == std::byte{0}) n = n.subspan(1);
    while (!e.empty() && e[0] == std::byte{0}) e = e.subspan(1);
    const std::size_t bits = bit_length(n);
    if (bits < kRsaMinBits || bits > kRsaMaxBits) return fail("invalid", "RSA key size out of range.");
    if ((std::to_integer<unsigned>(n.back()) & 1u) == 0) return fail("invalid", "RSA modulus must be odd.");
    if (e.empty() || e.size() > 8 || (std::to_integer<unsigned>(e.back()) & 1u) == 0 || (e.size() == 1 && e[0] < std::byte{3}))
        return fail("invalid", "RSA exponent out of range.");
    const Bytes pkcs1 = der::tlv(der::kSequence, der::concat({der::unsigned_integer_tlv(n), der::unsigned_integer_tlv(e)}));
    auto k = backend::rsa_public_from_pkcs1(pkcs1);
    if (!k) return std::unexpected(k.error());
    return PublicKey(std::move(*k), KeyType::rsa, bits);
}

namespace {
Result<PublicKey> rsa_from_pkcs1(ByteView pkcs1) {
    auto rsa = der::parse_rsa_public(pkcs1);
    if (!rsa) return std::unexpected(rsa.error());
    return PublicKey::rsa_from_components(rsa->n, rsa->e);
}
}   // namespace

Result<PublicKey> PublicKey::from_spki_der(ByteView der_bytes) {
    auto spki = der::parse_spki(der_bytes);
    if (!spki) return std::unexpected(spki.error());
    if (std::ranges::equal(spki->algorithm, der::kOidEcPublicKey)) {
        if (!spki->parameters || spki->parameters->tag != der::kOid || !std::ranges::equal(spki->parameters->value, der::kOidP256))
            return fail("invalid", "Only P-256 EC keys are supported.");
        return ec_p256_from_x963(spki->public_key);
    }
    if (std::ranges::equal(spki->algorithm, der::kOidRsaEncryption)) {
        if (!spki->parameters || spki->parameters->tag != der::kNull) return fail("invalid", "RSA key parameters must be NULL.");
        return rsa_from_pkcs1(spki->public_key);
    }
    return fail("invalid", "Unsupported public key algorithm.");
}

Result<PublicKey> PublicKey::from_pem(std::string_view pem) {
    auto p = der::parse_pem(pem);
    if (!p) return std::unexpected(p.error());
    if (p->label == "PUBLIC KEY") return from_spki_der(p->der);
    if (p->label == "RSA PUBLIC KEY") return rsa_from_pkcs1(p->der);
    return fail("invalid", "Not a public key PEM.");
}

Result<Bytes> PublicKey::spki_der() const {
    auto raw = backend::public_bytes(key_, type_);
    if (!raw) return raw;
    const Bytes alg = type_ == KeyType::ec_p256 ? backend::ec_algorithm_identifier() : backend::rsa_algorithm_identifier();
    return backend::spki(alg, *raw);
}

Result<std::string> PublicKey::spki_pem() const {
    auto d = spki_der();
    if (!d) return std::unexpected(d.error());
    return der::to_pem("PUBLIC KEY", *d);
}

Status PublicKey::verify(int algorithm, KeyType need, ByteView message, ByteView signature) const {
    if (type_ != need) return sig_fail();
    if (message.size() > kMaxSignedMessage) return fail("limit", "Message too large.");
    auto ok = backend::verify(key_, static_cast<backend::Alg>(algorithm), message, signature);
    if (!ok) return std::unexpected(ok.error());
    return *ok ? Status{} : sig_fail();
}

Status PublicKey::verify_ecdsa_sha256(ByteView message, ByteView der_signature) const {
    if (!der::ecdsa_der_to_raw(der_signature, kP256ScalarSize)) return sig_fail();   // strict DER first
    return verify(backend::ecdsa_sha256_der, KeyType::ec_p256, message, der_signature);
}

Status PublicKey::verify_ecdsa_sha256_raw(ByteView message, ByteView raw_rs) const {
    if (raw_rs.size() != 2 * kP256ScalarSize) return sig_fail();
    return verify(backend::ecdsa_sha256_raw, KeyType::ec_p256, message, raw_rs);
}

Status PublicKey::verify_rsa_pkcs1_sha256(ByteView message, ByteView signature) const {
    if (signature.size() != (bits_ + 7) / 8) return sig_fail();
    return verify(backend::rsa_pkcs1_sha256, KeyType::rsa, message, signature);
}

Status PublicKey::verify_rsa_pss_sha256(ByteView message, ByteView signature) const {
    if (signature.size() != (bits_ + 7) / 8) return sig_fail();
    return verify(backend::rsa_pss_sha256, KeyType::rsa, message, signature);
}

// ---------------------------------------------------------------- private keys

Result<EcPrivateKey> EcPrivateKey::generate_p256() {
    auto k = backend::ec_generate();
    if (!k) return std::unexpected(k.error());
    return EcPrivateKey(std::move(*k));
}

Result<EcPrivateKey> EcPrivateKey::from_pem(std::string_view pem) {
    auto p = der::parse_pem(pem);
    if (!p) return std::unexpected(p.error());
    SecureBytes wipe_der(ByteView(p->der));   // the DER holds the private key: wipe our copy when done
    secure_wipe(std::span<std::byte>(p->der));
    ByteView sec1_der;
    bool curve_known = false;
    if (p->label == "PRIVATE KEY") {
        auto parsed = der::parse_pkcs8(wipe_der.view());
        if (!parsed) return std::unexpected(parsed.error());
        if (!std::ranges::equal(parsed->algorithm, der::kOidEcPublicKey) || !parsed->parameters ||
            parsed->parameters->tag != der::kOid || !std::ranges::equal(parsed->parameters->value, der::kOidP256))
            return fail("invalid", "Only P-256 EC private keys are supported.");
        sec1_der = parsed->private_key;
        curve_known = true;
    } else if (p->label == "EC PRIVATE KEY") {
        sec1_der = wipe_der.view();
    } else {
        return fail("invalid", "Not an EC private key PEM.");
    }
    auto sec1 = der::parse_sec1(sec1_der);
    if (!sec1) return std::unexpected(sec1.error());
    if (sec1->curve) {
        if (!std::ranges::equal(*sec1->curve, der::kOidP256)) return fail("invalid", "Only P-256 EC private keys are supported.");
        curve_known = true;
    }
    if (!curve_known) return fail("invalid", "The EC private key does not name its curve.");
    if (!sec1->public_point || sec1->public_point->size() != kP256PointSize || (*sec1->public_point)[0] != std::byte{0x04})
        return fail("invalid", "The EC private key does not carry its public key (not supported).");
    ByteView d = sec1->d;
    while (d.size() > kP256ScalarSize && d[0] == std::byte{0}) d = d.subspan(1);
    if (d.empty() || d.size() > kP256ScalarSize) return fail("invalid", "Bad EC private scalar.");
    SecureBytes raw(kP256PointSize + kP256ScalarSize);   // 04 || X || Y || D
    std::ranges::copy(*sec1->public_point, raw.span().begin());
    std::ranges::copy(d, raw.span().begin() + static_cast<std::ptrdiff_t>(raw.size() - d.size()));
    auto k = backend::ec_private_from_raw(raw.view());
    if (!k) return std::unexpected(k.error());
    EcPrivateKey key(std::move(*k));
    // Pairwise consistency: the scalar must belong to the stated public point.
    const auto probe = as_bytes("astrala key consistency check");
    auto sig = key.sign_ecdsa_sha256(probe);
    auto pub = key.public_key();
    if (!sig || !pub || !pub->verify_ecdsa_sha256(probe, *sig)) return fail("invalid", "The EC private and public key do not match.");
    return key;
}

Result<Bytes> EcPrivateKey::sign_ecdsa_sha256(ByteView message) const {
    if (message.size() > kMaxSignedMessage) return fail("limit", "Message too large.");
    return backend::ecdsa_sign_der(key_, message);
}

Result<Bytes> EcPrivateKey::sign_ecdsa_sha256_raw(ByteView message) const {
    auto d = sign_ecdsa_sha256(message);
    if (!d) return d;
    return der::ecdsa_der_to_raw(*d, kP256ScalarSize);
}

Result<PublicKey> EcPrivateKey::public_key() const {
    auto raw = backend::ec_private_public_point(key_);
    if (!raw) return std::unexpected(raw.error());
    return PublicKey::ec_p256_from_x963(*raw);
}

Result<SecureBytes> EcPrivateKey::pkcs8_der() const {
    auto held = backend::ec_private_bytes(key_);   // 04 || X || Y || D
    if (!held) return std::unexpected(held.error());
    if (held->size() != kP256PointSize + kP256ScalarSize) return fail("crypto", "Unexpected key export.", 500);
    return backend::ec_pkcs8(held->view().first(kP256PointSize), held->view().subspan(kP256PointSize));
}

Result<std::string> EcPrivateKey::pkcs8_pem() const {
    auto d = pkcs8_der();
    if (!d) return std::unexpected(d.error());
    return der::to_pem("PRIVATE KEY", d->view());
}

}   // namespace astrala::crypto

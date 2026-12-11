// PEM certificate chains and private keys for the built-in HTTPS listener.
// Matches what Python's ssl.SSLContext.load_cert_chain(certfile, keyfile) accepts for unencrypted keys
// (astrala/server startup with server.tls_cert / server.tls_key, tests/integration/test_tls.py), minus encrypted
// keys (Python would prompt for a password; the server has no terminal) and minus Ed25519 (not usable for a
// Network.framework server identity).
#include "astrala/tls/pem.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <utility>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/der.hpp"

namespace astrala::tls::pem {
namespace {

namespace der = crypto::der;
using crypto::Bytes;
using crypto::ByteView;

constexpr std::size_t kMaxPemLine = 76;
constexpr std::size_t kMaxBlockDer = der::kMaxDerInput;

// 1.3.132.0.34 (P-384) and 1.3.132.0.35 (P-521).
constexpr std::array<std::byte, 5> kOidP384{std::byte{0x2B}, std::byte{0x81}, std::byte{0x04}, std::byte{0x00}, std::byte{0x22}};
constexpr std::array<std::byte, 5> kOidP521{std::byte{0x2B}, std::byte{0x81}, std::byte{0x04}, std::byte{0x00}, std::byte{0x23}};
// 1.3.101.113 (Ed448); Ed25519 is in der.hpp.
constexpr std::array<std::byte, 3> kOidEd448{std::byte{0x2B}, std::byte{0x65}, std::byte{0x71}};

constexpr std::string_view kDecryptHint =
    "The private key is encrypted. Store it unencrypted with mode 0600, e.g. "
    "`openssl pkey -in key.pem -out key-plain.pem`.";

struct Block {
    std::string_view label;
    std::string_view body;   // between the BEGIN line end and the END line start
};

// Wipes a byte vector before it is released.
struct WipeOnExit {
    Bytes& b;
    ~WipeOnExit() { crypto::secure_wipe(std::span<std::byte>(b)); }
};

bool valid_label(std::string_view label) noexcept {
    return !label.empty() && label.size() <= 64 &&
           std::ranges::all_of(label, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' '; });
}

// Every BEGIN/END block of the text. Text outside blocks is ignored (as OpenSSL does).
Result<std::vector<Block>> split_blocks(std::string_view text) {
    if (text.size() > kMaxPemFileBytes) return fail("invalid", "The PEM file is larger than 1 MiB.");
    constexpr std::string_view kBegin = "-----BEGIN ", kEnd = "-----END ", kDashes = "-----";
    std::vector<Block> out;
    std::size_t pos = 0;
    while (true) {
        const auto b = text.find(kBegin, pos);
        if (b == std::string_view::npos) break;
        if (out.size() >= kMaxPemBlocks) return fail("invalid", "The PEM file holds too many blocks.");
        const auto label_start = b + kBegin.size();
        const auto label_end = text.find(kDashes, label_start);
        if (label_end == std::string_view::npos) return fail("invalid", "Malformed PEM header line.");
        const std::string_view label = text.substr(label_start, label_end - label_start);
        if (!valid_label(label)) return fail("invalid", "Malformed PEM label.");
        std::size_t body_start = label_end + kDashes.size();
        if (text.substr(body_start).starts_with("\r\n")) body_start += 2;
        else if (text.substr(body_start).starts_with("\n")) body_start += 1;
        else return fail("invalid", "Malformed PEM header line.");
        const std::string footer = std::format("{}{}{}", kEnd, label, kDashes);
        const auto e = text.find(footer, body_start);
        if (e == std::string_view::npos) return fail("invalid", std::format("PEM block {} has no END line.", label));
        out.push_back(Block{label, text.substr(body_start, e - body_start)});
        pos = e + footer.size();
    }
    return out;
}

bool is_encrypted_header(std::string_view body) noexcept {
    return body.starts_with("Proc-Type:") || body.find("\nProc-Type:") != std::string_view::npos ||
           body.starts_with("DEK-Info:") || body.find("\nDEK-Info:") != std::string_view::npos;
}

// Base64 lines (LF or CRLF ends, each 1..76 characters, no headers) → DER. The collected base64 text is wiped.
Result<Bytes> decode_body(std::string_view body) {
    std::string b64;
    b64.reserve(body.size());
    struct WipeString {
        std::string& s;
        ~WipeString() { crypto::secure_wipe(s); }
    } wipe_b64{b64};
    while (!body.empty()) {
        const auto nl = body.find('\n');
        if (nl == std::string_view::npos) return fail("invalid", "Malformed PEM body (missing line end).");
        std::string_view line = body.substr(0, nl);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.size() > kMaxPemLine) return fail("invalid", "Malformed PEM line.");
        if (line.find(':') != std::string_view::npos) return fail("invalid", "Unexpected PEM header.");
        b64.append(line);
        body.remove_prefix(nl + 1);
    }
    auto der_bytes = crypto::codec::base64_decode(b64);
    if (!der_bytes) return fail("invalid", "Malformed PEM base64.");
    if (der_bytes->empty() || der_bytes->size() > kMaxBlockDer) {
        crypto::secure_wipe(std::span<std::byte>(*der_bytes));
        return fail("invalid", "PEM block size out of range.");
    }
    return std::move(*der_bytes);
}

bool equal(ByteView a, ByteView b) noexcept { return std::ranges::equal(a, b); }

// Bits of a big-endian magnitude without leading zero octets.
std::size_t bit_length(ByteView m) noexcept {
    while (!m.empty() && m.front() == std::byte{0}) m = m.subspan(1);
    if (m.empty()) return 0;
    std::size_t bits = (m.size() - 1) * 8;
    for (auto top = std::to_integer<unsigned>(m.front()); top != 0; top >>= 1U) ++bits;
    return bits;
}

// PKCS#1 RSAPrivateKey: SEQUENCE { version 0, n, e, d, p, q, dp, dq, qinv } (two-prime only).
Result<PrivateKey> rsa_from_pkcs1(ByteView der) {
    der::Reader outer(der);
    auto seq = outer.expect(der::kSequence);
    if (!seq || !outer.empty()) return fail("invalid", "Malformed RSA private key.");
    der::Reader r(seq->value);
    auto version = r.expect(der::kInteger);
    if (!version || version->value.size() != 1 || version->value[0] != std::byte{0})
        return fail("invalid", "Unsupported RSA private key (only two-prime keys, version 0).");
    std::size_t bits = 0;
    for (int i = 0; i < 8; ++i) {
        auto v = r.expect(der::kInteger);
        if (!v) return fail("invalid", "Malformed RSA private key.");
        auto mag = der::unsigned_integer(v->value);
        if (!mag || mag->empty()) return fail("invalid", "Malformed RSA private key.");
        if (i == 0) bits = bit_length(*mag);
    }
    if (!r.empty()) return fail("invalid", "Malformed RSA private key (trailing fields).");
    if (bits < kMinRsaBits) return fail("invalid", std::format("The RSA key has {} bits; at least {} are required.", bits, kMinRsaBits));
    if (bits > kMaxRsaBits) return fail("invalid", std::format("The RSA key has {} bits; at most {} are supported.", bits, kMaxRsaBits));
    PrivateKey key;
    key.type = KeyType::rsa;
    key.bits = bits;
    key.data = crypto::SecureBytes(der);
    return key;
}

struct Curve {
    std::size_t bits;
    std::size_t scalar_bytes;
};

Result<Curve> curve_for(ByteView oid) {
    if (equal(oid, der::kOidP256)) return Curve{256, 32};
    if (equal(oid, kOidP384)) return Curve{384, 48};
    if (equal(oid, kOidP521)) return Curve{521, 66};
    return fail("invalid", "Unsupported EC curve (P-256, P-384 and P-521 are supported).");
}

// SEC1 ECPrivateKey; `outer_curve` is the PKCS#8 AlgorithmIdentifier parameter when wrapped.
Result<PrivateKey> ec_from_sec1(ByteView der, std::optional<ByteView> outer_curve) {
    auto sec1 = der::parse_sec1(der);
    if (!sec1) return fail("invalid", "Malformed EC private key.");
    if (outer_curve && sec1->curve && !equal(*outer_curve, *sec1->curve))
        return fail("invalid", "Malformed EC private key (two different curves).");
    const auto oid = outer_curve ? outer_curve : sec1->curve;
    if (!oid) return fail("invalid", "The EC private key does not name its curve.");
    auto curve = curve_for(*oid);
    if (!curve) return std::unexpected(curve.error());
    ByteView d = sec1->d;
    while (d.size() > curve->scalar_bytes && d.front() == std::byte{0}) d = d.subspan(1);
    if (d.empty() || d.size() > curve->scalar_bytes) return fail("invalid", "Malformed EC private key (scalar size).");
    if (std::ranges::all_of(d, [](std::byte b) { return b == std::byte{0}; }))
        return fail("invalid", "Malformed EC private key (zero scalar).");
    PrivateKey key;
    key.type = KeyType::ec;
    key.bits = curve->bits;
    key.ec_scalar_bytes = curve->scalar_bytes;
    key.data = crypto::SecureBytes(curve->scalar_bytes);
    std::ranges::copy(d, key.data.span().begin() + static_cast<std::ptrdiff_t>(curve->scalar_bytes - d.size()));
    if (sec1->public_point) {
        const ByteView p = *sec1->public_point;
        if (p.size() != 1 + 2 * curve->scalar_bytes || p.front() != std::byte{0x04})
            return fail("invalid", "Unsupported EC public point in the key file (only uncompressed points).");
        key.ec_public_point.assign(p.begin(), p.end());
    }
    return key;
}

Result<PrivateKey> from_pkcs8(ByteView der) {
    auto p8 = der::parse_pkcs8(der);
    if (!p8) return fail("invalid", "Malformed PKCS#8 private key.");
    if (equal(p8->algorithm, der::kOidRsaEncryption)) {
        if (p8->parameters && p8->parameters->tag != der::kNull)
            return fail("invalid", "Malformed PKCS#8 RSA key parameters.");
        return rsa_from_pkcs1(p8->private_key);
    }
    if (equal(p8->algorithm, der::kOidEcPublicKey)) {
        if (!p8->parameters || p8->parameters->tag != der::kOid)
            return fail("invalid", "The EC private key does not name its curve.");
        return ec_from_sec1(p8->private_key, p8->parameters->value);
    }
    if (equal(p8->algorithm, der::kOidEd25519) || equal(p8->algorithm, kOidEd448))
        return fail("invalid", "Ed25519/Ed448 keys cannot be used for the built-in HTTPS server; use an RSA or EC (P-256) key.");
    return fail("invalid", "Unsupported private key algorithm (RSA and EC keys are supported).");
}

}   // namespace

Result<std::vector<Bytes>> parse_certificates(std::string_view pem_text) {
    auto blocks = split_blocks(pem_text);
    if (!blocks) return std::unexpected(blocks.error());
    std::vector<Bytes> out;
    for (const auto& b : *blocks) {
        if (b.label != "CERTIFICATE") continue;
        if (out.size() >= kMaxChainCertificates)
            return fail("invalid", std::format("The certificate file holds more than {} certificates.", kMaxChainCertificates));
        auto der_bytes = decode_body(b.body);
        if (!der_bytes) return fail("invalid", std::format("Certificate {}: {}", out.size() + 1, der_bytes.error().message));
        der::Reader r(*der_bytes);
        auto seq = r.expect(der::kSequence);
        if (!seq || !r.empty()) return fail("invalid", std::format("Certificate {} is not DER.", out.size() + 1));
        out.push_back(std::move(*der_bytes));
    }
    if (out.empty()) return fail("invalid", "The certificate file holds no CERTIFICATE block.");
    return out;
}

Result<PrivateKey> parse_private_key(std::string_view pem_text) {
    auto blocks = split_blocks(pem_text);
    if (!blocks) return std::unexpected(blocks.error());
    const Block* found = nullptr;
    for (const auto& b : *blocks) {
        if (b.label == "ENCRYPTED PRIVATE KEY") return fail("invalid", std::string(kDecryptHint));
        if (b.label == "PRIVATE KEY" || b.label == "RSA PRIVATE KEY" || b.label == "EC PRIVATE KEY") {
            if (found) return fail("invalid", "The key file holds more than one private key.");
            found = &b;
        } else if (b.label.ends_with("PRIVATE KEY")) {
            return fail("invalid", std::format("Unsupported key type ({}).", b.label));
        }
    }
    if (!found) return fail("invalid", "The key file holds no PRIVATE KEY block.");
    if (is_encrypted_header(found->body)) return fail("invalid", std::string(kDecryptHint));
    auto der_bytes = decode_body(found->body);
    if (!der_bytes) return std::unexpected(der_bytes.error());
    WipeOnExit wipe{*der_bytes};
    if (found->label == "RSA PRIVATE KEY") return rsa_from_pkcs1(*der_bytes);
    if (found->label == "EC PRIVATE KEY") return ec_from_sec1(*der_bytes, std::nullopt);
    return from_pkcs8(*der_bytes);
}

}   // namespace astrala::tls::pem

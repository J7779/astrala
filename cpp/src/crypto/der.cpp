// Strict DER reader/writer and PEM codec (X.690, RFC 5280, RFC 5208/5958, RFC 5915, RFC 8017 A.1.1, RFC 7468).
// Python reference: the key formats cryptography writes and loads (tools/sign_update_feed.py, astrala/auth/oidc.py
// via PyJWT); no Python module to port.
#include "astrala/crypto/der.hpp"

#include <algorithm>

#include "astrala/crypto/codec.hpp"

namespace astrala::crypto::der {
namespace {
Status bad(std::string_view what) { return fail("parse", std::string("Malformed DER: ") + std::string(what)); }
}   // namespace

Result<Tlv> Reader::next() noexcept {
    if (rest_.size() < 2) return std::unexpected(bad("truncated").error());
    const auto tag = std::to_integer<std::uint8_t>(rest_[0]);
    if ((tag & 0x1F) == 0x1F) return std::unexpected(bad("multi-byte tag").error());
    const auto first = std::to_integer<std::size_t>(rest_[1]);
    std::size_t header = 2, len = 0;
    if (first < 0x80) {
        len = first;
    } else {
        const std::size_t octets = first & 0x7F;
        if (octets == 0) return std::unexpected(bad("indefinite length").error());
        if (octets > 4) return std::unexpected(bad("length too large").error());
        if (rest_.size() < 2 + octets) return std::unexpected(bad("truncated length").error());
        if (rest_[2] == std::byte{0}) return std::unexpected(bad("non-minimal length").error());
        for (std::size_t i = 0; i < octets; ++i) len = (len << 8) | std::to_integer<std::size_t>(rest_[2 + i]);
        if (len < 0x80) return std::unexpected(bad("non-minimal length").error());
        header += octets;
    }
    if (len > rest_.size() - header) return std::unexpected(bad("length beyond data").error());
    Tlv t{tag, rest_.subspan(header, len)};
    rest_ = rest_.subspan(header + len);
    return t;
}

Result<Tlv> Reader::expect(std::uint8_t tag) noexcept {
    auto t = next();
    if (!t) return t;
    if (t->tag != tag) return std::unexpected(bad("unexpected tag").error());
    return t;
}

Result<std::optional<Tlv>> Reader::optional(std::uint8_t tag) noexcept {
    if (rest_.empty() || std::to_integer<std::uint8_t>(rest_[0]) != tag) return std::optional<Tlv>{};
    auto t = next();
    if (!t) return std::unexpected(t.error());
    return std::optional<Tlv>(*t);
}

Result<ByteView> unsigned_integer(ByteView v) noexcept {
    if (v.empty()) return std::unexpected(bad("empty INTEGER").error());
    if ((std::to_integer<unsigned>(v[0]) & 0x80) != 0) return std::unexpected(bad("negative INTEGER").error());
    if (v.size() > 1 && v[0] == std::byte{0}) {
        if ((std::to_integer<unsigned>(v[1]) & 0x80) == 0) return std::unexpected(bad("non-minimal INTEGER").error());
        return v.subspan(1);
    }
    return v;
}

namespace {
// AlgorithmIdentifier SEQUENCE { OID, parameters OPTIONAL }.
Status algorithm_identifier(ByteView seq, ByteView& oid, std::optional<Tlv>& params) noexcept {
    Reader r(seq);
    auto o = r.expect(kOid);
    if (!o) return std::unexpected(o.error());
    if (o->value.empty()) return bad("empty OID");
    oid = o->value;
    if (!r.empty()) {
        auto p = r.next();
        if (!p) return std::unexpected(p.error());
        if (p->tag != kNull && p->tag != kOid) return bad("unsupported algorithm parameters");
        if (p->tag == kNull && !p->value.empty()) return bad("NULL with content");
        params = *p;
    }
    if (!r.empty()) return bad("trailing data in AlgorithmIdentifier");
    return {};
}

Result<Reader> single_sequence(ByteView der) noexcept {
    if (der.size() > kMaxDerInput) return std::unexpected(Error{"limit", "DER input too large.", 0});
    Reader outer(der);
    auto seq = outer.expect(kSequence);
    if (!seq) return std::unexpected(seq.error());
    if (!outer.empty()) return std::unexpected(bad("trailing data").error());
    return Reader(seq->value);
}
}   // namespace

Result<Spki> parse_spki(ByteView der) noexcept {
    auto r = single_sequence(der);
    if (!r) return std::unexpected(r.error());
    Spki out;
    auto alg = r->expect(kSequence);
    if (!alg) return std::unexpected(alg.error());
    if (auto st = algorithm_identifier(alg->value, out.algorithm, out.parameters); !st) return std::unexpected(st.error());
    auto bits = r->expect(kBitString);
    if (!bits) return std::unexpected(bits.error());
    if (bits->value.empty() || bits->value[0] != std::byte{0}) return std::unexpected(bad("BIT STRING with unused bits").error());
    out.public_key = bits->value.subspan(1);
    if (!r->empty()) return std::unexpected(bad("trailing data in SubjectPublicKeyInfo").error());
    return out;
}

Result<Pkcs8> parse_pkcs8(ByteView der) noexcept {
    auto r = single_sequence(der);
    if (!r) return std::unexpected(r.error());
    auto ver = r->expect(kInteger);
    if (!ver) return std::unexpected(ver.error());
    if (ver->value.size() != 1 || std::to_integer<unsigned>(ver->value[0]) > 1) return std::unexpected(bad("PKCS#8 version").error());
    Pkcs8 out;
    auto alg = r->expect(kSequence);
    if (!alg) return std::unexpected(alg.error());
    if (auto st = algorithm_identifier(alg->value, out.algorithm, out.parameters); !st) return std::unexpected(st.error());
    auto key = r->expect(kOctetString);
    if (!key) return std::unexpected(key.error());
    out.private_key = key->value;
    while (!r->empty()) {   // [0] attributes, [1] publicKey (RFC 5958): well-formed, otherwise ignored
        auto extra = r->next();
        if (!extra) return std::unexpected(extra.error());
        if (extra->tag != kContext0 && extra->tag != 0x81 && extra->tag != kContext1)
            return std::unexpected(bad("unexpected field in PKCS#8").error());
    }
    return out;
}

Result<Sec1> parse_sec1(ByteView der) noexcept {
    auto r = single_sequence(der);
    if (!r) return std::unexpected(r.error());
    auto ver = r->expect(kInteger);
    if (!ver) return std::unexpected(ver.error());
    if (ver->value.size() != 1 || ver->value[0] != std::byte{1}) return std::unexpected(bad("ECPrivateKey version").error());
    auto d = r->expect(kOctetString);
    if (!d) return std::unexpected(d.error());
    Sec1 out;
    out.d = d->value;
    auto p0 = r->optional(kContext0);
    if (!p0) return std::unexpected(p0.error());
    if (*p0) {
        Reader in((*p0)->value);
        auto oid = in.expect(kOid);
        if (!oid || !in.empty()) return std::unexpected(bad("ECPrivateKey parameters").error());
        out.curve = oid->value;
    }
    auto p1 = r->optional(kContext1);
    if (!p1) return std::unexpected(p1.error());
    if (*p1) {
        Reader in((*p1)->value);
        auto bits = in.expect(kBitString);
        if (!bits || !in.empty() || bits->value.empty() || bits->value[0] != std::byte{0})
            return std::unexpected(bad("ECPrivateKey public key").error());
        out.public_point = bits->value.subspan(1);
    }
    if (!r->empty()) return std::unexpected(bad("trailing data in ECPrivateKey").error());
    return out;
}

Result<RsaPublic> parse_rsa_public(ByteView der) noexcept {
    auto r = single_sequence(der);
    if (!r) return std::unexpected(r.error());
    auto n = r->expect(kInteger);
    if (!n) return std::unexpected(n.error());
    auto e = r->expect(kInteger);
    if (!e) return std::unexpected(e.error());
    if (!r->empty()) return std::unexpected(bad("trailing data in RSAPublicKey").error());
    auto nm = unsigned_integer(n->value);
    auto em = unsigned_integer(e->value);
    if (!nm || !em) return std::unexpected(bad("RSA INTEGER").error());
    if (nm->empty() || (*nm)[0] == std::byte{0} || em->empty() || (*em)[0] == std::byte{0})
        return std::unexpected(bad("zero RSA INTEGER").error());
    return RsaPublic{*nm, *em};
}

Result<Bytes> ecdsa_der_to_raw(ByteView der, std::size_t scalar_bytes) {
    if (scalar_bytes == 0 || scalar_bytes > 66) return fail("invalid", "Unsupported scalar size.");
    auto r = single_sequence(der);
    if (!r) return std::unexpected(r.error());
    Bytes out(2 * scalar_bytes);
    for (std::size_t i = 0; i < 2; ++i) {
        auto t = r->expect(kInteger);
        if (!t) return std::unexpected(t.error());
        auto m = unsigned_integer(t->value);
        if (!m || m->size() > scalar_bytes || m->empty() || (*m)[0] == std::byte{0})
            return fail("parse", "Malformed ECDSA signature.");
        std::ranges::copy(*m, out.begin() + static_cast<std::ptrdiff_t>((i + 1) * scalar_bytes - m->size()));
    }
    if (!r->empty()) return fail("parse", "Malformed ECDSA signature.");
    return out;
}

Bytes tlv(std::uint8_t tag, ByteView value) {
    Bytes out;
    out.push_back(static_cast<std::byte>(tag));
    const std::size_t n = value.size();
    if (n < 0x80) {
        out.push_back(static_cast<std::byte>(n));
    } else {
        std::size_t octets = 0;
        for (std::size_t v = n; v != 0; v >>= 8) ++octets;
        out.push_back(static_cast<std::byte>(0x80 | octets));
        for (std::size_t i = octets; i-- > 0;) out.push_back(static_cast<std::byte>((n >> (8 * i)) & 0xFF));
    }
    out.insert(out.end(), value.begin(), value.end());
    return out;
}

Bytes unsigned_integer_tlv(ByteView magnitude) {
    while (magnitude.size() > 1 && magnitude[0] == std::byte{0}) magnitude = magnitude.subspan(1);
    Bytes v;
    if (magnitude.empty() || (std::to_integer<unsigned>(magnitude[0]) & 0x80) != 0) v.push_back(std::byte{0});
    v.insert(v.end(), magnitude.begin(), magnitude.end());
    return tlv(kInteger, v);
}

Bytes concat(std::initializer_list<ByteView> parts) {
    Bytes out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

Result<Bytes> ecdsa_raw_to_der(ByteView raw) {
    if (raw.empty() || raw.size() % 2 != 0 || raw.size() > 132) return fail("invalid", "Malformed raw ECDSA signature.");
    const std::size_t half = raw.size() / 2;
    return tlv(kSequence, concat({unsigned_integer_tlv(raw.first(half)), unsigned_integer_tlv(raw.subspan(half))}));
}

Result<Pem> parse_pem(std::string_view text) {
    if (text.size() > kMaxPemInput) return fail("limit", "PEM input too large.");
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    constexpr std::string_view kBegin = "-----BEGIN ", kEnd = "-----END ", kDashes = "-----";
    if (!text.starts_with(kBegin)) return fail("parse", "Not PEM.");
    const auto label_end = text.find(kDashes, kBegin.size());
    if (label_end == std::string_view::npos) return fail("parse", "Malformed PEM header.");
    const std::string_view label = text.substr(kBegin.size(), label_end - kBegin.size());
    if (label.empty() || label.size() > 64 ||
        !std::ranges::all_of(label, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' '; }))
        return fail("parse", "Malformed PEM label.");
    const std::string footer = std::string(kEnd) + std::string(label) + std::string(kDashes);
    if (!text.ends_with(footer)) return fail("parse", "PEM footer does not match.");
    std::string_view body = text.substr(label_end + kDashes.size(), text.size() - footer.size() - label_end - kDashes.size());
    std::string b64;
    // body: line end, then lines of base64 each followed by a line end
    if (body.starts_with("\r\n")) body.remove_prefix(2);
    else if (body.starts_with("\n")) body.remove_prefix(1);
    else return fail("parse", "Malformed PEM header line.");
    while (!body.empty()) {
        const auto nl = body.find('\n');
        if (nl == std::string_view::npos) return fail("parse", "Malformed PEM body.");
        std::string_view line = body.substr(0, nl);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.size() > 76) return fail("parse", "Malformed PEM line.");
        b64.append(line);
        body.remove_prefix(nl + 1);
    }
    auto der = codec::base64_decode(b64);
    if (!der) return fail("parse", "Malformed PEM base64.");
    if (der->empty() || der->size() > kMaxDerInput) return fail("parse", "PEM content size out of range.");
    return Pem{std::string(label), std::move(*der)};
}

std::string to_pem(std::string_view label, ByteView der) {
    const std::string b64 = codec::base64_encode(der);
    std::string out = "-----BEGIN " + std::string(label) + "-----\n";
    for (std::size_t i = 0; i < b64.size(); i += 64) {
        out.append(b64, i, 64);
        out.push_back('\n');
    }
    out += "-----END " + std::string(label) + "-----\n";
    return out;
}

}   // namespace astrala::crypto::der

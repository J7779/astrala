// DER/PEM parsing and SecKey signatures, cross-checked with keys and signatures made by Python cryptography
// (fixtures/sig_jwt_py.tsv, written by make_fixtures.py).
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>

#include "astrala/crypto/der.hpp"
#include "astrala/crypto/signature.hpp"
#include "test.hpp"
#include "util.hpp"

using namespace astrala::crypto;
using testutil::hex;
using testutil::tohex;

namespace {
struct Fixture {
    std::map<std::string, std::string> keys;              // name -> text
    std::vector<std::array<std::string, 3>> sigs;          // alg, msg hex, sig hex
};
const Fixture& fixture() {
    static const Fixture f = [] {
        Fixture out;
        for (const auto& r : testutil::read_tsv("sig_jwt_py.tsv")) {
            if (r[0] == "key" && r.size() == 3) out.keys[r[1]] = to_string(hex(r[2]));
            if (r[0] == "sig" && r.size() == 4) out.sigs.push_back({r[1], r[2] == "-" ? "" : r[2], r[3]});
        }
        return out;
    }();
    return f;
}
Bytes flip(Bytes b, std::size_t bit) {
    b[bit / 8] ^= static_cast<std::byte>(1u << (bit % 8));
    return b;
}
}   // namespace

TEST(sig_python_keys_load) {
    const auto& k = fixture().keys;
    REQUIRE(k.size() >= 10);
    auto ec = PublicKey::from_pem(k.at("ec_spki"));
    REQUIRE(ec.has_value());
    CHECK(ec->type() == KeyType::ec_p256);
    auto ec2 = PublicKey::ec_p256_from_x963(hex(k.at("ec_x963")));
    REQUIRE(ec2.has_value());
    CHECK(*ec->spki_der() == *ec2->spki_der());
    const std::string ec_pem = *ec->spki_pem();
    CHECK_EQ(ec_pem, k.at("ec_spki"));   // byte-identical to what cryptography writes
    auto rsa = PublicKey::from_pem(k.at("rsa_spki"));
    REQUIRE(rsa.has_value());
    CHECK_EQ(rsa->bits(), std::size_t{2048});
    const std::string rsa_pem = *rsa->spki_pem();
    CHECK_EQ(rsa_pem, k.at("rsa_spki"));
    auto rsa1 = PublicKey::from_pem(k.at("rsa_pkcs1"));
    REQUIRE(rsa1.has_value());
    CHECK(*rsa1->spki_der() == *rsa->spki_der());
    auto small = PublicKey::from_pem(k.at("rsa1024_spki"));
    REQUIRE(small.has_value());
    CHECK_EQ(small->bits(), std::size_t{1024});
    for (const char* name : {"ec_pkcs8", "ec_sec1"}) {
        auto priv = EcPrivateKey::from_pem(k.at(name));
        REQUIRE(priv.has_value());
        CHECK(*priv->public_key()->spki_der() == *ec->spki_der());
    }
    CHECK(!EcPrivateKey::from_pem(k.at("ec_spki")).has_value());
    CHECK(!PublicKey::from_pem(k.at("ec_pkcs8")).has_value());
}

TEST(sig_python_signatures_verify) {
    const auto& f = fixture();
    REQUIRE(f.sigs.size() == 60);
    const auto ec = *PublicKey::from_pem(f.keys.at("ec_spki"));
    const auto rsa = *PublicKey::from_pem(f.keys.at("rsa_spki"));
    testutil::Prng rng{5};
    for (const auto& [alg, msg_hex, sig_hex] : f.sigs) {
        const Bytes msg = hex(msg_hex), sig = hex(sig_hex);
        Bytes other_msg = msg;
        other_msg.push_back(std::byte{0});
        if (alg == "ecdsa_der") {
            CHECK(ec.verify_ecdsa_sha256(msg, sig).has_value());
            CHECK(!ec.verify_ecdsa_sha256(other_msg, sig).has_value());
            CHECK(!ec.verify_ecdsa_sha256(msg, flip(sig, 8 * 8 + rng.below(8 * (sig.size() - 8)))).has_value());
            CHECK(!rsa.verify_ecdsa_sha256(msg, sig).has_value());   // wrong key type
            auto raw = der::ecdsa_der_to_raw(sig, 32);
            REQUIRE(raw.has_value());
            CHECK(ec.verify_ecdsa_sha256_raw(msg, *raw).has_value());
            CHECK(*der::ecdsa_raw_to_der(*raw) == sig);
        } else if (alg == "rsa_pkcs1") {
            CHECK(rsa.verify_rsa_pkcs1_sha256(msg, sig).has_value());
            CHECK(!rsa.verify_rsa_pss_sha256(msg, sig).has_value());
            CHECK(!rsa.verify_rsa_pkcs1_sha256(other_msg, sig).has_value());
            CHECK(!rsa.verify_rsa_pkcs1_sha256(msg, flip(sig, rng.below(sig.size() * 8))).has_value());
            CHECK(!ec.verify_rsa_pkcs1_sha256(msg, sig).has_value());
        } else {
            CHECK(alg == "rsa_pss");
            CHECK(rsa.verify_rsa_pss_sha256(msg, sig).has_value());
            CHECK(!rsa.verify_rsa_pkcs1_sha256(msg, sig).has_value());
            CHECK(!rsa.verify_rsa_pss_sha256(other_msg, sig).has_value());
            CHECK(!rsa.verify_rsa_pss_sha256(msg, flip(sig, rng.below(sig.size() * 8))).has_value());
        }
    }
}

TEST(sig_generate_sign_export_round_trip) {
    auto k = EcPrivateKey::generate_p256();
    REQUIRE(k.has_value());
    auto pub = k->public_key();
    REQUIRE(pub.has_value());
    const auto msg = as_bytes("licence: astrala pro, seats=5");
    auto sig = k->sign_ecdsa_sha256(msg);
    REQUIRE(sig.has_value());
    CHECK(pub->verify_ecdsa_sha256(msg, *sig).has_value());
    auto raw = k->sign_ecdsa_sha256_raw(msg);
    REQUIRE(raw.has_value() && raw->size() == 64);
    CHECK(pub->verify_ecdsa_sha256_raw(msg, *raw).has_value());
    auto pem = k->pkcs8_pem();
    REQUIRE(pem.has_value());
    auto again = EcPrivateKey::from_pem(*pem);
    REQUIRE(again.has_value());
    CHECK(*again->public_key()->spki_der() == *pub->spki_der());
    CHECK(pub->verify_ecdsa_sha256(msg, *again->sign_ecdsa_sha256(msg)).has_value());
    // A private key whose embedded public point belongs to another key is refused (pairwise check).
    auto other = EcPrivateKey::generate_p256();
    auto der8 = again->pkcs8_der();
    REQUIRE(der8.has_value());
    Bytes mixed(der8->view().begin(), der8->view().end());
    const Bytes other_point = [&] {
        Bytes spki = *other->public_key()->spki_der();
        return Bytes(spki.end() - 65, spki.end());
    }();
    std::copy(other_point.begin(), other_point.end(), mixed.end() - 65);
    CHECK(!EcPrivateKey::from_pem(der::to_pem("PRIVATE KEY", mixed)).has_value());
}

TEST(sig_rejects_bad_keys) {
    const auto& k = fixture().keys;
    Bytes point = hex(k.at("ec_x963"));
    point[64] ^= std::byte{1};   // off the curve
    CHECK(!PublicKey::ec_p256_from_x963(point).has_value());
    CHECK(!PublicKey::ec_p256_from_x963(ByteView(point).first(64)).has_value());
    Bytes compressed = hex(k.at("ec_x963"));
    compressed[0] = std::byte{0x02};
    CHECK(!PublicKey::ec_p256_from_x963(compressed).has_value());
    CHECK(!PublicKey::rsa_from_components(Bytes(128, std::byte{0xff}), hex("010001")).has_value() == false);   // 1024-bit odd: accepted
    CHECK(!PublicKey::rsa_from_components(Bytes(64, std::byte{0xff}), hex("010001")).has_value());            // 512 bits
    CHECK(!PublicKey::rsa_from_components(Bytes(256, std::byte{0xfe}), hex("010001")).has_value());           // even modulus
    CHECK(!PublicKey::rsa_from_components(Bytes(256, std::byte{0xff}), hex("010000")).has_value());           // even exponent
    CHECK(!PublicKey::rsa_from_components(Bytes(256, std::byte{0xff}), hex("01")).has_value());
}

// fixtures/ecdsa_cpp.tsv: a C++-made P-256 SPKI PEM and 30 C++ signatures that Python cryptography loaded and
// verified on 2026-12-10. They verify here, and a fresh key's PEM and DER signatures have the same encoding
// (identical PEM framing and SPKI prefix; X9.62 DER signatures). (Replaces check_cpp_outputs.py.)
TEST(sig_cpp_golden_signatures) {
    const auto rows = testutil::read_tsv("ecdsa_cpp.tsv");
    REQUIRE(rows.size() == 31);
    const std::string golden_pem = to_string(hex(rows[0][0]));
    auto pub = PublicKey::from_pem(golden_pem);
    REQUIRE(pub.has_value());
    CHECK_EQ(*pub->spki_pem(), golden_pem);
    for (std::size_t i = 1; i < rows.size(); ++i) {
        REQUIRE(rows[i].size() == 2);
        const Bytes msg = rows[i][0] == "-" ? Bytes{} : hex(rows[i][0]);
        CHECK(pub->verify_ecdsa_sha256(msg, hex(rows[i][1])).has_value());
        CHECK(!pub->verify_ecdsa_sha256(as_bytes("other"), hex(rows[i][1])).has_value());
    }
    auto k = *EcPrivateKey::generate_p256();
    const std::string pem = *k.public_key()->spki_pem();
    CHECK_EQ(pem.size(), golden_pem.size());
    const Bytes der_new = der::parse_pem(pem)->der, der_old = der::parse_pem(golden_pem)->der;
    REQUIRE(der_new.size() == der_old.size());
    CHECK(std::ranges::equal(ByteView(der_new).first(27), ByteView(der_old).first(27)));   // SPKI header + 0x04
    for (int i = 0; i < 10; ++i) {
        const Bytes msg = *random_bytes(static_cast<std::size_t>(i) * 7);
        const Bytes sig = *k.sign_ecdsa_sha256(msg);
        CHECK(der::ecdsa_der_to_raw(sig, 32).has_value());
        CHECK(k.public_key()->verify_ecdsa_sha256(msg, sig).has_value());
    }
}

// Hostile DER/PEM: truncation at every offset, oversized lengths and a fixed-seed mutation loop.
TEST(der_pem_hostile_inputs) {
    const auto& k = fixture().keys;
    std::vector<std::string> pems = {k.at("ec_spki"), k.at("rsa_spki"), k.at("ec_pkcs8"), k.at("ec_sec1"), k.at("rsa_pkcs1")};
    for (const auto& pem : pems) {
        const Bytes der_bytes = der::parse_pem(pem)->der;
        for (std::size_t cut = 0; cut < der_bytes.size(); ++cut) {
            const ByteView t = ByteView(der_bytes).first(cut);
            CHECK(!der::parse_spki(t).has_value());
            CHECK(!der::parse_pkcs8(t).has_value());
            CHECK(!der::parse_sec1(t).has_value());
            CHECK(!PublicKey::from_spki_der(t).has_value());
        }
        for (std::size_t cut = 0; cut + 1 < pem.size(); ++cut) {
            // a PEM cut anywhere is refused (whitespace-only trims excepted)
            const std::string t = pem.substr(0, cut);
            if (auto p = der::parse_pem(t)) CHECK(false);
        }
    }
    // length forms: indefinite, non-minimal, overlong, beyond data
    for (const char* h : {"3080", "308100", "30820001" "00", "3085000000000100", "30ff", "3003020101ff", "1f0100", "300402"}) {
        CHECK(!der::parse_spki(hex(h)).has_value());
    }
    const Bytes sig_ok = hex("3006020101020101");
    CHECK(der::ecdsa_der_to_raw(sig_ok, 32).has_value());
    for (const char* h : {"30060201010201", "300602010102010100", "3007020200010201 01", "3006020181020101", "300602010002 0101",
                          "3006020101020101" "00", "310602010102 0101", "3027022100" "ff"}) {
        CHECK(!der::ecdsa_der_to_raw(hex(h), 32).has_value());
    }
    CHECK(!der::parse_pem(std::string(der::kMaxPemInput + 1, 'A')).has_value());
    CHECK(!der::parse_pem("-----BEGIN PUBLIC KEY-----\nAAAA\n-----END PRIVATE KEY-----").has_value());
    CHECK(!der::parse_pem("-----BEGIN PUBLIC KEY-----\nAA AA\n-----END PUBLIC KEY-----").has_value());
    CHECK(!der::parse_pem("junk-----BEGIN PUBLIC KEY-----\nAAAA\n-----END PUBLIC KEY-----").has_value());
    CHECK(der::parse_pem("\r\n-----BEGIN X-----\r\nAAAA\r\n-----END X-----\r\n").has_value());
    testutil::Prng rng{1234};
    int iterations = 0;
    for (const auto& pem : pems) {
        const std::string der_s = to_string(der::parse_pem(pem)->der);
        for (int i = 0; i < 1500; ++i, ++iterations) {
            const std::string m = testutil::mutate(der_s, rng);
            (void)der::parse_spki(as_bytes(m));
            (void)der::parse_pkcs8(as_bytes(m));
            (void)der::parse_sec1(as_bytes(m));
            (void)der::parse_rsa_public(as_bytes(m));
            (void)der::ecdsa_der_to_raw(as_bytes(m), 32);
            (void)PublicKey::from_spki_der(as_bytes(m));
            if (i % 10 == 0) {
                (void)PublicKey::from_pem(testutil::mutate(pem, rng));
                (void)EcPrivateKey::from_pem(testutil::mutate(pem, rng));
            }
        }
    }
    CHECK_EQ(iterations, 7500);
}

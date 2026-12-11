// PEM parsing and the in-memory identity: accepted forms, refused forms, hostile inputs.
#include <cstdint>
#include <string>

#include "astrala/crypto/der.hpp"
#include "astrala/tls/pem.hpp"
#include "astrala/tls/tls.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::tls;
using testing::ensure_certs;
using testing::read_text;
using testing::scratch;

namespace {

#if ASTRALA_WINDOWS
// openssl.exe writes its PEM files with CRLF line ends on Windows; the tests below build their own variants from LF.
std::string f(const char* name) {
    std::string s = read_text(scratch() / name);
    std::erase(s, '\r');
    return s;
}
#else
std::string f(const char* name) { return read_text(scratch() / name); }
#endif

bool has(const Error& e, std::string_view needle) { return e.message.find(needle) != std::string::npos; }

// xorshift64*, fixed seed: the same mutations on every run.
struct Prng {
    std::uint64_t s = 0x9E3779B97F4A7C15ULL;
    std::uint64_t next() noexcept {
        s ^= s >> 12U;
        s ^= s << 25U;
        s ^= s >> 27U;
        return s * 2685821657736338717ULL;
    }
    std::size_t below(std::size_t n) noexcept { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

std::string mutate(std::string s, Prng& r) {
    const std::size_t edits = 1 + r.below(4);
    for (std::size_t i = 0; i < edits; ++i) {
        const auto op = r.below(4);
        const auto at = r.below(s.size() + 1);
        if (op == 0 && at < s.size()) s[at] = static_cast<char>(r.next() & 0xFFU);                // replace
        else if (op == 1) s.insert(s.begin() + static_cast<std::ptrdiff_t>(at), static_cast<char>(r.next() & 0xFFU));   // insert
        else if (op == 2 && at < s.size()) s.erase(at, 1 + r.below(8));                           // delete
        else if (op == 3 && at < s.size()) s[at] = "ABCD+/=\n-:"[r.below(10)];                    // base64-ish
    }
    return s;
}

}   // namespace

TEST(pem_accepts_rsa_pkcs8_and_pkcs1) {
    ensure_certs();
    for (const char* key : {"rsa.key", "rsa_trad.key"}) {
        auto k = pem::parse_private_key(f(key));
        REQUIRE(k.has_value());
        CHECK(k->type == pem::KeyType::rsa);
        CHECK_EQ(k->bits, std::size_t{2048});
        auto id = Identity::from_pem(f("rsa.crt"), f(key));
        if (!id) std::fputs(id.error().message.c_str(), stderr);
        REQUIRE(id.has_value());
        CHECK((*id)->key_type() == pem::KeyType::rsa);
        CHECK_EQ((*id)->chain_length(), std::size_t{1});
    }
}

TEST(pem_accepts_ec_pkcs8_and_sec1_with_chain) {
    ensure_certs();
    for (const char* key : {"ec.key", "ec_sec1.key"}) {
        auto k = pem::parse_private_key(f(key));
        REQUIRE(k.has_value());
        CHECK(k->type == pem::KeyType::ec);
        CHECK_EQ(k->bits, std::size_t{256});
        auto id = Identity::from_pem(f("ec_chain.crt"), f(key));
        if (!id) std::fputs(id.error().message.c_str(), stderr);
        REQUIRE(id.has_value());
        CHECK_EQ((*id)->chain_length(), std::size_t{2});
    }
    // a combined file (key and chain together) works for both arguments
    const std::string combined = f("ec_sec1.key") + "\nsome text openssl leaves\n" + f("ec_chain.crt");
    CHECK(Identity::from_pem(combined, combined).has_value());
    // EC PARAMETERS block before the key (openssl ecparam -genkey without -noout)
    const std::string params = "-----BEGIN EC PARAMETERS-----\nBggqhkjOPQMBBw==\n-----END EC PARAMETERS-----\n";
    CHECK(Identity::from_pem(f("ec_chain.crt"), params + f("ec_sec1.key")).has_value());
    // CRLF line ends
    std::string crlf;
    for (char c : f("ec.key")) {
        if (c == '\n') crlf += '\r';
        crlf += c;
    }
    CHECK(Identity::from_pem(f("ec_chain.crt"), crlf).has_value());
}

TEST(pem_ec_key_without_public_point_uses_certificate) {
    ensure_certs();
    // Rebuild the SEC1 key without its [1] public key: version, d, [0] curve only.
    auto k = pem::parse_private_key(f("ec_sec1.key"));
    REQUIRE(k.has_value());
    REQUIRE(k->data.size() == 32);
    const auto d = k->data.view();
    std::string der;
    der += '\x30';
    der += static_cast<char>(3 + 2 + 32 + 2 + 10);
    der += std::string("\x02\x01\x01\x04\x20", 5);
    for (auto b : d) der += static_cast<char>(b);
    der += std::string("\xA0\x0A\x06\x08\x2A\x86\x48\xCE\x3D\x03\x01\x07", 12);
    const std::string pem_text = crypto::der::to_pem("EC PRIVATE KEY", crypto::as_bytes(der));
    auto nopoint = pem::parse_private_key(pem_text);
    REQUIRE(nopoint.has_value());
    CHECK(nopoint->ec_public_point.empty());
    CHECK(Identity::from_pem(f("ec_chain.crt"), pem_text).has_value());
    // ...and with another certificate it is refused by the signature check
    auto wrong = Identity::from_pem(f("rsa.crt"), pem_text);
    CHECK(!wrong.has_value());
}

TEST(pem_refuses_mismatch_order_encrypted) {
    ensure_certs();
    auto mismatch = Identity::from_pem(f("rsa.crt"), f("other.key"));
    REQUIRE(!mismatch.has_value());
    CHECK(has(mismatch.error(), "does not belong"));
    auto type_mismatch = Identity::from_pem(f("rsa.crt"), f("ec.key"));
    REQUIRE(!type_mismatch.has_value());
    CHECK(has(type_mismatch.error(), "does not belong"));
    auto reversed = Identity::from_pem(f("ec_chain_reversed.crt"), f("ec.key"));
    REQUIRE(!reversed.has_value());
    CHECK(has(reversed.error(), "not in order") || has(reversed.error(), "does not belong"));
    // an unrelated certificate after the leaf
    auto unrelated = Identity::from_pem(f("ec.crt") + f("rsa.crt"), f("ec.key"));
    REQUIRE(!unrelated.has_value());
    CHECK(has(unrelated.error(), "not in order"));
    for (const char* enc : {"rsa_enc_pkcs8.key", "rsa_enc_trad.key"}) {
        auto e = Identity::from_pem(f("rsa.crt"), f(enc));
        REQUIRE(!e.has_value());
        CHECK(has(e.error(), "encrypted"));
    }
    CHECK(has(Identity::from_pem(f("rsa.crt"), "").error(), "no PRIVATE KEY"));
    CHECK(has(Identity::from_pem("", f("rsa.key")).error(), "no CERTIFICATE"));
    CHECK(has(Identity::from_pem(f("rsa.crt"), f("rsa.key") + f("other.key")).error(), "more than one"));
    // Ed25519 is refused with a reason
    const std::string ed = "-----BEGIN PRIVATE KEY-----\nMC4CAQAwBQYDK2VwBCIEIF7Q7oAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n-----END PRIVATE KEY-----\n";
    auto ed_r = pem::parse_private_key(ed);
    REQUIRE(!ed_r.has_value());
    CHECK(has(ed_r.error(), "Ed25519"));
}

TEST(pem_files_and_limits) {
    ensure_certs();
    auto ok = Identity::from_files(scratch() / "rsa.crt", scratch() / "rsa.key");
    CHECK(ok.has_value());
    auto missing = Identity::from_files(scratch() / "nope.crt", scratch() / "rsa.key");
    REQUIRE(!missing.has_value());
    CHECK(has(missing.error(), "nope.crt"));
    // too many certificates
    std::string many;
    for (std::size_t i = 0; i <= pem::kMaxChainCertificates; ++i) many += f("rsa.crt");
    CHECK(!pem::parse_certificates(many).has_value());
    // oversized text
    CHECK(!pem::parse_certificates(std::string(pem::kMaxPemFileBytes + 1, 'x')).has_value());
    // a header inside a certificate body
    std::string hdr = f("rsa.crt");
    hdr.insert(hdr.find('\n') + 1, "Proc-Type: 4,ENCRYPTED\n");
    CHECK(!pem::parse_certificates(hdr).has_value());
    // a BEGIN without END
    CHECK(!pem::parse_certificates("-----BEGIN CERTIFICATE-----\nAAAA\n").has_value());
}

TEST(pem_truncated_at_every_offset) {
    ensure_certs();
    const std::string cert = f("ec_chain.crt"), key = f("ec_sec1.key"), rsa_key = f("rsa_trad.key");
    std::size_t accepted = 0;
    for (std::size_t i = 0; i < cert.size(); ++i) {
        auto c = pem::parse_certificates(std::string_view(cert).substr(0, i));
        if (c) ++accepted;   // a prefix holding the whole first block parses; that is fine
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        auto id = Identity::from_pem(cert, std::string_view(key).substr(0, i));
        CHECK(!id.has_value() || i + 1 >= key.size());
    }
    for (std::size_t i = 0; i < rsa_key.size(); i += 3) (void)pem::parse_private_key(std::string_view(rsa_key).substr(0, i));
    for (std::size_t i = 0; i < cert.size(); i += 7) (void)Identity::from_pem(std::string_view(cert).substr(0, i), key);
    CHECK(accepted > 0);
}

TEST(pem_mutation_loop) {
    ensure_certs();
    const std::string samples[] = {f("ec_chain.crt"), f("ec_sec1.key"), f("ec.key"), f("rsa_trad.key"), f("rsa.key"), f("rsa.crt")};
    const std::string cert = f("ec_chain.crt"), key = f("ec.key");
    Prng r;
    constexpr int kIterations = 4000;
    int parsed = 0;
    for (int i = 0; i < kIterations; ++i) {
        const std::string& base = samples[static_cast<std::size_t>(i) % std::size(samples)];
        const std::string m = mutate(base, r);
        auto c = pem::parse_certificates(m);
        auto k = pem::parse_private_key(m);
        if (c || k) ++parsed;
        if (i % 8 == 0) {   // through Security.framework as well
            (void)Identity::from_pem(m, key);
            (void)Identity::from_pem(cert, m);
        }
    }
    CHECK(parsed > 0);
}

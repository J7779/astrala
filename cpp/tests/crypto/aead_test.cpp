// AES-256-GCM, the vault blob and the export container.
#include <cstdlib>
#include <algorithm>
#include <filesystem>
#include <fstream>

#include "astrala/crypto/aead.hpp"
#include "astrala/crypto/export_envelope.hpp"
#include "astrala/crypto/hash.hpp"
#include "test.hpp"
#include "util.hpp"
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#endif

using namespace astrala::crypto;
using testutil::hex;
using testutil::tohex;

namespace {
Bytes unhex_or_empty(const std::string& s) { return s == "-" ? Bytes{} : hex(s); }

std::filesystem::path scratch() {
    // .test-data/cpp-crypto/ under the repository (the fixtures folder is cpp/tests/crypto/fixtures).
    auto p = std::filesystem::path(ASTRALA_CRYPTO_FIXTURES).parent_path().parent_path().parent_path().parent_path() /
             ".test-data" / "cpp-crypto";
    std::filesystem::create_directories(p);
    return p;
}

Bytes read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return to_bytes(s);
}

Bytes pattern(std::size_t n) {   // the plaintext make_fixtures.py writes: (i*7+3) % 251
    Bytes b(n);
    for (std::size_t i = 0; i < n; ++i) b[i] = static_cast<std::byte>((i * 7 + 3) % 251);
    return b;
}

constexpr std::string_view kExportPw = "export p\xc3\xa4ssword";
}   // namespace

// McGrew & Viega, "The Galois/Counter Mode of Operation (GCM)", test cases 13-16 (AES-256), as republished in
// the NIST GCM validation examples. Confirmed against Python cryptography AESGCM before being written down.
TEST(gcm_mcgrew_viega_vectors_13_to_16) {
    const Bytes zero32(32), zero12(12), zero16(16);
    auto g0 = Aes256Gcm::create(zero32);
    REQUIRE(g0.has_value());
    CHECK_EQ(tohex(*g0->seal(zero12, {}, {})), "530f8afbc74536b9a963b4f1c4cb738b");                        // TC13
    CHECK_EQ(tohex(*g0->seal(zero12, zero16, {})), "cea7403d4d606b6e074ec5d3baf39d18d0d1c8a799996bf0265b98b5d48ab919");   // TC14
    const Bytes k = hex("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
    const Bytes iv = hex("cafebabefacedbaddecaf888");
    const Bytes p = hex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255");
    auto g = Aes256Gcm::create(k);
    REQUIRE(g.has_value());
    CHECK_EQ(tohex(*g->seal(iv, p, {})),   // TC15
             "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662898015ad"
             "b094dac5d93471bdec1a502270e3cc6c");
    const Bytes a = hex("feedfacedeadbeeffeedfacedeadbeefabaddad2");
    const auto sealed = *g->seal(iv, ByteView(p).first(60), a);   // TC16
    CHECK_EQ(tohex(sealed),
             "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662"
             "76fc6ece0f4e1768cddf8853bb2d551b");
    auto opened = g->open(iv, sealed, a);
    REQUIRE(opened.has_value());
    CHECK_EQ(tohex(opened->view()), tohex(ByteView(p).first(60)));
}

TEST(gcm_failures_wrong_key_tag_aad_nonce) {
    const Bytes k = hex("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
    const Bytes iv = hex("cafebabefacedbaddecaf888");
    const Bytes aad = to_bytes("aad");
    auto g = *Aes256Gcm::create(k);
    const Bytes sealed = *g.seal(iv, as_bytes("attack at dawn"), aad);
    CHECK(g.open(iv, sealed, aad).has_value());
    CHECK(!g.open(iv, sealed, as_bytes("aae")).has_value());
    CHECK(!g.open(iv, sealed, {}).has_value());
    Bytes k2 = k;
    k2[31] ^= std::byte{1};
    CHECK(!Aes256Gcm::create(k2)->open(iv, sealed, aad).has_value());
    Bytes iv2 = iv;
    iv2[0] ^= std::byte{0x80};
    CHECK(!g.open(iv2, sealed, aad).has_value());
    for (std::size_t bit = 0; bit < sealed.size() * 8; ++bit) {   // every single-bit change of ciphertext or tag
        Bytes m = sealed;
        m[bit / 8] ^= static_cast<std::byte>(1u << (bit % 8));
        auto r = g.open(iv, m, aad);
        CHECK(!r.has_value() && r.error().code == "auth");
    }
    for (std::size_t cut = 0; cut < sealed.size(); ++cut) CHECK(!g.open(iv, ByteView(sealed).first(cut), aad).has_value());
    CHECK(!Aes256Gcm::create(ByteView(k).first(16)).has_value());
    CHECK(!g.seal(ByteView(iv).first(8), {}, {}).has_value());
}

// GF(2^128) multiplication: H·1 == H where 1 is the SP 800-38D element 0x80 00..00; and commutativity.
TEST(gcm_gf128_identity_and_commutativity) {
    std::array<std::byte, 16> one{};
    one[0] = std::byte{0x80};
    const Bytes hb = hex("66e94bd4ef8a2c3b884cfa59ca342b2e");
    std::array<std::byte, 16> h{};
    std::ranges::copy(hb, h.begin());
    auto x = one;
    detail::gf128_mul(x, h);
    CHECK(x == h);
    testutil::Prng rng{7};
    for (int i = 0; i < 200; ++i) {
        std::array<std::byte, 16> a{}, b{};
        for (auto& v : a) v = static_cast<std::byte>(rng.next() & 0xFF);
        for (auto& v : b) v = static_cast<std::byte>(rng.next() & 0xFF);
        auto ab = a;
        detail::gf128_mul(ab, b);
        auto ba = b;
        detail::gf128_mul(ba, a);
        CHECK(ab == ba);
    }
}

// 200 random (key, nonce, aad, plaintext) cases sealed by Python cryptography AESGCM (fixtures/aesgcm_py.tsv).
TEST(gcm_python_cross_check) {
    const auto rows = testutil::read_tsv("aesgcm_py.tsv");
    REQUIRE(rows.size() >= 200);
    for (const auto& r : rows) {
        REQUIRE(r.size() == 5);
        const Bytes key = hex(r[0]), nonce = hex(r[1]), aad = unhex_or_empty(r[2]), pt = unhex_or_empty(r[3]), ct = hex(r[4]);
        auto g = Aes256Gcm::create(key);
        REQUIRE(g.has_value());
        CHECK_EQ(tohex(*g->seal(nonce, pt, aad)), r[4]);
        auto back = g->open(nonce, ct, aad);
        REQUIRE(back.has_value());
        CHECK_EQ(tohex(back->view()), tohex(pt));
    }
}

TEST(vault_blob_round_trip_and_binding) {
    const Bytes key = *random_bytes(32);
    const auto aad = as_bytes("astrala-vault:v1:user:u_1:API_TOKEN");
    const Bytes blob = *vault_seal(key, as_bytes("s3cret"), aad);
    CHECK_EQ(blob.size(), std::size_t{12 + 6 + 16});
    CHECK_EQ(to_string(vault_open(key, blob, aad)->view()), "s3cret");
    CHECK(!vault_open(key, blob, as_bytes("astrala-vault:v1:user:u_2:API_TOKEN")).has_value());
    CHECK(!vault_open(key, ByteView(blob).first(27), aad).has_value());
    CHECK(*vault_seal(key, as_bytes("x"), aad) != *vault_seal(key, as_bytes("x"), aad));   // fresh nonce each time
}

// Python dataops.encrypt_file outputs (fixtures/export_py_*.zip.enc) decrypt in C++.
TEST(export_reads_python_containers) {
    for (const auto& r : testutil::read_tsv("export_py.tsv")) {
        REQUIRE(r.size() == 3);
        const Bytes enc = to_bytes(testutil::read_fixture(r[0]));
        REQUIRE(!enc.empty());
        auto plain = decrypt_export(enc, kExportPw);
        REQUIRE(plain.has_value());
        CHECK_EQ(std::to_string(plain->size()), r[1]);
        CHECK_EQ(tohex(sha256(ByteView(*plain))), r[2]);
        CHECK(*plain == pattern(plain->size()));
        auto wrong = decrypt_export(enc, "wrong");
        REQUIRE(!wrong.has_value());
        CHECK_EQ(wrong.error().message, std::string("Wrong password, or the backup is damaged."));
        // the same through the file API
        const auto out = scratch() / "py-export.zip";
        REQUIRE(decrypt_export_file(std::filesystem::path(ASTRALA_CRYPTO_FIXTURES) / r[0], out, kExportPw).has_value());
        CHECK(read_file(out) == *plain);
#if ASTRALA_WINDOWS
        CHECK(astrala::test::win::owner_only(out));   // 0600 on Windows: a protected DACL for the owner (and SYSTEM) only
#else
        CHECK((std::filesystem::status(out).permissions() & std::filesystem::perms::all) ==
              (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif
        std::filesystem::remove(out);
    }
}

TEST(export_round_trip_sizes_and_limits) {
    for (const std::size_t n : {std::size_t{0}, std::size_t{1}, kExportChunk - 1, kExportChunk, kExportChunk + 1, 2 * kExportChunk}) {
        const Bytes plain = pattern(n);
        auto enc = encrypt_export(plain, "pw");
        REQUIRE(enc.has_value());
        const std::size_t chunks = n == 0 ? 1 : (n + kExportChunk - 1) / kExportChunk;
        CHECK_EQ(enc->size(), kExportHeaderSize + n + chunks * kGcmTagSize);
        auto dec = decrypt_export(*enc, "pw");
        REQUIRE(dec.has_value());
        CHECK(*dec == plain);
        if (n > 1) CHECK(!decrypt_export(*enc, "pw", n - 1).has_value());   // limit 0 = unlimited
        CHECK(decrypt_export(*enc, "pw", n == 0 ? 1 : n).has_value());
    }
    CHECK(!encrypt_export({}, "").has_value());
    CHECK(!decrypt_export(*encrypt_export({}, "pw"), "").has_value());
}

TEST(export_detects_truncation_reorder_append_and_bad_headers) {
    const Bytes plain = pattern(2 * kExportChunk + 10);
    const Bytes enc = *encrypt_export(plain, "pw");
    // truncation at chunk boundaries and inside chunks
    for (const std::size_t cut : {kExportHeaderSize, kExportHeaderSize + kExportSealedChunk, kExportHeaderSize + 2 * kExportSealedChunk,
                                  kExportHeaderSize + 5, enc.size() - 1}) {
        CHECK(!decrypt_export(ByteView(enc).first(cut), "pw").has_value());
    }
    // appended data
    Bytes more = enc;
    more.push_back(std::byte{0});
    CHECK(!decrypt_export(more, "pw").has_value());
    // swapped chunks 0 and 1
    Bytes swapped = enc;
    std::swap_ranges(swapped.begin() + kExportHeaderSize, swapped.begin() + kExportHeaderSize + kExportSealedChunk,
                     swapped.begin() + kExportHeaderSize + kExportSealedChunk);
    CHECK(!decrypt_export(swapped, "pw").has_value());
    // header: every byte flipped is refused (magic, params, salt and prefix are all authenticated or checked)
    for (std::size_t i = 0; i < kExportHeaderSize; ++i) {
        Bytes m = enc;
        m[i] ^= std::byte{0x01};
        CHECK(!decrypt_export(ByteView(m).first(kExportHeaderSize + kExportSealedChunk), "pw").has_value());
    }
    // hostile parameters are refused before any derivation
    Bytes hostile = enc;
    hostile[13] = std::byte{0x7f};   // n = 0x7f008000
    auto r = decrypt_export(hostile, "pw");
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().message, std::string("The archive's key-derivation settings are out of range."));
    Bytes rbig = enc;
    rbig[17] = std::byte{200};   // r = 200
    CHECK(!decrypt_export(rbig, "pw").has_value());
    CHECK(!decrypt_export(to_bytes("ASTRALA-ENC2\n"), "pw").has_value());
    CHECK(!is_encrypted_export(as_bytes("PK\x03\x04")));
    // a deterministic sealer reproduces Python's byte layout
    std::array<std::byte, 16> salt{};
    std::array<std::byte, 7> prefix{};
    auto s = ExportSealer::create_with("pw", salt, prefix, {1024, 8, 1});
    REQUIRE(s.has_value());
    CHECK_EQ(tohex(s->header()), tohex(as_bytes("ASTRALA-ENC1\n")) + "000004000801" + std::string(46, '0'));
    CHECK(!s->seal_chunk(Bytes(10), false).has_value());   // non-last chunks must be full
    CHECK(s->seal_chunk(Bytes(10), true).has_value());
    CHECK(!s->seal_chunk(Bytes(10), true).has_value());    // nothing after the last chunk
}

// The C++ writer makes byte-identical containers to Python dataops.encrypt_file: each Python container
// (fixtures/export_py_*.zip.enc) is re-sealed with its own header's scrypt parameters, salt and nonce prefix.
// (Replaces the C++ -> Python cross-check check_cpp_outputs.py, 2026-12-10.)
TEST(export_writes_python_identical_containers) {
    for (const auto& r : testutil::read_tsv("export_py.tsv")) {
        REQUIRE(r.size() == 3);
        const Bytes py = to_bytes(testutil::read_fixture(r[0]));
        REQUIRE(py.size() >= kExportHeaderSize);
        const ByteView h(py.data(), kExportHeaderSize);
        CHECK_EQ(to_string(h.first(kExportMagic.size())), std::string(kExportMagic));
        std::uint64_t n = 0;
        for (std::size_t i = 13; i < 17; ++i) n = (n << 8) | std::to_integer<std::uint64_t>(h[i]);
        const ScryptParams prm{n, std::to_integer<std::uint32_t>(h[17]), std::to_integer<std::uint32_t>(h[18])};
        std::array<std::byte, kExportSaltSize> salt{};
        std::array<std::byte, kExportPrefixSize> prefix{};
        std::ranges::copy(h.subspan(19, kExportSaltSize), salt.begin());
        std::ranges::copy(h.subspan(19 + kExportSaltSize, kExportPrefixSize), prefix.begin());
        auto s = ExportSealer::create_with(kExportPw, salt, prefix, prm);
        REQUIRE(s.has_value());
        Bytes out(s->header().begin(), s->header().end());
        const Bytes plain = pattern(static_cast<std::size_t>(std::stoull(r[1])));
        std::size_t off = 0;
        do {
            const std::size_t take = std::min(kExportChunk, plain.size() - off);
            const bool last = off + take == plain.size();
            auto sealed = s->seal_chunk(ByteView(plain).subspan(off, take), last);
            REQUIRE(sealed.has_value());
            out.insert(out.end(), sealed->begin(), sealed->end());
            off += take;
            if (last) break;
        } while (true);
        CHECK(out == py);
    }
}

// Mutation loop over a small container (cheap n = 2^10 so every iteration can run the KDF): never crashes,
// never yields plaintext other than the original.
TEST(export_container_mutation_loop) {
    std::array<std::byte, 16> salt{};
    std::array<std::byte, 7> prefix{};
    salt[0] = std::byte{9};
    auto s = ExportSealer::create_with("pw", salt, prefix, {1024, 1, 1});
    REQUIRE(s.has_value());
    Bytes enc(s->header().begin(), s->header().end());
    const Bytes plain = pattern(300);
    const Bytes body = *s->seal_chunk(plain, true);
    enc.insert(enc.end(), body.begin(), body.end());
    REQUIRE(decrypt_export(enc, "pw").has_value());
    for (std::size_t cut = 0; cut < enc.size(); ++cut) CHECK(!decrypt_export(ByteView(enc).first(cut), "pw").has_value());
    testutil::Prng rng{4242};
    const std::string base = to_string(enc);
    int iterations = 0, wrong = 0;
    for (; iterations < 2000; ++iterations) {
        const std::string m = testutil::mutate(base, rng);
        if (auto r = decrypt_export(as_bytes(m), "pw"); r && *r != plain) ++wrong;
    }
    CHECK_EQ(wrong, 0);
    CHECK_EQ(iterations, 2000);
}

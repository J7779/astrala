// Ed25519 verification: RFC 8032 §7.1 vectors and the Python cryptography cross-check fixture.
#include "astrala/crypto/ed25519.hpp"
#include "astrala/crypto/hash.hpp"
#include "test.hpp"
#include "util.hpp"

using namespace astrala::crypto;
using testutil::hex;

// RFC 8032 §7.1 TEST 1, TEST 2, TEST 3 and TEST SHA(abc). (TEST 1024's 1023-byte message is not reproduced here.)
TEST(ed25519_rfc8032_vectors) {
    struct V { const char* pk; std::string msg; const char* sig; };
    const V vs[] = {
        {"d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
        {"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
        {"fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
        {"ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf", testutil::tohex(sha512(std::string_view("abc"))),
         "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b58909351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704"},
    };
    for (const auto& v : vs) {
        const Bytes pk = hex(v.pk), msg = hex(v.msg), sig = hex(v.sig);
        CHECK(ed25519_verify(pk, msg, sig));
        for (std::size_t bit = 0; bit < 512; bit += 7) {
            Bytes s = sig;
            s[bit / 8] ^= static_cast<std::byte>(1u << (bit % 8));
            CHECK(!ed25519_verify(pk, msg, s));
        }
        Bytes m2 = msg;
        m2.push_back(std::byte{0});
        CHECK(!ed25519_verify(pk, m2, sig));
        CHECK(!ed25519_verify(ByteView(pk).first(31), msg, sig));
        CHECK(!ed25519_verify(pk, msg, ByteView(sig).first(63)));
    }
}

// 200 random keys/messages signed by Python cryptography, each with one flipped bit in message, signature and
// key, plus edge encodings (fixtures/ed25519_py.tsv). C++ must agree with Python on every ordinary row and must
// never accept what Python refuses; on the edge rows (small-order / non-canonical keys) C++ is stricter.
TEST(ed25519_python_cross_check) {
    const auto rows = testutil::read_tsv("ed25519_py.tsv");
    REQUIRE(rows.size() > 800);
    std::size_t valid = 0, invalid = 0, stricter = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        REQUIRE(r.size() == 4);
        const Bytes pk = hex(r[0]), msg = r[1] == "-" ? Bytes{} : hex(r[1]), sig = hex(r[2]);
        const bool py = r[3] == "1";
        const bool cpp = ed25519_verify(pk, msg, sig);
        if (cpp) CHECK(py);   // never more lenient
        if (py && !cpp) {
            ++stricter;
            // only the edge rows (small-order or non-canonical public keys) may differ
            const bool edge = i + 60 > rows.size();
            CHECK(edge);
        } else if (py == cpp) {
            ++(py ? valid : invalid);
        }
    }
    CHECK_EQ(valid, std::size_t{200});
    CHECK(invalid > 590);
    CHECK_EQ(stricter, std::size_t{8});
}

TEST(ed25519_hostile_inputs) {
    const Bytes pk = hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    const Bytes sig = hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    Bytes s_plus_l = sig;   // S + L: same scalar mod L, non-canonical: refused
    const Bytes l = hex("edd3f55c1a631258d69cf7a2def9de1400000000000000000000000000000010");
    unsigned carry = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        const unsigned v = std::to_integer<unsigned>(s_plus_l[32 + i]) + std::to_integer<unsigned>(l[i]) + carry;
        s_plus_l[32 + i] = static_cast<std::byte>(v & 0xFF);
        carry = v >> 8;
    }
    CHECK(carry == 0);
    CHECK(!ed25519_verify(pk, {}, s_plus_l));
    CHECK(!ed25519_verify(Bytes(32), {}, Bytes(64)));
    Bytes ff(32, std::byte{0xff});
    CHECK(!ed25519_verify(ff, {}, sig));
    testutil::Prng rng{77};
    const std::string base = to_string(pk) + to_string(sig);
    for (int i = 0; i < 2000; ++i) {
        const std::string m = testutil::mutate(base, rng);
        if (m.size() >= 96) CHECK(!ed25519_verify(as_bytes(m).first(32), {}, as_bytes(m).subspan(32, 64)) || m.substr(0, 96) == base);
    }
}

// First use of the lazily built statics (Ed25519 constants, the password dummy hash) from several threads at
// once; run alone (`test_crypto concurrent_first_use`) under -fsanitize=thread.
#include <thread>
#include <vector>
#include "astrala/crypto/password.hpp"
TEST(concurrent_first_use) {
    const Bytes pk = hex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c");
    const Bytes sig = hex("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
    const Bytes msg = hex("72");
    std::vector<int> ok(4, 0);
    {
        std::vector<std::jthread> threads;
        for (std::size_t t = 0; t < ok.size(); ++t) {
            threads.emplace_back([&, t] {
                const bool a = ed25519_verify(pk, msg, sig);
                const bool b = !verify_password("x", std::nullopt);
                ok[t] = (a && b) ? 1 : 0;
            });
        }
    }
    for (const int v : ok) CHECK_EQ(v, 1);
}

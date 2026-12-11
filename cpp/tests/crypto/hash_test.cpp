// Hashes, HMAC, codecs, constant-time comparison, SecureBytes, CSPRNG.
#include <set>
#include <string>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "test.hpp"
#include "util.hpp"

using namespace astrala::crypto;
using testutil::hex;
using testutil::tohex;

// FIPS 180-2 Appendix B / C examples ("abc", the 448-bit message, one million 'a').
TEST(sha256_fips180_vectors) {
    CHECK_EQ(tohex(sha256(std::string_view("abc"))), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK_EQ(tohex(sha256(std::string_view(""))), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK_EQ(tohex(sha256(std::string_view("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))),
             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    Sha256 h;
    const std::string chunk(1000, 'a');
    for (int i = 0; i < 1000; ++i) h.update(chunk);
    CHECK_EQ(tohex(h.finish()), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    CHECK_EQ(sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(sha512_sha1_fips180_vectors) {
    CHECK_EQ(tohex(sha512(std::string_view("abc"))),
             "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    CHECK_EQ(tohex(sha1(std::string_view("abc"))), "a9993e364706816aba3e25717850c26c9cd0d89d");
    // incremental == one-shot, split at every offset
    const std::string msg = "The quick brown fox jumps over the lazy dog, twice: the quick brown fox.";
    for (std::size_t cut = 0; cut <= msg.size(); ++cut) {
        Sha512 a;
        a.update(std::string_view(msg).substr(0, cut));
        a.update(std::string_view(msg).substr(cut));
        CHECK(a.finish() == sha512(std::string_view(msg)));
        Sha1 b;
        b.update(std::string_view(msg).substr(0, cut));
        b.update(std::string_view(msg).substr(cut));
        CHECK(b.finish() == sha1(std::string_view(msg)));
    }
}

// RFC 4231 test cases 1, 2 and 6 (HMAC-SHA-256/512); RFC 2202 test case 1 (HMAC-SHA-1).
TEST(hmac_rfc4231_rfc2202) {
    const Bytes k1(20, std::byte{0x0b});
    CHECK_EQ(tohex(hmac_sha256(k1, as_bytes("Hi There"))), "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    CHECK_EQ(tohex(hmac_sha512(k1, as_bytes("Hi There"))),
             "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cdedaa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854");
    CHECK_EQ(tohex(hmac_sha256(as_bytes("Jefe"), as_bytes("what do ya want for nothing?"))),
             "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    const Bytes k6(131, std::byte{0xaa});
    CHECK_EQ(tohex(hmac_sha256(k6, as_bytes("Test Using Larger Than Block-Size Key - Hash Key First"))),
             "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    CHECK_EQ(tohex(hmac_sha1(k1, as_bytes("Hi There"))), "b617318655057264e28bc0b6fb378c8ef146be00");
    HmacSha256 inc(as_bytes("Jefe"));
    inc.update("what do ya ");
    inc.update("want for nothing?");
    CHECK_EQ(tohex(inc.finish()), "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

TEST(constant_time_equal_basics) {
    CHECK(constant_time_equal(std::string_view("abc"), std::string_view("abc")));
    CHECK(!constant_time_equal(std::string_view("abc"), std::string_view("abd")));
    CHECK(!constant_time_equal(std::string_view("abc"), std::string_view("ab")));
    CHECK(constant_time_equal(std::string_view(""), std::string_view("")));
    CHECK(!constant_time_equal(std::string_view("\0bc", 3), std::string_view("abc")));
}

TEST(secure_bytes_move_and_clone) {
    SecureBytes a(ByteView(hex("00112233")));
    SecureBytes b = a.clone();
    CHECK(constant_time_equal(a.view(), b.view()));
    SecureBytes c = std::move(a);
    CHECK_EQ(c.size(), std::size_t{4});
    CHECK(a.empty());   // NOLINT(bugprone-use-after-move): moved-from is empty by contract
    SecureBytes d(8);
    CHECK_EQ(tohex(d.view()), "0000000000000000");
    d = std::move(c);
    CHECK_EQ(tohex(d.view()), "00112233");
}

TEST(random_tokens) {
    auto t = token_urlsafe(32);
    REQUIRE(t.has_value());
    CHECK_EQ(t->size(), std::size_t{43});   // Python secrets.token_urlsafe(32) is 43 characters
    CHECK(t->find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == std::string::npos);
    auto h = token_hex(16);
    REQUIRE(h.has_value());
    CHECK_EQ(h->size(), std::size_t{32});
    std::set<std::string> seen;
    for (int i = 0; i < 200; ++i) seen.insert(*token_urlsafe(16));
    CHECK_EQ(seen.size(), std::size_t{200});
    CHECK(!random_bytes(kMaxRandomRequest + 1).has_value());
    CHECK(!random_below(0).has_value());
    std::array<int, 7> counts{};
    for (int i = 0; i < 7000; ++i) {
        auto v = random_below(7);
        REQUIRE(v.has_value() && *v < 7);
        ++counts[*v];
    }
    for (int c : counts) CHECK(c > 700 && c < 1300);
    CHECK(*random_below(1) == std::uint64_t{0});
    CHECK(*random_below(~std::uint64_t{0}) < ~std::uint64_t{0});
}

// RFC 4648 §10 test vectors.
TEST(codec_rfc4648_vectors) {
    const char* in[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    const char* b64[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
    const char* b32[] = {"", "MY", "MZXQ", "MZXW6", "MZXW6YQ", "MZXW6YTB", "MZXW6YTBOI"};
    for (int i = 0; i < 7; ++i) {
        CHECK_EQ(codec::base64_encode(as_bytes(in[i])), std::string(b64[i]));
        auto d = codec::base64_decode(b64[i]);
        REQUIRE(d.has_value());
        CHECK_EQ(to_string(*d), std::string(in[i]));
        CHECK_EQ(codec::base32_encode_unpadded(as_bytes(in[i])), std::string(b32[i]));
        auto d32 = codec::base32_decode(b32[i]);
        REQUIRE(d32.has_value());
        CHECK_EQ(to_string(*d32), std::string(in[i]));
    }
    CHECK_EQ(to_string(*codec::base32_decode("MZXW6YQ=")), "foob");
    CHECK_EQ(codec::base64url_encode(hex("fbff")), "-_8");
    CHECK_EQ(tohex(*codec::base64url_decode("-_8")), "fbff");
}

TEST(codec_rejects_malformed) {
    for (const char* bad : {"Zg=", "Zg", "Z===", "Zh==", "Zm9v\n", "Zm 9v", "Zm9v====", "=Zm9", "Zm-_", "Zg==Zg=="}) {
        CHECK(!codec::base64_decode(bad).has_value());
    }
    for (const char* bad : {"Zg==", "Z", "Zh", "+/8", "ab c"}) CHECK(!codec::base64url_decode(bad).has_value());
    for (const char* bad : {"abc", "zz", "0g"}) CHECK(!codec::hex_decode(bad).has_value());
    for (const char* bad : {"M", "MZX", "MZXW6Y", "mzxw6", "MZXW1", "MY=", "MY======="}) CHECK(!codec::base32_decode(bad).has_value());
    CHECK_EQ(tohex(*codec::hex_decode("ABcd")), "abcd");
}

// Values printed by astrala.triggers.sign("s3cret", b'{"a":1}', 1700000000) and sign("s3cret", b"raw").
TEST(webhook_signature_matches_python) {
    CHECK_EQ(webhook_signature("s3cret", as_bytes(R"({"a":1})"), "1700000000"),
             std::string("sha256=1698a50bc74d1ff1db85c4e0a5297c2ad9fdba245d5737cdb789e4cc6e098940"));
    CHECK_EQ(webhook_signature("s3cret", as_bytes("raw"), std::nullopt),
             std::string("sha256=ea49af7fe95d790e3592f31753037e2294824450514d593c7dfc511edcda77ff"));
}

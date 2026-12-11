#include "astrala/license/codec.hpp"
#include "test.hpp"

using namespace astrala::license;

namespace {
std::string decode_str(std::string_view s) {
    auto d = base64url_decode(s, 1024);
    return d ? std::string(as_chars(*d)) : std::string("<none>");
}
}   // namespace

TEST(codec_base64url_rfc4648_vectors) {
    // RFC 4648 section 10 (unpadded, url alphabet coincides for these).
    CHECK_EQ(base64url_encode(as_bytes("")), std::string(""));
    CHECK_EQ(base64url_encode(as_bytes("f")), std::string("Zg"));
    CHECK_EQ(base64url_encode(as_bytes("fo")), std::string("Zm8"));
    CHECK_EQ(base64url_encode(as_bytes("foo")), std::string("Zm9v"));
    CHECK_EQ(base64url_encode(as_bytes("foob")), std::string("Zm9vYg"));
    CHECK_EQ(base64url_encode(as_bytes("fooba")), std::string("Zm9vYmE"));
    CHECK_EQ(base64url_encode(as_bytes("foobar")), std::string("Zm9vYmFy"));
    CHECK_EQ(decode_str("Zm9vYmFy"), std::string("foobar"));
    CHECK_EQ(decode_str("Zm9vYg"), std::string("foob"));
    const std::array<std::uint8_t, 3> b = {0xfb, 0xff, 0xfe};
    CHECK_EQ(base64url_encode(b), std::string("-__-"));
    CHECK_EQ(base64_encode(b), std::string("+//+"));
    CHECK_EQ(base64_encode(as_bytes("fo")), std::string("Zm8="));
}

TEST(codec_base64url_strict) {
    CHECK(!base64url_decode("Zm9vYg==", 100));   // padding
    CHECK(!base64url_decode("Zm9v Yg", 100));    // space
    CHECK(!base64url_decode("Zm9+", 100));       // standard alphabet
    CHECK(!base64url_decode("Z", 100));          // impossible length
    CHECK(!base64url_decode("Zh", 100));         // non-zero unused bits ("Zg" is canonical)
    CHECK(!base64url_decode("Zm9", 100));        // non-zero unused bits ("Zm8" is canonical)
    CHECK(!base64url_decode("Zm9vYmFy", 5));     // larger than max_out
    CHECK(!base64url_decode(std::string_view("Zm\0v", 4), 100));
    CHECK(!base64_decode("Zm8", 100));
    CHECK(!base64_decode("Zm=8", 100));
    CHECK(base64_decode("Zm8=", 100).has_value());
}

TEST(codec_hex_and_sha256) {
    // FIPS 180-2 example "abc".
    CHECK_EQ(sha256_hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(sha256_hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK(!hex_decode("abc", 10));
    CHECK(!hex_decode("zz", 10));
    CHECK(hex_decode("ABcd", 10).has_value());
    CHECK(is_lower_hex("00ff", 4));
    CHECK(!is_lower_hex("00FF", 4));
    // RFC 4231 test case 2.
    const auto mac = hmac_sha256(as_bytes("Jefe"), as_bytes("what do ya want for nothing?"));
    CHECK_EQ(hex_lower(mac), std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
}

TEST(codec_constant_time_and_secure_bytes) {
    CHECK(equal_constant_time(as_bytes("abc"), as_bytes("abc")));
    CHECK(!equal_constant_time(as_bytes("abc"), as_bytes("abd")));
    CHECK(!equal_constant_time(as_bytes("abc"), as_bytes("ab")));
    SecureBytes s(as_bytes("secret"));
    CHECK_EQ(s.size(), std::size_t{6});
    s.truncate(3);
    CHECK_EQ(as_chars(s.view()), std::string_view("sec"));
    SecureBytes t = std::move(s);
    CHECK_EQ(t.size(), std::size_t{3});
    CHECK(s.empty());   // NOLINT: moved-from state is defined (empty)
}

TEST(codec_utf8) {
    CHECK_EQ(utf8_length("abc").value_or(99), std::size_t{3});
    CHECK_EQ(utf8_length("Zo\xc3\xab").value_or(99), std::size_t{3});
    CHECK_EQ(utf8_length("\xf0\x9f\x98\x80").value_or(99), std::size_t{1});
    CHECK(!utf8_length("\xc0\xaf"));          // overlong
    CHECK(!utf8_length("\xed\xa0\x80"));      // surrogate
    CHECK(!utf8_length("\xf4\x90\x80\x80"));  // > U+10FFFF
    CHECK(!utf8_length("\xe2\x82"));          // truncated
    CHECK(!utf8_length("\x80"));
}

// HOTP/TOTP — RFC vectors and the behaviour of tests/unit/test_passwords_totp.py.
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/totp.hpp"
#include "test.hpp"
#include "util.hpp"

#include <chrono>

using namespace astrala::crypto;

namespace {
const std::string kRfcSecret = codec::base32_encode_unpadded(as_bytes("12345678901234567890"));
std::string code(std::string_view secret, double at, int digits = 6) {
    auto c = totp_code_at(secret, at, kTotpStep, digits);
    return c ? *c : std::string("error");
}
}   // namespace

// RFC 4226 Appendix D (HOTP, secret "12345678901234567890", counters 0..9).
TEST(hotp_rfc4226_appendix_d) {
    const char* expect[] = {"755224", "287082", "359152", "969429", "338314", "254676", "287922", "162583", "399871", "520489"};
    for (std::uint64_t i = 0; i < 10; ++i) CHECK_EQ(hotp(as_bytes("12345678901234567890"), i), std::string(expect[i]));
}

// RFC 6238 Appendix B (SHA-1 rows).
TEST(totp_rfc6238_appendix_b) {
    const std::pair<double, const char*> rows[] = {{59, "94287082"}, {1111111109, "07081804"}, {1111111111, "14050471"},
                                                   {1234567890, "89005924"}, {2000000000, "69279037"}, {20000000000, "65353130"}};
    for (const auto& [at, c] : rows) {
        CHECK_EQ(code(kRfcSecret, at, 8), std::string(c));
        CHECK_EQ(code(kRfcSecret, at), std::string(c).substr(2));
    }
    // RFC 6238 SHA-256 / SHA-512 rows use 32- and 64-byte seeds
    auto c256 = hotp(as_bytes("12345678901234567890123456789012"), 1, 8, HashAlg::sha256);
    CHECK_EQ(c256, std::string("46119246"));
    auto c512 = hotp(as_bytes("1234567890123456789012345678901234567890123456789012345678901234"), 1, 8, HashAlg::sha512);
    CHECK_EQ(c512, std::string("90693936"));
}

TEST(totp_new_secret_is_base32_and_random) {
    auto a = totp_new_secret(), b = totp_new_secret();
    REQUIRE(a && b);
    CHECK(*a != *b);
    CHECK_EQ(a->size(), std::size_t{32});
    CHECK(a->find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ234567") == std::string::npos);
    CHECK_EQ(code(*a, 1.7e9).size(), std::size_t{6});
}

TEST(totp_verify_window) {
    const std::string secret = *totp_new_secret();
    const double now = 1'700'000'000.0;
    CHECK(totp_verify(secret, code(secret, now), 1, now));
    CHECK(totp_verify(secret, code(secret, now - 30), 1, now));
    CHECK(totp_verify(secret, code(secret, now + 30), 1, now));
    CHECK(!totp_verify(secret, code(secret, now - 90), 1, now));
    CHECK(totp_verify(secret, code(secret, now - 90), 3, now));
    CHECK(!totp_verify(secret, code(secret, now - 30), 0, now));
    CHECK(totp_match_step(secret, code(secret, now - 30), 1, now) == static_cast<std::int64_t>(now / 30) - 1);
    const auto real_now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    CHECK(totp_verify_now(secret, code(secret, real_now)));
}

TEST(totp_verify_input_handling) {
    const std::string secret = *totp_new_secret();
    const double now = 1'700'000'000.0;
    const std::string c = code(secret, now);
    CHECK(totp_verify(secret, " " + c.substr(0, 3) + " " + c.substr(3) + " ", 1, now));
    std::string lower = secret;
    for (char& ch : lower) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    CHECK(totp_verify(lower, c, 1, now));
    for (const std::string& bad : {std::string(""), std::string("12345"), std::string("1234567"), std::string("abcdef"),
                                  std::string("\xef\xbc\x91\xef\xbc\x92\xef\xbc\x93\xef\xbc\x94\xef\xbc\x95\xef\xbc\x96"),
                                  c + "0", "-" + c.substr(1)}) {
        CHECK(!totp_verify(secret, bad, 1, now));
    }
    const std::string wrong = std::format("{:06d}", (std::stoi(c) + 1) % 1000000);
    CHECK(!totp_verify(secret, wrong, 1, now));
    CHECK(!totp_verify("", c, 1, now));
    CHECK(!totp_verify("not base32 !!!", c, 1, now));
    CHECK(!totp_code_at(secret, -1).has_value());
}

TEST(totp_otpauth_uri) {
    const std::string uri = totp_uri("JBSWY3DPEHPK3PXP", "alice@example.com", "Lab: AI");
    CHECK(uri.starts_with("otpauth://totp/Lab%20%20AI:alice@example.com?"));
    CHECK(uri.find("secret=JBSWY3DPEHPK3PXP") != std::string::npos);
    CHECK(uri.find("issuer=Lab%20%20AI") != std::string::npos);
    CHECK(uri.find("algorithm=SHA1") != std::string::npos && uri.find("digits=6") != std::string::npos &&
          uri.find("period=30") != std::string::npos);
}

// Byte-identical to Python otpauth_uri("JBSWY3DPEHPK3PXP", "bob:x@ex.com/ü~", "Lab: AI/ü") (output captured from
// astrala.auth.totp).
TEST(totp_uri_matches_python) {
    CHECK_EQ(totp_uri("JBSWY3DPEHPK3PXP", "bob:x@ex.com/\xc3\xbc~", "Lab: AI/\xc3\xbc"),
             std::string("otpauth://totp/Lab%20%20AI%2F%C3%BC:bob%20x@ex.com%2F%C3%BC~?secret=JBSWY3DPEHPK3PXP&issuer=Lab%20%20AI%2F%C3%BC"
                         "&algorithm=SHA1&digits=6&period=30"));
}

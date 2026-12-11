// PBKDF2-HMAC-SHA-256 and scrypt.
#include <cstdlib>
#include <string_view>

#include "astrala/crypto/kdf.hpp"
#include "test.hpp"
#include "util.hpp"

using namespace astrala::crypto;
using testutil::hex;
using testutil::tohex;

namespace {
std::string run_scrypt(std::string_view pw, std::string_view salt, std::uint64_t n, std::uint32_t r, std::uint32_t p,
                       std::uint64_t cap = kScryptMaxNTimesR) {
    Bytes out(64);
    auto st = scrypt(as_bytes(pw), as_bytes(salt), {n, r, p}, out, cap);
    return st ? tohex(out) : "error:" + st.error().code;
}
}   // namespace

// RFC 7914 §11 (PBKDF2-HMAC-SHA256 test vectors).
TEST(pbkdf2_rfc7914_section11) {
    Bytes out(64);
    REQUIRE(pbkdf2_hmac_sha256(as_bytes("passwd"), as_bytes("salt"), 1, out).has_value());
    CHECK_EQ(tohex(out), "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
    REQUIRE(pbkdf2_hmac_sha256(as_bytes("Password"), as_bytes("NaCl"), 80000, out).has_value());
    CHECK_EQ(tohex(out), "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d");
    CHECK(!pbkdf2_hmac_sha256(as_bytes("x"), as_bytes("y"), 0, out).has_value());
    Bytes none;
    CHECK(!pbkdf2_hmac_sha256(as_bytes("x"), as_bytes("y"), 1, none).has_value());
}

// RFC 7914 §8 Salsa20/8 core vector (input/output as little-endian words of the RFC's byte strings).
TEST(salsa20_8_rfc7914_section8) {
    const Bytes in = hex("7e879a214f3ec9867ca940e641718f26baee555b8c61c1b50df846116dcd3b1dee24f319df9b3d8514121e4b5ac5aa3276021d2909c74829edebc68db8b8c25e");
    const Bytes expect = hex("a41f859c6608cc993b81cacb020cef05044b2181a2fd337dfd7b1c6396682f29b4393168e3c9e6bcfe6bc5b7a06d96bae424cc102c91745c24ad673dc7618f81");
    REQUIRE(in.size() == 64 && expect.size() == 64);
    std::array<std::uint32_t, 16> w{};
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = std::to_integer<std::uint32_t>(in[4 * i]) | (std::to_integer<std::uint32_t>(in[4 * i + 1]) << 8) |
               (std::to_integer<std::uint32_t>(in[4 * i + 2]) << 16) | (std::to_integer<std::uint32_t>(in[4 * i + 3]) << 24);
    }
    detail::salsa20_8(w);
    Bytes out;
    for (const auto v : w) {
        for (int k = 0; k < 4; ++k) out.push_back(static_cast<std::byte>((v >> (8 * k)) & 0xFF));
    }
    CHECK_EQ(tohex(out), tohex(expect));
}

// RFC 7914 §12 test vectors 1-3.
TEST(scrypt_rfc7914_vectors_1_to_3) {
    CHECK_EQ(run_scrypt("", "", 16, 1, 1),
             "77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906");
    CHECK_EQ(run_scrypt("password", "NaCl", 1024, 8, 16),
             "fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b3731622eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640");
    CHECK_EQ(run_scrypt("pleaseletmein", "SodiumChloride", 16384, 8, 1),
             "7023bdcb3afd7348461c06cd81fd38ebfda8fbba904f8e3ea9b543f6545da1f2d5432955613f0fcf62d49705242a9af9e61e85dc0d651e40dfcf017b45575887");
}

// RFC 7914 §12 test vector 4 (N = 2^20, r = 8: 1 GiB for V). Runs in every configuration (the machine has the
// memory); set ASTRALA_SKIP_BIG_SCRYPT=1 to skip it.
TEST(scrypt_rfc7914_vector_4_one_gib) {
    if (std::getenv("ASTRALA_SKIP_BIG_SCRYPT") != nullptr) return;
    CHECK_EQ(run_scrypt("pleaseletmein", "SodiumChloride", 1048576, 8, 1),
             "2101cb9b6a511aaeaddbbe09cf70f881ec568d574a2ffd4dabe5ee9820adaa478e56fd8f4ba5d09ffa1c6d927c40f4c337304049e8a952fbcbf45c6fa77a41a4");
}

TEST(scrypt_parameter_limits) {
    CHECK(!validate_scrypt_params({0, 8, 1}).has_value());
    CHECK(!validate_scrypt_params({1, 8, 1}).has_value());
    CHECK(!validate_scrypt_params({1000, 8, 1}).has_value());
    CHECK(!validate_scrypt_params({1024, 0, 1}).has_value());
    CHECK(!validate_scrypt_params({1024, 33, 1}).has_value());
    CHECK(!validate_scrypt_params({1024, 8, 0}).has_value());
    CHECK(!validate_scrypt_params({1024, 8, 17}).has_value());
    CHECK(!validate_scrypt_params({std::uint64_t{1} << 16, 1, 1}).has_value());   // RFC: N < 2^(16r)
    CHECK(validate_scrypt_params({std::uint64_t{1} << 15, 1, 1}).has_value());
    CHECK(validate_scrypt_params({std::uint64_t{1} << 20, 8, 16}).has_value());   // n·r = 2^23: at the cap
    auto over = validate_scrypt_params({std::uint64_t{1} << 21, 8, 1});
    REQUIRE(!over.has_value());
    CHECK_EQ(over.error().code, std::string("limit"));
    CHECK(!validate_scrypt_params({std::uint64_t{1} << 62, 32, 1}).has_value());   // overflow-safe
    CHECK(!validate_scrypt_params({std::uint64_t{1} << 63, 32, 16}).has_value());
    CHECK_EQ(run_scrypt("a", "b", 1024, 8, 1, 4096), std::string("error:limit"));  // caller-given cap
}

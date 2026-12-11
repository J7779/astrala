// Password hashes and policy — behaviour ported from tests/unit/test_passwords_totp.py, plus the Python fixtures.
#include <filesystem>
#include <format>
#include <fstream>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/password.hpp"
#include "test.hpp"
#include "util.hpp"

using namespace astrala::crypto;
using testutil::hex;

namespace {
constexpr ScryptParams kFast{16, 8, 3};   // Python's tests lower SCRYPT_N the same way
}

TEST(password_hash_format_and_roundtrip) {
    auto h = hash_password("correct horse battery staple", kFast);
    REQUIRE(h.has_value());
    CHECK(h->starts_with("scrypt$n=16,r=8,p=3$"));
    auto parsed = parse_password_hash(*h);
    REQUIRE(parsed.has_value());
    CHECK_EQ(parsed->salt.size(), std::size_t{16});
    CHECK_EQ(parsed->key.size(), std::size_t{32});
    CHECK(verify_password("correct horse battery staple", *h));
    CHECK(!verify_password("correct horse battery stapl", *h));
    CHECK(!verify_password("", *h));
    CHECK(h->find("correct horse") == std::string::npos);
    auto h2 = hash_password("correct horse battery staple", kFast);
    CHECK(*h != *h2);   // salt per hash
    CHECK(verify_password("correct horse battery staple", *h2));
}

TEST(password_production_parameters) {
    auto h = hash_password("a real-cost password");
    REQUIRE(h.has_value());
    CHECK(h->starts_with("scrypt$n=32768,r=8,p=3$"));
    CHECK(verify_password("a real-cost password", *h));
    CHECK(!password_needs_rehash(*h));
}

TEST(password_verify_rejects_garbage) {
    for (const char* stored : {"", "plaintext", "scrypt$n=16$x$y", "bcrypt$n=16,r=8,p=1$AAAA$AAAA",
                               "scrypt$n=15,r=8,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==",
                               "scrypt$n=1099511627776,r=8,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==",
                               "scrypt$n=16,r=8,p=1$!!!$???", "scrypt$n=16,r=8,p=1$AAAA$AAAA",
                               // C++-only strictness (Python accepts these spellings but never writes them)
                               "scrypt$n=16,r=08,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==",
                               "scrypt$n=16,r=+8,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==",
                               "scrypt$r=8,n=16,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==",
                               "scrypt$n=16,r=8,p=1,x=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==",
                               "scrypt$n=16,r=8,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==$",
                               // n·r above the memory cap although inside Python's separate bounds
                               "scrypt$n=1048576,r=32,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA=="}) {
        CHECK(!parse_password_hash(stored).has_value());
        CHECK(!verify_password("whatever password", std::string_view(stored)));
    }
    CHECK(!verify_password("whatever password", std::nullopt));
    auto h = hash_password("a fine password", kFast);
    CHECK(!verify_password(std::string(5000, 'x'), *h));   // over-long input is refused, not hashed
    CHECK(parse_password_hash("scrypt$n=16,r=8,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==").has_value());
}

TEST(password_needs_rehash) {
    auto weak = hash_password("upgrade me please", kFast);
    CHECK(password_needs_rehash(*weak));
    CHECK(verify_password("upgrade me please", *weak));   // old hashes still verify
    CHECK(password_needs_rehash("garbage"));
    CHECK(password_needs_rehash(std::nullopt));
}

TEST(password_hash_refuses_empty_and_huge) {
    CHECK(!hash_password("", kFast).has_value());
    CHECK(!hash_password(std::string(2000, 'x'), kFast).has_value());
    CHECK(hash_password(std::string(1024, 'x'), kFast).has_value());
    // 1024 code points of 2 bytes each are still within the limit (Python counts characters)
    std::string umlauts;
    for (int i = 0; i < 1024; ++i) umlauts += "\xc3\xa4";
    CHECK(hash_password(umlauts, kFast).has_value());
    CHECK(!hash_password(umlauts + "\xc3\xa4", kFast).has_value());
}

TEST(password_policy) {
    CHECK(!check_password_policy("a long enough phrase", 10).has_value());
    CHECK(check_password_policy("short", 10)->find("at least 10") != std::string::npos);
    CHECK(check_password_policy("twelve chars", 14)->find("at least 14") != std::string::npos);
    CHECK(check_password_policy("", 10) == std::optional<std::string>("Enter a password."));
    CHECK(check_password_policy("password123", 10)->find("common") != std::string::npos);
    CHECK(check_password_policy("PassWord123", 10)->find("common") != std::string::npos);
    CHECK(check_password_policy("aaaaaaaaaaaa", 10)->find("guess") != std::string::npos);
    CHECK(check_password_policy("abababababab", 10)->find("guess") != std::string::npos);
    CHECK(check_password_policy("alice@example.com", 10, "Alice@Example.com")->find("name or email") != std::string::npos);
    CHECK(check_password_policy("Jörg Müller-Lüdenscheidt", 10, "", "JÖRG MÜLLER-LÜDENSCHEIDT")->find("name or email") != std::string::npos);
    std::string long_pw;
    for (int i = 0; i < 400; ++i) long_pw += "x1y2";
    CHECK(check_password_policy(long_pw, 10)->find("at most") != std::string::npos);
    CHECK(!check_password_policy("p\xc3\xa4sswörd-mit-ümlauten", 10).has_value());   // unicode is welcome
    CHECK(check_password_policy(std::string("abcdefghij\0kl", 13), 10)->find("invalid character") != std::string::npos);
}

// 20 hashes written by Python astrala.auth.passwords (fixtures/passwords_py.tsv) verify in C++.
TEST(password_python_hashes_verify) {
    const auto rows = testutil::read_tsv("passwords_py.tsv");
    REQUIRE(rows.size() == 20);
    for (const auto& r : rows) {
        REQUIRE(r.size() == 2);
        const std::string pw = to_string(hex(r[0]));
        CHECK(verify_password(pw, r[1]));
        CHECK(!verify_password(pw + "x", r[1]));
        CHECK(!password_needs_rehash(r[1]));
    }
}

// fixtures/passwords_cpp.tsv: hashes made by C++ hash_password on 2026-12-10 that the Python reference
// (astrala.auth.passwords.verify_password) accepted, and refused with one character added. They still verify here,
// and a fresh C++ hash has exactly their shape (parameters, salt and key lengths, base64 alphabet and padding).
// (Replaces the C++ -> Python cross-check check_cpp_outputs.py.)
TEST(password_cpp_golden_hashes) {
    const auto rows = testutil::read_tsv("passwords_cpp.tsv");
    REQUIRE(rows.size() == 5);
    auto shape = [](std::string_view h) {
        std::string s(h);
        const auto last = s.rfind('$');
        const auto mid = s.rfind('$', last - 1);
        return std::format("{}|{}|{}", s.substr(0, mid + 1), last - mid - 1, s.size() - last - 1);
    };
    for (const auto& r : rows) {
        REQUIRE(r.size() == 2);
        const std::string pw = to_string(hex(r[0]));
        CHECK(verify_password(pw, r[1]));
        CHECK(!verify_password(pw + "x", r[1]));
        auto fresh = hash_password(pw);
        REQUIRE(fresh.has_value());
        CHECK_EQ(shape(*fresh), shape(r[1]));
        CHECK(fresh->find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/=$,") ==
              std::string::npos);
    }
}

// Hostile stored hashes: truncation at every offset and a mutation loop never crash and never verify.
TEST(password_parser_hostile_inputs) {
    const std::string good = "scrypt$n=16,r=8,p=1$AAAAAAAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==";
    for (std::size_t cut = 0; cut < good.size(); ++cut) CHECK(!parse_password_hash(good.substr(0, cut)).has_value());
    testutil::Prng rng{42};
    int parsed = 0;
    for (int i = 0; i < 5000; ++i) {
        const std::string m = testutil::mutate(good, rng);
        if (auto p = parse_password_hash(m)) {
            ++parsed;
            CHECK(p->params.n * p->params.r <= kScryptMaxNTimesR);
        }
    }
    CHECK(parsed < 5000);
    CHECK(!parse_password_hash(std::string(600, 'A')).has_value());
    CHECK(!parse_password_hash(std::string("scrypt$n=16,r=8,p=1$AAAA\0AAAAAAAAAAAAAAAAA==$AAAAAAAAAAAAAAAAAAAAAA==", 70)).has_value());
}

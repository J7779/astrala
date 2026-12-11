// Ed25519 signing (RFC 8032) of the update-feed tool: the RFC's §7.1 test vectors, and every signature made here is
// accepted by the app's own verifier (crypto::ed25519_verify) while a changed message or signature is refused.
#include <array>
#include <cstdint>
#include <string>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/ed25519.hpp"
#include "astrala/license/codec.hpp"
#include "ed25519_sign.hpp"
#include "keyfile.hpp"
#include "test.hpp"

namespace {

using astrala::crypto::Bytes;

Bytes unhex(std::string_view h) {
    auto v = astrala::license::hex_decode(h, 4096);
    Bytes out;
    if (v) {
        for (auto b : *v) out.push_back(std::byte{b});
    }
    return out;
}

std::string hex(std::span<const std::byte> b) {
    std::string out;
    for (auto x : b) out += std::format("{:02x}", std::to_integer<unsigned>(x));
    return out;
}

struct Vector {
    std::string_view secret, pub, msg, sig;
};

// RFC 8032 section 7.1, TEST 1, 2, 3 and TEST 1024 (first bytes of its message are irrelevant here: only 1-3).
constexpr std::array<Vector, 3> kVectors{{
    {"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
    {"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
     "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
    {"c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
     "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
     "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
}};

std::array<std::byte, 32> seed_of(const Bytes& b) {
    std::array<std::byte, 32> s{};
    std::copy_n(b.begin(), std::min<std::size_t>(32, b.size()), s.begin());
    return s;
}

}   // namespace

TEST(ed25519_sign_rfc8032_vectors) {
    for (const auto& v : kVectors) {
        const auto seed = seed_of(unhex(v.secret));
        CHECK_EQ(hex(astrala::buildtools::ed25519_public_key(seed)), std::string(v.pub));
        const Bytes msg = unhex(v.msg);
        const auto sig = astrala::buildtools::ed25519_sign(seed, msg);
        CHECK_EQ(hex(sig), std::string(v.sig));
        CHECK(astrala::crypto::ed25519_verify(unhex(v.pub), msg, sig));
    }
}

TEST(ed25519_sign_is_accepted_by_the_app_verifier_and_tampering_is_refused) {
    std::uint64_t x = 0x9E3779B97F4A7C15ull;
    auto next = [&] {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    for (int round = 0; round < 64; ++round) {
        std::array<std::byte, 32> seed{};
        for (auto& b : seed) b = std::byte{static_cast<unsigned char>(next())};
        Bytes msg(static_cast<std::size_t>(next() % 300));
        for (auto& b : msg) b = std::byte{static_cast<unsigned char>(next())};
        const auto pub = astrala::buildtools::ed25519_public_key(seed);
        auto sig = astrala::buildtools::ed25519_sign(seed, msg);
        CHECK(astrala::crypto::ed25519_verify(pub, msg, sig));
        CHECK(astrala::buildtools::ed25519_sign(seed, msg) == sig);   // deterministic
        auto bad = sig;
        bad[static_cast<std::size_t>(next() % 64)] ^= std::byte{static_cast<unsigned char>(1u << (next() % 8))};
        CHECK(!astrala::crypto::ed25519_verify(pub, msg, bad));
        if (!msg.empty()) {
            Bytes other = msg;
            other[static_cast<std::size_t>(next() % other.size())] ^= std::byte{0x01};
            CHECK(!astrala::crypto::ed25519_verify(pub, other, sig));
        }
    }
}

TEST(ed25519_key_file_round_trip_matches_python_layout) {
    // PKCS#8 of RFC 8032 TEST 1's seed, as Python cryptography writes it (PrivateFormat.PKCS8, NoEncryption).
    const auto seed = unhex(kVectors[0].secret);
    const auto pem = astrala::buildtools::ed25519_pkcs8_pem(seed);
    const std::string text(reinterpret_cast<const char*>(pem.view().data()), pem.view().size());
    CHECK_EQ(text, std::string("-----BEGIN PRIVATE KEY-----\nMC4CAQAwBQYDK2VwBCIEIJ1hsZ3v/VpguoRK9JLsLMREScVpezJpGXA7rAMcrn9g"
                               "\n-----END PRIVATE KEY-----\n"));
    CHECK_EQ(astrala::buildtools::ed25519_public_base64(seed), std::string("11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo="));
}

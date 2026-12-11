#include "astrala/license/keys.hpp"
#include "signer.hpp"
#include "test.hpp"

using namespace astrala::license;
using namespace astrala::license::testing;

TEST(keys_key_id_matches_python) {
    const auto a = key_a();
    CHECK_EQ(a.pub.key_id, std::string(kKeyA_Id));
    CHECK_EQ(key_b().pub.key_id, std::string(kKeyB_Id));
    CHECK(a.priv);
}

TEST(keys_pem_round_trip_and_rejections) {
    const auto a = key_a();
    const std::string pem = spki_pem(a.pub.point);
    auto k = public_key_from_pem(pem, 123);
    REQUIRE(k.has_value());
    CHECK_EQ(k->key_id, a.pub.key_id);
    CHECK(k->point == a.pub.point);
    CHECK_EQ(k->retired_after.value_or(0), std::int64_t{123});
    CHECK(!public_key_from_pem("garbage", std::nullopt));
    CHECK(!public_key_from_pem(pem + pem, std::nullopt));   // two blocks
    std::string broken = pem;
    broken[40] = broken[40] == 'A' ? 'B' : 'A';            // header bytes changed
    CHECK(!public_key_from_pem(broken, std::nullopt) || public_key_from_pem(broken, std::nullopt)->point != a.pub.point);
}

TEST(keys_signature_der_strict) {
    const auto a = key_a();
    const std::string msg = "hello";
    const Bytes raw = raw_sign(a, msg);
    const Bytes low = *normalize_signature_der(raw);
    CHECK(parse_signature_der(low).has_value());
    CHECK(verify_p256(a.pub.point, as_bytes(msg), low));
    // Malleated twin: valid for Security.framework, refused here (high-S).
    const Bytes high = high_s_twin(low);
    CHECK(!parse_signature_der(high));
    CHECK(!verify_p256(a.pub.point, as_bytes(msg), high));
    CHECK(normalize_signature_der(high).value_or(Bytes{}) == low);
    // Trailing byte.
    Bytes trailing = low;
    trailing.push_back(0);
    CHECK(!parse_signature_der(trailing));
    // Wrong outer length.
    Bytes badlen = low;
    badlen[1] = static_cast<std::uint8_t>(badlen[1] + 1);
    CHECK(!parse_signature_der(badlen));
    // Non-minimal integer: insert a leading 0x00 in r.
    Signature sig = *parse_signature_der(low);
    Bytes nonmin = {0x30, 0, 0x02, 33, 0x00};
    std::size_t first = 0;
    while (sig.r[first] == 0) ++first;
    if ((sig.r[first] & 0x80U) == 0) {
        nonmin[3] = static_cast<std::uint8_t>(32 - first + 1);
        nonmin.insert(nonmin.end(), sig.r.begin() + static_cast<std::ptrdiff_t>(first), sig.r.end());
        const Bytes enc = encode_signature_der(sig);
        const std::size_t r_len = enc[3];
        nonmin.insert(nonmin.end(), enc.begin() + 4 + static_cast<std::ptrdiff_t>(r_len), enc.end());
        nonmin[1] = static_cast<std::uint8_t>(nonmin.size() - 2);
        CHECK(!parse_signature_der(nonmin));
    }
    // r = 0 and s = 0.
    CHECK(!parse_signature_der(Bytes{0x30, 6, 0x02, 1, 0x00, 0x02, 1, 0x01}));
    CHECK(!parse_signature_der(Bytes{0x30, 6, 0x02, 1, 0x01, 0x02, 1, 0x00}));
    // Negative integer.
    CHECK(!parse_signature_der(Bytes{0x30, 6, 0x02, 1, 0x81, 0x02, 1, 0x01}));
    // Wrong message / wrong key.
    CHECK(!verify_p256(a.pub.point, as_bytes("hellO"), low));
    CHECK(!verify_p256(key_b().pub.point, as_bytes(msg), low));
}

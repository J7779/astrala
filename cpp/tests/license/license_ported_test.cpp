// Port of the tests/unit/test_license.py assertions that license_test.cpp, keys_test.cpp and state_test.cpp do not
// make (builder port-u1, 2026-12-10): envelope shape, the full malformed list, the second too_large form, keys=[] and
// product case, the not_before / expires boundaries, hardware UUID spelling, updates coverage without a release time,
// the remaining canonical-form variants, field types and ranges, signature encoding tricks, revocation list vs
// licence, low-S over many signatures, the check order, the reference field limits, revocation list limits, and the
// trial seat / first-run rollback floor of evaluate().
#include <algorithm>
#include <format>
#include <random>

#include "astrala/license/license.hpp"
#include "astrala/license/state.hpp"
#include "signer.hpp"
#include "test.hpp"

using namespace astrala::license;
using namespace astrala::license::testing;

namespace {

constexpr std::string_view kHw = "12345678-90AB-CDEF-1234-567890ABCDEF";
constexpr std::int64_t kNow = kT0 + 100;

struct F {
    TestKey a = key_a();
    TestKey b = key_b();
    std::vector<PublicKey> keys{a.pub};
};

License base(const F& f) {
    License l = sample_license(f.a.pub.key_id);
    l.issued = kNow - 100;
    l.not_before = kNow - 100;
    l.expires.reset();
    l.updates_until.reset();
    return l;
}

Code code(const F& f, std::string_view text, std::int64_t now = kNow, std::string_view uuid = kHw,
          std::int64_t release = 0, const RevocationList* rev = nullptr, std::span<const PublicKey> keys = {}) {
    if (keys.empty() && rev == nullptr && uuid == kHw && release == 0)   // default key set
        return verify_license(VerifyInput{text, f.keys, now, uuid, release, nullptr}).code;
    return verify_license(VerifyInput{text, keys.empty() ? std::span<const PublicKey>(f.keys) : keys, now, uuid, release, rev}).code;
}

std::string rep(std::string s, std::string_view from, std::string_view to) {
    const auto at = s.find(from);
    if (at != std::string::npos) s.replace(at, from.size(), to);
    return s;
}

std::string signed_payload(const F& f, std::string_view payload) { return sign_doc(f.a, kLicensePrefix, payload); }


}   // namespace

// test_valid_licence_round_trip: the envelope shape and the fields that come back
TEST(license_ported_valid_round_trip) {
    F f;
    License l = base(f);
    l.customer.name = "Zo\xc3\xab \xe5\x90\x8d\xe5\x89\x8d";
    l.customer.company = "Ex Ltd";
    l.features = {"sso", "x"};
    l.expires = kNow + 1000;
    l.updates_until = kNow + 500;
    l.note = "hi";
    const std::string t = sign_license(f.a, l);
    auto got = parse_and_verify(t, f.keys, kNow, kHw, 0, nullptr);
    REQUIRE(got.has_value());
    CHECK_EQ(got->license.customer.name, l.customer.name);
    CHECK(got->license.has_feature("sso") && !got->license.has_feature("y"));
    CHECK_EQ(got->license.customer.company.value_or(""), std::string("Ex Ltd"));
    CHECK_EQ(got->license.note.value_or(""), std::string("hi"));
    CHECK_EQ(got->license.key_id, f.a.pub.key_id);
    CHECK(got->updates_covered);
    CHECK_EQ(std::ranges::count(t, '.'), 2);
    CHECK(t.starts_with("ASTRALA-LICENSE-1."));
    CHECK(t.find('=') == std::string::npos);
    auto again = parse_and_verify(t + "\n", f.keys, kNow, kHw, 0, nullptr);
    REQUIRE(again.has_value());
    CHECK_EQ(again->license.id, got->license.id);
}

// test_error_malformed_and_too_large
TEST(license_ported_malformed_and_too_large) {
    F f;
    const std::string good = sign_license(f.a, base(f));
    std::string no_dot = good;
    no_dot.erase(no_dot.find('.'), 1);
    std::string dash_plus = good;
    std::ranges::replace(dash_plus, '-', '+');
    std::string slash30 = good, plus30 = good;
    slash30[30] = '/';
    plus30[30] = '+';
    const std::vector<std::string> bad = {
        "", "hello", rep(good, "ASTRALA-LICENSE-1.", "ASTRALA-LICENSE-2."), rep(good, "ASTRALA-LICENSE-1.", "astrala-license-1."),
        good + ".x", no_dot, good.substr(0, good.rfind('.') + 1), dash_plus, good.substr(0, good.size() - 1) + "=",
        " x" + good, "ASTRALA-LICENSE-1..", slash30, plus30, "ASTRALA-LICENSE-1.\xc3\xa9.x", "\xff"};
    for (const auto& b : bad) {
        const Code c = code(f, b);
        if (c != Code::malformed) std::fprintf(stderr, "  not malformed (%s): %.40s\n", std::string(code_name(c)).c_str(), b.c_str());
        CHECK(c == Code::malformed);
    }
    CHECK(code(f, std::string(kMaxLicenseBytes + 1, 'A')) == Code::too_large);
    CHECK(code(f, std::string(kLicensePrefix) + std::string(9000, 'A') + ".AA") == Code::too_large);
}

// test_error_unknown_key_bad_signature_wrong_product
TEST(license_ported_unknown_key_and_product) {
    F f;
    const std::string t = sign_license(f.a, base(f));
    const std::vector<PublicKey> none;
    CHECK(verify_license(VerifyInput{t, none, kNow, kHw, 0, nullptr}).code == Code::unknown_key);
    // the signature of another licence on this payload
    License other = base(f);
    other.id = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    const std::string o = sign_license(f.a, other);
    CHECK(code(f, t.substr(0, t.rfind('.')) + o.substr(o.rfind('.'))) == Code::bad_signature);
    for (const char* p : {"astrala-pro", "Astrala"}) {
        License w = base(f);
        w.product = p;
        auto payload = license_payload_json(w);
        const std::string text = payload ? sign_license(f.a, w)
                                         : signed_payload(f, rep(*license_payload_json(base(f)), "\"product\":\"astrala\"",
                                                                 std::format("\"product\":\"{}\"", p)));
        CHECK(code(f, text) == Code::wrong_product);
    }
}

// test_error_time_machine_revoked
TEST(license_ported_time_machine_revoked) {
    F f;
    License l = base(f);
    l.not_before = kNow + 3600;
    CHECK(code(f, sign_license(f.a, l)) == Code::not_yet_valid);
    l.not_before = kNow + 1;
    CHECK(code(f, sign_license(f.a, l)) == Code::not_yet_valid);   // no grace
    l.not_before = kNow;
    CHECK(code(f, sign_license(f.a, l)) == Code::ok);
    l = base(f);
    l.expires = kNow;
    CHECK(code(f, sign_license(f.a, l)) == Code::expired);
    l.expires = kNow + 1;
    auto ok = parse_and_verify(sign_license(f.a, l), f.keys, kNow, kHw, 0, nullptr);
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->license.expires.value_or(0), kNow + 1);
    l = base(f);
    l.machine = *machine_fingerprint(kHw);
    const std::string bound = sign_license(f.a, l);
    auto b = parse_and_verify(bound, f.keys, kNow, kHw, 0, nullptr);
    REQUIRE(b.has_value());
    CHECK_EQ(b->license.machine.value_or(""), *machine_fingerprint(kHw));
    std::string lower(kHw);
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    CHECK(code(f, bound, kNow, lower) == Code::ok);
    CHECK(code(f, bound, kNow, "00000000-0000-0000-0000-000000000000") == Code::wrong_machine);
    const std::string spaced = " " + std::string(kHw);
    CHECK(code(f, bound, kNow, spaced) == Code::wrong_machine);
    std::string nodash(kHw);
    std::erase(nodash, '-');
    CHECK(code(f, bound, kNow, nodash) == Code::wrong_machine);
    const std::string t = sign_license(f.a, base(f));
    RevocationList rev;
    rev.revoked.push_back({base(f).id, "x", kNow});
    CHECK(code(f, t, kNow, kHw, 1, &rev) == Code::revoked);
}

// test_updates_covered
TEST(license_ported_updates_covered) {
    F f;
    License l = base(f);
    l.updates_until = kNow - 10;
    const std::string t = sign_license(f.a, l);
    auto r1 = parse_and_verify(t, f.keys, kNow, kHw, kNow - 20, nullptr);
    REQUIRE(r1.has_value());
    CHECK(r1->updates_covered);
    auto r2 = parse_and_verify(t, f.keys, kNow, kHw, kNow, nullptr);
    REQUIRE(r2.has_value());   // valid, just not covered
    CHECK(!r2->updates_covered);
    auto r3 = parse_and_verify(t, f.keys, kNow, kHw, 0, nullptr);   // no release time (Python None)
    REQUIRE(r3.has_value());
    CHECK(r3->updates_covered);
}

// test_canonical_form_rejections_even_with_valid_signature (the variants license_test.cpp does not make)
TEST(license_ported_canonical_variants) {
    F f;
    License l = base(f);
    l.seats = 1;
    l.customer.name = "Ann Example";
    const std::string canon = *license_payload_json(l);
    CHECK(code(f, signed_payload(f, canon)) == Code::ok);
    License zoe = l;
    zoe.customer.name = "Zo\xc3\xab";
    const std::vector<std::pair<std::string_view, std::string>> variants = {
        {"escaped non-ASCII", rep(*license_payload_json(zoe), "\xc3\xab", "\\u00eb")},
        {"escaped ASCII", rep(canon, "\"astrala\"", "\"\\u0061strala\"")},
        {"escaped slash", rep(canon, "\"astrala\"", "\"astr\\/ala\"")},
        {"exponent", rep(canon, "\"seats\":1", "\"seats\":1e0")},
        {"NaN", rep(canon, "\"seats\":1", "\"seats\":NaN")},
        {"BOM", "\xef\xbb\xbf" + canon},
        {"not UTF-8", rep(canon, "Ann", "\xff\xfe\xfd")},
        {"lone surrogate", rep(canon, "\"Ann Example\"", "\"\\ud800\"")},
        {"array", "[" + canon + "]"},
        {"too deep", rep(canon, "\"v\":1}", "\"v\":1,\"x\":{\"a\":{\"b\":{\"c\":{}}}}}")},
        {"negative zero", rep(canon, "\"seats\":1", "\"seats\":-0")},
        {"leading zero", rep(canon, "\"seats\":1", "\"seats\":01")},
    };
    for (const auto& [name, raw] : variants) {
        REQUIRE(raw != canon);
        const Code c = code(f, signed_payload(f, raw));
        if (c != Code::malformed) std::fprintf(stderr, "  variant %s: %s\n", std::string(name).c_str(), std::string(code_name(c)).c_str());
        CHECK(c == Code::malformed);
    }
    // depth exactly 4 is fine; unknown fields are signed and ignored (the keys stay sorted: "alg" first)
    std::string ok = rep(canon, "\"v\":1}", "\"v\":1,\"x\":{\"a\":{\"b\":{}}}}");
    ok = "{\"alg\":\"none\"," + ok.substr(1);
    CHECK(code(f, signed_payload(f, ok)) == Code::ok);
}

// test_field_types_and_ranges (cases license_schema_rejections does not make) and missing required keys
TEST(license_ported_field_types_and_ranges) {
    F f;
    License l = base(f);
    l.seats = 1;
    l.note = "n";
    l.machine.reset();
    const std::string canon = *license_payload_json(l);
    auto field = [&](std::string_view key) {   // the "key":value member text in canon
        const std::string k = std::format("\"{}\":", key);
        const auto at = canon.find(k);
        if (at == std::string::npos) return std::string();
        std::size_t i = at + k.size();
        int depth = 0;
        bool in_str = false;
        for (; i < canon.size(); ++i) {
            const char c = canon[i];
            if (in_str) {
                if (c == '\\') ++i;
                else if (c == '"') in_str = false;
                continue;
            }
            if (c == '"') in_str = true;
            else if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') {
                if (depth == 0) break;
                --depth;
            } else if (c == ',' && depth == 0) break;
        }
        return canon.substr(at, i - at);
    };
    const std::string id = std::string(field("id")).substr(6);
    std::string upper_id = id;
    for (auto& c : upper_id) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::string upper_kid = std::format("\"{}\"", f.a.pub.key_id);
    for (auto& c : upper_kid) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::vector<std::pair<std::string_view, std::string>> bad = {
        {"v", "true"}, {"id", "\"not-a-uuid\""}, {"id", upper_id}, {"id", "\"12345678-1234-1234-8234-123456789012\""},
        {"key_id", upper_kid}, {"key_id", "5"}, {"customer", "\"Ann\""}, {"customer", "{\"name\":\"" + std::string(201, 'x') + "\"}"},
        {"customer", "{\"email\":5,\"name\":\"A\"}"}, {"seats", "true"}, {"seats", "9007199254740992"},
        {"issued", "null"}, {"expires", "\"never\""}, {"expires", std::to_string(l.not_before)}, {"updates_until", "1.5"},
        {"machine", "\"" + std::string(64, 'A') + "\""}, {"trial", "null"}, {"note", "\"" + std::string(501, 'x') + "\""},
        {"note", "5"}, {"product", "null"}};
    for (const auto& [k, v] : bad) {
        const std::string member = field(k);
        REQUIRE(!member.empty());
        const std::string raw = rep(canon, member, std::format("\"{}\":{}", k, v));
        const Code c = code(f, signed_payload(f, raw));
        if (c != Code::malformed) std::fprintf(stderr, "  field %s=%s: %s\n", std::string(k).c_str(), v.substr(0, 30).c_str(), std::string(code_name(c)).c_str());
        CHECK(c == Code::malformed);
    }
    for (std::string_view k : {"v", "id", "product", "customer", "edition", "seats", "features", "issued", "not_before",
                               "expires", "updates_until", "machine", "trial"}) {
        const std::string member = field(k);
        REQUIRE(!member.empty());
        std::string raw = canon;
        const auto at = raw.find(member);
        if (at > 0 && raw[at - 1] == ',') raw.erase(at - 1, member.size() + 1);
        else raw.erase(at, member.size() + 1);
        const Code c = code(f, signed_payload(f, raw));
        CHECK(c == Code::malformed || c == Code::unknown_key);
    }
    // customer with null email / company and an extra member
    const std::string cust = field("customer");
    const std::string raw = rep(canon, cust, "\"customer\":{\"company\":null,\"email\":null,\"extra\":\"ignored\",\"name\":\"Ann\"}");
    auto got = parse_and_verify(signed_payload(f, raw), f.keys, kNow, kHw, 0, nullptr);
    REQUIRE(got.has_value());
    CHECK(!got->license.customer.email.has_value());
}

// test_signature_encoding_tricks
TEST(license_ported_signature_encoding_tricks) {
    F f;
    const std::string t = sign_license(f.a, base(f));
    const auto dot = t.rfind('.');
    const std::string head = t.substr(0, dot), s = t.substr(dot + 1);
    const Bytes der = *base64url_decode(s, 80);
    const Signature sig = *parse_signature_der(der);
    Bytes raw64(sig.r.begin(), sig.r.end());
    raw64.insert(raw64.end(), sig.s.begin(), sig.s.end());
    CHECK(code(f, head + "." + base64url_encode(raw64)) == Code::bad_signature);   // raw r||s, not DER
    Bytes trailing = der;
    trailing.push_back(0);
    CHECK(code(f, head + "." + base64url_encode(trailing)) == Code::bad_signature);
    CHECK(code(f, head + ".") == Code::malformed);
    // non-minimal DER: an extra leading zero in r
    const std::size_t lr = der[3];
    Bytes rb{0};
    rb.insert(rb.end(), der.begin() + 4, der.begin() + 4 + static_cast<std::ptrdiff_t>(lr));
    Bytes body{0x02, static_cast<std::uint8_t>(rb.size())};
    body.insert(body.end(), rb.begin(), rb.end());
    body.insert(body.end(), der.begin() + 4 + static_cast<std::ptrdiff_t>(lr), der.end());
    Bytes nonmin{0x30, static_cast<std::uint8_t>(body.size())};
    nonmin.insert(nonmin.end(), body.begin(), body.end());
    CHECK(code(f, head + "." + base64url_encode(nonmin)) == Code::bad_signature);
    CHECK(code(f, head + "." + s + "==") == Code::malformed);
    // a signature over the payload alone (without the prefix)
    const std::string p = head.substr(kLicensePrefix.size());
    CHECK(code(f, head + "." + base64url_encode(*normalize_signature_der(raw_sign(f.a, p)))) == Code::bad_signature);
    // r = 0
    Signature zero = sig;
    zero.r = Scalar{};
    CHECK(code(f, head + "." + base64url_encode(encode_signature_der(zero))) == Code::bad_signature);
}

// test_revocation_list_is_not_a_licence_and_vice_versa
TEST(license_ported_revocation_list_vs_licence) {
    F f;
    RevocationList list;
    list.key_id = f.a.pub.key_id;
    list.issued = kNow;
    list.revoked.push_back({base(f).id, "x", kNow});
    const std::string rl = sign_doc(f.a, kRevokedPrefix, *revocation_payload_json(list));
    CHECK(code(f, rl) == Code::malformed);
    CHECK(code(f, rep(rl, kRevokedPrefix, kLicensePrefix)) == Code::malformed);   // schema before signature
    CHECK(!parse_and_verify_revocations(sign_license(f.a, base(f)), f.keys).has_value());
    auto r = parse_and_verify_revocations(rl, f.keys);
    REQUIRE(r.has_value());
    CHECK_EQ(r->revoked.size(), std::size_t{1});
    CHECK_EQ(r->key_id, f.a.pub.key_id);
    RevocationList other;
    other.key_id = f.b.pub.key_id;
    other.issued = kNow;
    auto e = parse_and_verify_revocations(sign_doc(f.b, kRevokedPrefix, *revocation_payload_json(other)), f.keys);
    REQUIRE(!e.has_value());
    CHECK_EQ(e.error().code, std::string("unknown_key"));
}

// test_only_p256_keys_load (P-384 and Ed25519 SPKI PEMs, a key_id that does not match)
TEST(license_ported_only_p256_keys_load) {
    // SPKI of a P-384 key and of an Ed25519 key (public test values).
    const std::string p384 =
        "-----BEGIN PUBLIC KEY-----\n"
        "MHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEC2fPN6Ah4ZRv1z2EtmTn3ln3Vq1w+qjw\n"
        "3JqJt6TOdcOwSHf6tYYkm3jaWvUCMnc7uIG8D9jd2B3jnOLoS2rT0XcITdBqIz7s\n"
        "jeL1bfNy5H1D9OQHA9uOVupvG1zj2gmd\n"
        "-----END PUBLIC KEY-----\n";
    const std::string ed =
        "-----BEGIN PUBLIC KEY-----\n"
        "MCowBQYDK2VwAyEA11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo=\n"
        "-----END PUBLIC KEY-----\n";
    CHECK(!public_key_from_pem(p384, std::nullopt).has_value());
    CHECK(!public_key_from_pem(ed, std::nullopt).has_value());
    const auto a = key_a();
    auto k = public_key_from_pem(spki_pem(a.pub.point), std::nullopt);
    REQUIRE(k.has_value());
    CHECK_EQ(k->key_id, a.pub.key_id);
}

// test_low_s_required_and_dev_tool_normalises
TEST(license_ported_low_s_required) {
    F f;
    for (int i = 0; i < 20; ++i) {
        License l = base(f);
        l.note = std::format("n{}", i);
        const std::string t = sign_license(f.a, l);
        const auto dot = t.rfind('.');
        const Bytes der = *base64url_decode(t.substr(dot + 1), 80);
        CHECK(parse_signature_der(der).has_value());   // 1 <= s <= n/2
        CHECK(code(f, t) == Code::ok);
        CHECK(code(f, assemble(t.substr(0, dot), high_s_twin(der))) == Code::bad_signature);
    }
}

// test_check_order_decides_the_code
TEST(license_ported_check_order) {
    F f;
    const std::vector<PublicKey> only_a{f.a.pub};
    // malformed beats unknown_key
    License bad = base(f);
    bad.key_id = f.b.pub.key_id;
    const std::string bad_schema = rep(*license_payload_json(bad), "\"name\":\"Example Customer\"", "\"name\":\"\"");
    CHECK(code(f, sign_doc(f.b, kLicensePrefix, bad_schema)) == Code::malformed);
    // unknown_key beats wrong_product
    License uk = base(f);
    uk.key_id = f.b.pub.key_id;
    uk.product = "other";
    CHECK(code(f, sign_license(f.b, uk)) == Code::unknown_key);
    // bad_signature beats wrong_product; wrong_product beats expired
    License wp = base(f);
    wp.product = "other";
    wp.expires = kNow - 5;
    const std::string t = sign_license(f.a, wp);
    const auto dot = t.rfind('.');
    CHECK(code(f, assemble(t.substr(0, dot), high_s_twin(*base64url_decode(t.substr(dot + 1), 80)))) == Code::bad_signature);
    CHECK(code(f, t) == Code::wrong_product);
    // revoked beats expired
    License ex = base(f);
    ex.expires = kNow - 5;
    RevocationList rev;
    rev.revoked.push_back({ex.id, "x", kNow});
    CHECK(code(f, sign_license(f.a, ex), kNow, kHw, 1, &rev) == Code::revoked);
    // not_yet_valid beats wrong_machine; expired beats wrong_machine
    License ny = base(f);
    ny.not_before = kNow + 10;
    ny.machine = *machine_fingerprint(kHw);
    CHECK(code(f, sign_license(f.a, ny), kNow, "") == Code::not_yet_valid);
    License em = base(f);
    em.expires = kNow - 5;
    em.machine = *machine_fingerprint(kHw);
    CHECK(code(f, sign_license(f.a, em), kNow, "") == Code::expired);
    // retired beats wrong_product
    std::vector<PublicKey> retired{f.a.pub};
    retired[0].retired_after = kNow - 50;
    License rp = base(f);
    rp.issued = kNow - 49;
    rp.product = "x";
    CHECK(verify_license(VerifyInput{sign_license(f.a, rp), retired, kNow, kHw, 0, nullptr}).code == Code::retired_key);
    License at_cut = base(f);
    at_cut.issued = kNow - 50;
    at_cut.not_before = kNow - 50;
    CHECK(verify_license(VerifyInput{sign_license(f.a, at_cut), retired, kNow, kHw, 0, nullptr}).code == Code::ok);
    RevocationList rl;
    rl.key_id = f.a.pub.key_id;
    rl.issued = kNow;
    auto rr = parse_and_verify_revocations(sign_doc(f.a, kRevokedPrefix, *revocation_payload_json(rl)), retired);
    REQUIRE(!rr.has_value());
    CHECK_EQ(rr.error().code, std::string("retired_key"));
}

// test_reference_field_limits
TEST(license_ported_reference_field_limits) {
    F f;
    auto ok = [&](License l) {
        auto p = license_payload_json(l);
        if (!p) return false;
        const Code c = code(f, signed_payload(f, *p));
        return c == Code::ok;
    };
    License l = base(f);
    std::string e200, e201;
    for (int i = 0; i < 200; ++i) e200 += "\xc3\xa9";
    e201 = e200 + "\xc3\xa9";
    { License x = l; x.customer.name = "   "; CHECK(ok(x)); }
    { License x = l; x.customer.name = e200; CHECK(ok(x)); }
    { License x = l; x.customer.name = e201; CHECK(!ok(x)); }
    { License x = l; x.customer.email = std::string(254, 'e'); CHECK(ok(x)); }
    { License x = l; x.customer.email = std::string(255, 'e'); CHECK(!ok(x)); }
    { License x = l; x.features = {""}; CHECK(!ok(x)); }
    { License x = l; x.features = {std::string(64, 'f')}; CHECK(ok(x)); }
    { License x = l; x.features = {std::string(65, 'f')}; CHECK(!ok(x)); }
    {
        License x = l;
        x.features.clear();
        for (int i = 0; i < 65; ++i) x.features.push_back(std::format("f{:02}", i));
        CHECK(!ok(x));
    }
    { License x = l; x.seats = 1'000'000; CHECK(ok(x)); }
    { License x = l; x.seats = 1'000'001; CHECK(!ok(x)); }
    { License x = l; x.issued = kMaxTime; CHECK(ok(x)); }
    { License x = l; x.issued = kMaxTime + 1; CHECK(!ok(x)); }
    { License x = l; x.product = ""; CHECK(!ok(x)); }
    { License x = l; x.product = std::string(65, 'p'); CHECK(!ok(x)); }
    { License x = l; x.note.reset(); CHECK(ok(x)); }
    { License x = l; x.note = std::string(500, 'n'); CHECK(ok(x)); }
    // the oversize values the C++ serializer refuses are also refused when signed by hand
    const std::string canon = *license_payload_json(l);
    CHECK(code(f, signed_payload(f, rep(canon, "\"seats\":5", "\"seats\":1000001"))) == Code::malformed);
}

// test_revocation_list_limits
TEST(license_ported_revocation_list_limits) {
    F f;
    RevocationList big;
    big.key_id = f.a.pub.key_id;
    big.issued = kNow;
    std::mt19937_64 rng(42);
    auto uuid = [&rng] {
        const std::uint64_t a = rng(), b = rng();
        return std::format("{:08x}-{:04x}-4{:03x}-8{:03x}-{:012x}", a >> 32, (a >> 16) & 0xffff, a & 0xfff, (b >> 48) & 0xfff,
                           b & 0xffffffffffffULL);
    };
    for (int i = 0; i < 10'001; ++i) big.revoked.push_back({uuid(), "x", kNow});
    auto payload = revocation_payload_json(big);
    if (payload) {   // the serializer may refuse 10,001 itself; a hand-signed list must be refused on reading
        const std::string text = sign_doc(f.a, kRevokedPrefix, *payload);
        CHECK(text.size() <= kMaxRevocationBytes);
        auto r = parse_and_verify_revocations(text, f.keys);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("malformed"));
    }
    big.revoked.pop_back();
    auto ok = parse_and_verify_revocations(sign_doc(f.a, kRevokedPrefix, *revocation_payload_json(big)), f.keys);
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->revoked.size(), std::size_t{10'000});
    auto tl = parse_and_verify_revocations(std::string(kRevokedPrefix) + std::string(kMaxRevocationBytes + 1, 'A'), f.keys);
    REQUIRE(!tl.has_value());
    CHECK_EQ(tl.error().code, std::string("too_large"));
    RevocationList one;
    one.key_id = f.a.pub.key_id;
    one.issued = kNow;
    one.revoked.push_back({uuid(), "r", kNow});
    const std::string good = *revocation_payload_json(one);
    const std::string long_reason = rep(good, "\"reason\":\"r\"", "\"reason\":\"" + std::string(201, 'x') + "\"");
    REQUIRE(long_reason != good);
    CHECK(!parse_and_verify_revocations(sign_doc(f.a, kRevokedPrefix, long_reason), f.keys).has_value());
}

// test_evaluate_trial_seats_and_rollback_floor, test_evaluate_trial_states, test_evaluate_licensed_expired_invalid_seats,
// test_evaluate_clock_rollback (the assertions state_test.cpp does not make)
TEST(license_ported_evaluate) {
    F f;
    auto ev = [&](std::optional<std::string_view> text, std::int64_t now, std::optional<std::int64_t> first_run,
                  std::int64_t high_water = 0, std::int64_t seats = 1) {
        StateInput in;
        in.license_text = text;
        in.keys = f.keys;
        in.now = now;
        in.first_run = first_run;
        in.high_water = high_water;
        in.machine_uuid = kHw;
        in.seats_in_use = seats;
        return evaluate(in);
    };
    CHECK(ev(std::nullopt, kNow, std::nullopt, 0, 5).status == Status::trial);
    auto st = ev(std::nullopt, kNow, std::nullopt, 0, 6);
    CHECK(st.status == Status::over_seats && st.trial_days_left == 14 && st.seats == 5);
    st = ev(std::nullopt, kNow - 3 * kDay, kNow, 0);   // the first-run time is part of the rollback floor
    CHECK(st.clock_rollback && st.effective_now == kNow && st.new_high_water == kNow);
    st = ev(std::nullopt, kNow, std::nullopt);
    CHECK(st.status == Status::trial && st.trial_days_left == 14 && st.first_run == kNow);
    st = ev(std::nullopt, kNow, kNow - 13 * kDay - kDay / 2);
    CHECK(st.status == Status::trial && st.trial_days_left == 1);
    {
        StateInput in;
        in.keys = f.keys;
        in.now = kNow;
        in.first_run = kNow - 2 * kDay;
        in.trial_seconds = 0;
        CHECK(evaluate(in).status == Status::trial_expired);
    }
    License l = base(f);
    l.seats = 3;
    l.features = {"sso"};
    const std::string t3 = sign_license(f.a, l);
    st = ev(t3, kNow, kNow - 99 * kDay, 0, 3);
    CHECK(st.status == Status::licensed && st.edition == "team");
    CHECK(std::ranges::find(st.features, "sso") != st.features.end());
    CHECK(std::ranges::find(st.features, "x") == st.features.end());
    CHECK(ev(t3, kNow, kNow, 0, 4).status == Status::over_seats);
    License ex = base(f);
    ex.expires = kNow - 1;
    st = ev(sign_license(f.a, ex), kNow, kNow);
    CHECK(st.status == Status::expired && st.reason == Code::expired);
    License uk = base(f);
    uk.key_id = f.b.pub.key_id;
    st = ev(sign_license(f.b, uk), kNow, kNow);
    CHECK(st.status == Status::invalid && st.reason == Code::unknown_key);
    License m = base(f);
    m.machine = *machine_fingerprint(kHw);
    {
        StateInput in;
        const std::string tm = sign_license(f.a, m);
        in.license_text = tm;
        in.keys = f.keys;
        in.now = kNow;
        in.machine_uuid = "FFFFFFFF-0000-0000-0000-000000000000";
        st = evaluate(in);
        CHECK(st.status == Status::invalid && st.reason == Code::wrong_machine);
    }
    License uu = base(f);
    uu.updates_until = kNow - 5;
    {
        StateInput in;
        const std::string tu = sign_license(f.a, uu);
        in.license_text = tu;
        in.keys = f.keys;
        in.now = kNow;
        in.app_release_time = kNow;
        st = evaluate(in);
        CHECK(st.status == Status::licensed && !st.updates_covered);
    }
    // the high-water mark only moves forward
    CHECK_EQ(ev(std::nullopt, kNow + 5, kNow, kNow).new_high_water, kNow + 5);
    CHECK_EQ(ev(std::nullopt, kNow - 5, kNow, kNow).new_high_water, kNow);
    st = ev(std::nullopt, kNow - 47 * 3600, kNow - 2 * kDay, kNow);
    CHECK(!st.clock_rollback && st.effective_now == kNow - 47 * 3600);
}

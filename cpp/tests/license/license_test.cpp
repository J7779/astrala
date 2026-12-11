#include "astrala/license/license.hpp"

#include <random>

#include "astrala/license/cjson.hpp"
#include "signer.hpp"
#include "test.hpp"

using namespace astrala::license;
using namespace astrala::license::testing;

namespace {

// Signed in Python with key A (cryptography 51, low-S normalised); payload has non-ASCII text and escapes.
constexpr std::string_view kPythonVector =
    "ASTRALA-LICENSE-1.eyJjdXN0b21lciI6eyJjb21wYW55Ijoiw5xuw69jb2RlIEdtYkgiLCJlbWFpbCI6InpvZUBleGFtcGxlLmNvbSIsIm5h"
    "bWUiOiJab8OrIE3DvGxsZXIg4oCTIOadseS6rCJ9LCJlZGl0aW9uIjoidGVhbSIsImV4cGlyZXMiOjE3OTY1MzYwMDAsImZlYXR1cmVzIjpbImFw"
    "aSIsInNzbyJdLCJpZCI6IjNmMWMyYjRlLTVkNmEtNGI3Yy04ZDllLTBmMWEyYjNjNGQ1ZSIsImlzc3VlZCI6MTc2NTAwMDAwMCwia2V5X2lkIjoi"
    "NzUxZjQ2NDE3YmFmZmIyZiIsIm1hY2hpbmUiOm51bGwsIm5vdF9iZWZvcmUiOjE3NjUwMDAwMDAsIm5vdGUiOiJsaW5lMVxubGluZTIgXCJxXCIg"
    "XHUwMDAxIiwicHJvZHVjdCI6ImFzdHJhbGEiLCJzZWF0cyI6NSwidHJpYWwiOmZhbHNlLCJ1cGRhdGVzX3VudGlsIjoxNzk2NTM2MDAwLCJ2Ijox"
    "fQ.MEQCIHhVU58TyGC3uzyQ8dMAZG02hrJZIiKAzW0_9kYqJt2hAiAlUJqv8jTnulQGN7I05wgB7IthhTsHyx6CXuyMRfho3w";

constexpr std::string_view kUuid = "0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0";

struct Fixture {
    TestKey a = key_a();
    TestKey b = key_b();
    std::vector<PublicKey> keys{a.pub};
};

Code code_of(const Fixture& f, std::string_view text, std::int64_t now = kT0 + 10,
             const RevocationList* rev = nullptr, std::string_view uuid = kUuid,
             std::int64_t release = kT0) {
    return verify_license(VerifyInput{text, f.keys, now, uuid, release, rev}).code;
}

std::string with_payload(const Fixture& f, std::string_view payload) {
    return sign_doc(f.a, kLicensePrefix, payload);
}

std::string replace(std::string s, std::string_view from, std::string_view to) {
    const auto at = s.find(from);
    if (at != std::string::npos) s.replace(at, from.size(), to);
    return s;
}

}   // namespace

TEST(license_python_vector_verifies) {
    Fixture f;
    auto r = parse_and_verify(kPythonVector, f.keys, kT0 + 10, "", kT0, nullptr);
    REQUIRE(r.has_value());
    CHECK_EQ(r->license.customer.name, std::string("Zo\xc3\xab M\xc3\xbcller \xe2\x80\x93 \xe6\x9d\xb1\xe4\xba\xac"));
    CHECK_EQ(r->license.seats, std::int64_t{5});
    CHECK(r->license.has_feature("sso"));
    CHECK(!r->license.has_feature("nope"));
    CHECK(r->license.note.has_value());
    CHECK(r->updates_covered);
    // Re-serialising the parsed licence reproduces Python's canonical bytes exactly.
    auto again = license_payload_json(r->license);
    if (!again) std::fputs(again.error().message.c_str(), stderr);
    REQUIRE(again.has_value());
    CHECK_EQ(*again, r->license.payload_json);
}

TEST(license_round_trip_and_codes) {
    Fixture f;
    const License lic = sample_license(f.a.pub.key_id);
    const std::string text = sign_license(f.a, lic);
    CHECK(code_of(f, text) == Code::ok);
    CHECK(code_of(f, "  " + text + "\r\n") == Code::ok);   // file with a newline
    // Each error code.
    CHECK(code_of(f, "garbage") == Code::malformed);
    CHECK(code_of(f, std::string(kMaxLicenseBytes + 1, 'A')) == Code::too_large);
    CHECK(code_of(f, text, kT0 - 1) == Code::not_yet_valid);
    CHECK(code_of(f, text, *lic.expires) == Code::expired);
    CHECK(code_of(f, text, *lic.expires - 1) == Code::ok);
    {
        Fixture other;
        other.keys = {other.b.pub};
        CHECK(code_of(other, text) == Code::unknown_key);
    }
    {
        License wrong = lic;
        wrong.product = "other";
        CHECK(code_of(f, sign_license(f.a, wrong)) == Code::wrong_product);
    }
    {
        RevocationList rev;
        rev.revoked.push_back({lic.id, "refund", kT0});
        CHECK(code_of(f, text, kT0 + 10, &rev) == Code::revoked);
        RevocationList other;
        other.revoked.push_back({"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "x", kT0});
        CHECK(code_of(f, text, kT0 + 10, &other) == Code::ok);
    }
    {
        // Signed by key B but claiming key A's key_id -> bad_signature.
        CHECK(code_of(f, sign_license(f.b, lic)) == Code::bad_signature);
    }
    {
        auto r = parse_and_verify(text, f.keys, kT0 - 1, kUuid, kT0, nullptr);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("not_yet_valid"));
    }
}

TEST(license_updates_ended_is_a_status) {
    Fixture f;
    const License lic = sample_license(f.a.pub.key_id);
    const std::string text = sign_license(f.a, lic);
    const auto o = verify_license(VerifyInput{text, f.keys, kT0 + 10, kUuid, *lic.updates_until + 1, nullptr});
    CHECK(o.code == Code::updates_ended);
    CHECK(!o.updates_covered);
    auto r = parse_and_verify(text, f.keys, kT0 + 10, kUuid, *lic.updates_until + 1, nullptr);
    REQUIRE(r.has_value());
    CHECK(!r->updates_covered);
    auto r2 = parse_and_verify(text, f.keys, kT0 + 10, kUuid, *lic.updates_until, nullptr);
    REQUIRE(r2.has_value());
    CHECK(r2->updates_covered);
    License forever = lic;
    forever.updates_until.reset();
    forever.expires.reset();
    auto r3 = parse_and_verify(sign_license(f.a, forever), f.keys, kT0 + 1000 * 86400LL, kUuid, kMaxTime, nullptr);
    REQUIRE(r3.has_value());
    CHECK(r3->updates_covered);
}

TEST(license_retired_key) {
    Fixture f;
    License lic = sample_license(f.a.pub.key_id);
    f.keys[0].retired_after = kT0 - 1;
    CHECK(code_of(f, sign_license(f.a, lic)) == Code::retired_key);
    f.keys[0].retired_after = kT0;   // issued == retired_after is still accepted
    CHECK(code_of(f, sign_license(f.a, lic)) == Code::ok);
    // Two keys: old retired, new active.
    f.keys.push_back(f.b.pub);
    lic.key_id = f.b.pub.key_id;
    lic.issued = kT0 + 100;
    CHECK(code_of(f, sign_license(f.b, lic), kT0 + 200) == Code::ok);
}

TEST(license_machine_binding) {
    Fixture f;
    License lic = sample_license(f.a.pub.key_id);
    lic.machine = *machine_fingerprint(kUuid);
    const std::string text = sign_license(f.a, lic);
    CHECK(code_of(f, text) == Code::ok);
    CHECK(code_of(f, text, kT0 + 10, nullptr, "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0") == Code::ok);   // any case
    CHECK(code_of(f, text, kT0 + 10, nullptr, "1F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0") == Code::wrong_machine);
    CHECK(code_of(f, text, kT0 + 10, nullptr, "") == Code::wrong_machine);
    // Fingerprint definition: sha256("astrala-machine-v1:" + UPPER(uuid)).
    const std::string fp = *machine_fingerprint(kUuid);
    CHECK_EQ(fp, sha256_hex(std::string("astrala-machine-v1:") + std::string(kUuid)));
    CHECK(!machine_fingerprint("not-a-uuid"));
}

TEST(license_schema_rejections) {
    Fixture f;
    const License lic = sample_license(f.a.pub.key_id);
    const std::string good = *license_payload_json(lic);
    CHECK(code_of(f, with_payload(f, good)) == Code::ok);
    const std::vector<std::pair<std::string_view, std::string_view>> edits = {
        {"\"v\":1", "\"v\":2"},
        {"\"seats\":5", "\"seats\":0"},
        {"\"seats\":5", "\"seats\":\"5\""},
        {"\"edition\":\"team\"", "\"edition\":\"gold\""},
        {"\"trial\":false", "\"trial\":0"},
        {"\"machine\":null", "\"machine\":\"ABC\""},
        {"\"features\":[\"api\",\"sso\"]", "\"features\":[1]"},
        {"\"features\":[\"api\",\"sso\"]", "\"features\":\"api\""},
        {"\"id\":\"3f1c2b4e-5d6a-4b7c-8d9e-0f1a2b3c4d5e\"", "\"id\":\"3F1C2B4E-5D6A-4B7C-8D9E-0F1A2B3C4D5E\""},
        {"\"id\":\"3f1c2b4e-5d6a-4b7c-8d9e-0f1a2b3c4d5e\"", "\"id\":\"3f1c2b4e-5d6a-1b7c-8d9e-0f1a2b3c4d5e\""},
        {"\"issued\":1765000000", "\"issued\":-1"},
        {"\"name\":\"Example Customer\"", "\"name\":\"\""},
        {"\"seats\":5", "\"seats\":5.0"},
        {"\"seats\":5", "\"seats\": 5"},
    };
    for (const auto& [from, to] : edits) {
        const std::string payload = replace(good, from, to);
        REQUIRE(payload != good);
        CHECK(code_of(f, with_payload(f, payload)) == Code::malformed);
    }
    // Removing a required key.
    CHECK(code_of(f, with_payload(f, replace(good, ",\"trial\":false", ""))) == Code::malformed);
    // expires before not_before.
    License bad = lic;
    bad.expires = lic.not_before;
    CHECK(!license_payload_json(bad));
    // Name of 200 code points is fine, 201 is not.
    License longname = lic;
    longname.customer.name.clear();
    for (int i = 0; i < 200; ++i) longname.customer.name += "\xc3\xa9";
    CHECK(license_payload_json(longname).has_value());
    longname.customer.name += "x";
    CHECK(!license_payload_json(longname));
    // Unknown fields are ignored but signed.
    const std::string extra = replace(good, "\"v\":1}", "\"v\":1,\"zz_future\":{\"a\":[1]}}");
    REQUIRE(extra != good);
    CHECK(code_of(f, with_payload(f, extra)) == Code::ok);
    // ... and too deep is refused.
    const std::string deep = replace(good, "\"v\":1}", "\"v\":1,\"zz\":[[[[1]]]]}");
    CHECK(code_of(f, with_payload(f, deep)) == Code::malformed);
}

TEST(license_canonical_rejections_are_signed_but_refused) {
    Fixture f;
    const std::string good = *license_payload_json(sample_license(f.a.pub.key_id));
    // Each variant is validly signed - only the canonical-form check refuses it.
    const std::vector<std::string> variants = {
        replace(good, "\"seats\":5", "\"seats\":5 "),
        replace(good, "{\"customer\"", "{ \"customer\""),
        replace(good, "\"edition\":\"team\"", "\"edition\":\"t\\u0065am\""),
        replace(good, "\"seats\":5,\"trial\":false", "\"trial\":false,\"seats\":5"),
        replace(good, "\"v\":1}", "\"v\":1,\"v\":1}"),
        good + "\n",
    };
    for (const auto& p : variants) {
        REQUIRE(p != good);
        CHECK(code_of(f, with_payload(f, p)) == Code::malformed);
    }
}

TEST(license_envelope_rejections) {
    Fixture f;
    const std::string text = sign_license(f.a, sample_license(f.a.pub.key_id));
    const auto dot = text.rfind('.');
    const std::string signed_part = text.substr(0, dot);
    const std::string sig_part = text.substr(dot + 1);
    CHECK(code_of(f, "astrala-license-1." + text.substr(kLicensePrefix.size())) == Code::malformed);
    CHECK(code_of(f, "ASTRALA-LICENSE-2." + text.substr(kLicensePrefix.size())) == Code::malformed);
    CHECK(code_of(f, text + ".x") == Code::malformed);
    CHECK(code_of(f, signed_part) == Code::malformed);
    CHECK(code_of(f, signed_part + ".") == Code::malformed);
    CHECK(code_of(f, signed_part + "." + sig_part + "=") == Code::malformed);
    CHECK(code_of(f, replace(text, ".", ". ")) == Code::malformed);
    // A revocation list is not a licence (domain separation by prefix).
    CHECK(code_of(f, "ASTRALA-REVOKED-1." + text.substr(kLicensePrefix.size())) == Code::malformed);
    // Malleated high-S twin is refused.
    const auto der = *base64url_decode(sig_part, 72);
    CHECK(code_of(f, assemble(signed_part, high_s_twin(der))) == Code::bad_signature);
    // Signature from a different message.
    CHECK(code_of(f, assemble(signed_part, *normalize_signature_der(raw_sign(f.a, "other")))) ==
          Code::bad_signature);
    // 8 KB limit: a licence padded with a long unknown field just over the limit.
    const std::string good = *license_payload_json(sample_license(f.a.pub.key_id));
    const std::string big = replace(good, "\"v\":1}", "\"v\":1,\"zz\":\"" + std::string(6000, 'x') + "\"}");
    CHECK(code_of(f, with_payload(f, big)) == Code::too_large);
}

TEST(license_truncation_and_mutation_loop) {
    Fixture f;
    License lic = sample_license(f.a.pub.key_id);
    lic.note = "Zo\xc3\xab \"quoted\" \n";
    lic.machine = *machine_fingerprint(kUuid);
    const std::vector<std::string> samples = {sign_license(f.a, lic), std::string(kPythonVector)};
    for (const auto& s : samples) {
        for (std::size_t i = 0; i < s.size(); ++i) CHECK(code_of(f, s.substr(0, i)) != Code::ok);
    }
    std::mt19937_64 rng(0xA57A1A);
    int accepted = 0;
    constexpr int kIterations = 4000;
    for (int it = 0; it < kIterations; ++it) {
        std::string m = samples[static_cast<std::size_t>(it) % samples.size()];
        const int edits = 1 + static_cast<int>(rng() % 3);
        for (int e = 0; e < edits; ++e) {
            const std::size_t pos = rng() % (m.size() + 1);
            switch (rng() % 3) {
                case 0:
                    if (pos < m.size()) m[pos] = static_cast<char>(m[pos] ^ static_cast<char>(1U << (rng() % 8)));
                    break;
                case 1: m.insert(pos, 1, static_cast<char>(rng() % 256)); break;
                default:
                    if (pos < m.size()) m.erase(pos, 1);
            }
        }
        const Outcome o = verify_license(VerifyInput{m, f.keys, kT0 + 10, kUuid, kT0, nullptr});
        if (o.code == Code::ok) {
            ++accepted;
            // Only acceptable if, after trimming whitespace, it is byte-identical to a valid sample.
            std::string_view t = m;
            while (!t.empty() && (t.front() == ' ' || t.front() == '\t' || t.front() == '\r' || t.front() == '\n')) {
                t.remove_prefix(1);
            }
            while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r' || t.back() == '\n')) {
                t.remove_suffix(1);
            }
            CHECK(t == samples[0] || t == samples[1]);
        }
    }
    std::fputs(std::format("  mutation loop: {} iterations, {} accepted (identical after trim)\n", kIterations,
                           accepted)
                   .c_str(),
               stderr);
}

TEST(license_revocation_list) {
    Fixture f;
    RevocationList list;
    list.key_id = f.a.pub.key_id;
    list.issued = kT0 + 50;
    list.revoked.push_back({"3f1c2b4e-5d6a-4b7c-8d9e-0f1a2b3c4d5e", "chargeback", kT0 + 40});
    const std::string text = sign_doc(f.a, kRevokedPrefix, *revocation_payload_json(list));
    auto r = parse_and_verify_revocations(text, f.keys);
    REQUIRE(r.has_value());
    CHECK(r->contains("3f1c2b4e-5d6a-4b7c-8d9e-0f1a2b3c4d5e"));
    CHECK_EQ(r->issued, kT0 + 50);
    // Tampered, wrong key, wrong prefix, retired.
    CHECK(!parse_and_verify_revocations(replace(text, "ASTRALA-REVOKED-1.", "ASTRALA-LICENSE-1."), f.keys));
    std::vector<PublicKey> only_b{f.b.pub};
    CHECK(!parse_and_verify_revocations(text, only_b));
    auto retired = f.keys;
    retired[0].retired_after = kT0;
    CHECK(!parse_and_verify_revocations(text, retired));
    const auto dot = text.rfind('.');
    const std::string forged = sign_doc(f.b, kRevokedPrefix, *revocation_payload_json(list));
    CHECK(!parse_and_verify_revocations(text.substr(0, dot) + forged.substr(forged.rfind('.')), f.keys));
    for (std::size_t i = 0; i < text.size(); i += 7) CHECK(!parse_and_verify_revocations(text.substr(0, i), f.keys));
}

TEST(license_decode_unverified) {
    Fixture f;
    const std::string text = sign_license(f.a, sample_license(f.a.pub.key_id));
    auto lic = decode_unverified(text);
    REQUIRE(lic.has_value());
    CHECK_EQ(lic->customer.name, std::string("Example Customer"));
    CHECK(!decode_unverified("ASTRALA-LICENSE-1.e30.AA"));   // {} - schema fails
}

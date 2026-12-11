// astrala-dev-license (replaces tools/dev_license.py): throwaway keys outside the repository only; licences and
// revocation lists it signs are accepted by the app's own verifier (license::parse_and_verify and
// parse_and_verify_revocations); a changed licence, a licence under another key, and a licence for another Mac are
// refused; the private key never appears on standard output or standard error.
#include <sys/stat.h>

#include <string>

#include "astrala/base/json.hpp"
#include "astrala/license/keys.hpp"
#include "astrala/license/license.hpp"
#include "support.hpp"
#include "test.hpp"
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#endif

using namespace astrala::buildtools::test_support;
namespace lic = astrala::license;

namespace {

constexpr std::int64_t kNow = 1'800'000'000;   // 2027-01-15

std::string bin() { return tool("astrala-dev-license").string(); }

std::string first_line(const std::string& s) { return s.substr(0, s.find('\n')); }

std::vector<lic::PublicKey> keys_of(const stdfs::path& dir) {
    std::vector<lic::PublicKey> out;
    if (auto k = lic::public_key_from_pem(read(dir / "public.pem"), std::nullopt)) out.push_back(*k);
    return out;
}

std::string private_body(const stdfs::path& dir) {
    // The base64 body of private.pem (what must never be printed).
    const std::string pem = read(dir / "private.pem");
    const auto a = pem.find('\n'), b = pem.find("-----END");
    return a == std::string::npos || b == std::string::npos ? std::string() : pem.substr(a + 1, b - a - 1);
}

}   // namespace

TEST(dev_license_keygen_issue_verify_and_tamper) {
    OutsideDir d("devlic");
    const auto dir = d.path() / "keys";
    auto r = run({bin(), "keygen", "--dir", dir.string()});
    REQUIRE(r.code == 0);
#if ASTRALA_WINDOWS
    CHECK(astrala::test::win::owner_only((dir / "private.pem")));   // 0600: a protected owner-only DACL
#else
    struct stat st{};
    REQUIRE(::stat((dir / "private.pem").c_str(), &st) == 0);
    CHECK_EQ(st.st_mode & 0777u, 0600u);
#endif
    const auto keys_json = astrala::Json::parse(read(dir / "license_keys.json"));
    REQUIRE(keys_json.has_value());
    CHECK(contains(read(dir / "license_keys.json"), "THROWAWAY"));
    CHECK((*keys_json)["required"].truthy());
    const std::string secret = private_body(dir);
    REQUIRE(secret.size() > 40);
    CHECK(!contains(r.output, secret.substr(0, 40)));
    // A second keygen into the same folder refuses to overwrite the key.
    CHECK(run({bin(), "keygen", "--dir", dir.string()}).code != 0);

    const auto keys = keys_of(dir);
    REQUIRE(keys.size() == 1);
    r = run({bin(), "issue", "--dir", dir.string(), "--name", "Ada Tester", "--email", "ada@example.com", "--edition", "team",
             "--seats", "3", "--features", "a,b", "--days", "30", "--updates-days", "10", "--now", std::to_string(kNow)});
    REQUIRE(r.code == 0);
    CHECK(!contains(r.output, secret.substr(0, 40)));
    const std::string text = first_line(r.output);
    auto v = lic::parse_and_verify(text, keys, kNow + 60, "", kNow, nullptr);
    REQUIRE(v.has_value());
    CHECK_EQ(v->license.customer.name, std::string("Ada Tester"));
    CHECK_EQ(v->license.seats, std::int64_t{3});
    CHECK(v->license.has_feature("b"));
    CHECK(v->license.expires.has_value() && *v->license.expires == kNow + 30 * 86400);
    CHECK(lic::is_uuid_v4(v->license.id));
    // Expired after 30 days.
    CHECK(!lic::parse_and_verify(text, keys, kNow + 31 * 86400, "", kNow, nullptr).has_value());
    // Every single-character change of the licence text is refused.
    int accepted = 0;
    for (std::size_t i = 0; i < text.size(); i += 7) {
        std::string bad = text;
        bad[i] = bad[i] == 'A' ? 'B' : 'A';
        if (bad != text && lic::parse_and_verify(bad, keys, kNow + 60, "", kNow, nullptr).has_value()) ++accepted;
    }
    CHECK_EQ(accepted, 0);
    // Another key pair does not accept it.
    const auto other = d.path() / "other";
    REQUIRE(run({bin(), "keygen", "--dir", other.string()}).code == 0);
    CHECK(!lic::parse_and_verify(text, keys_of(other), kNow + 60, "", kNow, nullptr).has_value());
}

TEST(dev_license_machine_binding_and_revocation) {
    OutsideDir d("devlic-rev");
    const auto dir = d.path() / "keys";
    REQUIRE(run({bin(), "keygen", "--dir", dir.string(), "--not-required"}).code == 0);
    const auto keys_json = astrala::Json::parse(read(dir / "license_keys.json"));
    REQUIRE(keys_json.has_value());
    CHECK(!(*keys_json)["required"].truthy());
    const auto keys = keys_of(dir);
    REQUIRE(keys.size() == 1);
    const std::string uuid = "12345678-90AB-CDEF-1234-567890ABCDEF";
    const auto fp = lic::machine_fingerprint(uuid);
    REQUIRE(fp.has_value());
    auto r = run({bin(), "issue", "--dir", dir.string(), "--name", "M", "--machine-code", *fp, "--now", std::to_string(kNow)});
    REQUIRE(r.code == 0);
    const std::string text = first_line(r.output);
    CHECK(lic::parse_and_verify(text, keys, kNow + 1, uuid, kNow, nullptr).has_value());
    CHECK(!lic::parse_and_verify(text, keys, kNow + 1, "AAAAAAAA-90AB-CDEF-1234-567890ABCDEF", kNow, nullptr).has_value());
    const auto id = lic::decode_unverified(text);
    REQUIRE(id.has_value());

    r = run({bin(), "revoke", "--dir", dir.string(), "--id", id->id, "--reason", std::string(300, 'x'), "--now", std::to_string(kNow + 100)});
    REQUIRE(r.code == 0);
    auto list = lic::parse_and_verify_revocations(first_line(r.output), keys);
    REQUIRE(list.has_value());
    CHECK(list->contains(id->id));
    CHECK_EQ(list->revoked.front().reason.size(), std::size_t{200});
    CHECK(!lic::parse_and_verify(text, keys, kNow + 200, uuid, kNow, &*list).has_value());
    std::string bad = first_line(r.output);
    bad[bad.size() / 2] = bad[bad.size() / 2] == 'A' ? 'B' : 'A';
    CHECK(!lic::parse_and_verify_revocations(bad, keys).has_value());
}

TEST(dev_license_refuses_the_repository_and_bad_arguments) {
    const auto inside = scratch("devlic-inside");
    auto r = run({bin(), "keygen", "--dir", (inside / "k").string()});
    CHECK(r.code != 0);
    CHECK(contains(r.output, "inside the repository"));
    CHECK(!stdfs::exists(inside / "k" / "private.pem"));
    CHECK_EQ(run({bin()}).code, 2);
    CHECK_EQ(run({bin(), "issue", "--dir", "/nonexistent"}).code, 2);   // --name missing
    OutsideDir d("devlic-args");
    REQUIRE(run({bin(), "keygen", "--dir", (d.path() / "k").string()}).code == 0);
    CHECK(run({bin(), "issue", "--dir", (d.path() / "k").string(), "--name", "x", "--seats", "abc"}).code != 0);
    // A licence written with --out inside the repository is refused.
    r = run({bin(), "issue", "--dir", (d.path() / "k").string(), "--name", "x", "--out", (inside / "l.txt").string()});
    CHECK(r.code != 0);
    CHECK(!stdfs::exists(inside / "l.txt"));
}

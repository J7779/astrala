// astrala-sign-update-feed (replaces tools/sign_update_feed.py): keys only outside the repository, mode 0600, never
// overwritten, never printed; a feed it signs is accepted by the app's own verifier (crypto::verify_update_feed) and
// field checks (feat_helpers::appupdate::parse_feed); a changed feed, another key, a plain-http or foreign-host download and
// out-of-range expiry are refused.
#include <sys/stat.h>

#include <string>

#include "astrala/base/json.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "astrala/feat_helpers/appupdate.hpp"
#include "support.hpp"
#include "test.hpp"
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#endif

using namespace astrala::buildtools::test_support;
using astrala::Json;

namespace {

constexpr std::string_view kFeedUrl = "https://updates.example.com/astrala/feed.json";
constexpr std::int64_t kNow = 1'800'000'000;

std::string bin() { return tool("astrala-sign-update-feed").string(); }

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

std::string feed(std::string_view download_url) {
    return Json::object({{"version", "3.1.0"},
                         {"released", "2027-01-10"},
                         {"notes", "Fixes."},
                         {"minimum_os", "14.0"},
                         {"critical", false},
                         {"downloads", Json::object({{"macos-arm64", Json::object({{"url", std::string(download_url)},
                                                                                   {"sha256", std::string(64, 'a')},
                                                                                   {"size", 123456}})}})}})
        .dump();
}

}   // namespace

TEST(feed_tool_keys_sign_verify_and_tamper) {
    OutsideDir d("feed");
    const auto key = d.path() / "update.key";
    auto r = run({bin(), "keygen", "--out", key.string()});
    REQUIRE(r.code == 0);
#if ASTRALA_WINDOWS
    CHECK(astrala::test::win::owner_only(key));   // 0600: a protected owner-only DACL
#else
    struct stat st{};
    REQUIRE(::stat(key.c_str(), &st) == 0);
    CHECK_EQ(st.st_mode & 0777u, 0600u);
#endif
    const std::string pem = read(key);
    CHECK(pem.starts_with("-----BEGIN PRIVATE KEY-----\n"));
    const std::string body = pem.substr(28, 40);
    CHECK(!contains(r.output, body));
    // The public key is printed (44 base64 characters), and pubkey prints it again.
    auto p = run({bin(), "pubkey", "--key", key.string()});
    REQUIRE(p.code == 0);
    const std::string pub = trim(p.output);
    CHECK_EQ(pub.size(), std::size_t{44});
    CHECK(contains(r.output, pub));
    CHECK(!contains(p.output, body));
    // Never overwritten.
    CHECK(run({bin(), "keygen", "--out", key.string()}).code != 0);
    CHECK_EQ(read(key), pem);

    const auto unsigned_feed = d.path() / "feed.json", signed_feed = d.path() / "signed.json";
    write_text(unsigned_feed, feed("https://updates.example.com/Astrala-3.1.0.dmg"));
    r = run({bin(), "sign", unsigned_feed.string(), "--key", key.string(), "--feed-url", std::string(kFeedUrl), "--expires-days",
             "30", "--now", std::to_string(kNow), "--out", signed_feed.string()});
    if (r.code != 0) std::fprintf(stderr, "%s\n", r.output.c_str());
    REQUIRE(r.code == 0);
    CHECK(!contains(r.output, body));
    const std::string raw = read(signed_feed);
    auto verified = astrala::crypto::verify_update_feed(raw, pub);
    REQUIRE(verified.has_value());
    CHECK_EQ((*verified)["issued"].str(), std::string("2027-01-15T08:00:00Z"));
    CHECK_EQ((*verified)["expires"].str(), std::string("2027-02-14T08:00:00Z"));
    CHECK(astrala::feat_helpers::appupdate::parse_feed(*verified, kFeedUrl, {}).has_value());
    r = run({bin(), "verify", signed_feed.string(), "--public-key", pub, "--feed-url", std::string(kFeedUrl)});
    CHECK_EQ(r.code, 0);
    CHECK(contains(r.output, "OK: signature valid"));

    // A changed feed is refused by the app's verifier and by the tool.
    std::string bad = raw;
    const auto at = bad.find("3.1.0");
    REQUIRE(at != std::string::npos);
    bad.replace(at, 5, "9.9.9");
    write_text(d.path() / "bad.json", bad);
    CHECK(!astrala::crypto::verify_update_feed(bad, pub).has_value());
    CHECK(run({bin(), "verify", (d.path() / "bad.json").string(), "--public-key", pub, "--feed-url", std::string(kFeedUrl)}).code != 0);
    // Another key does not verify it.
    const auto key2 = d.path() / "other.key";
    REQUIRE(run({bin(), "keygen", "--out", key2.string()}).code == 0);
    const std::string pub2 = trim(run({bin(), "pubkey", "--key", key2.string()}).output);
    CHECK(!astrala::crypto::verify_update_feed(raw, pub2).has_value());
}

TEST(feed_tool_refusals) {
    OutsideDir d("feed-refuse");
    const auto key = d.path() / "k";
    REQUIRE(run({bin(), "keygen", "--out", key.string()}).code == 0);
    // Keys inside the repository are refused.
    const auto inside = scratch("feed-inside");
    CHECK(run({bin(), "keygen", "--out", (inside / "k").string()}).code != 0);
    CHECK(!stdfs::exists(inside / "k"));
    auto sign = [&](const std::string& feed_text, std::vector<std::string> extra) {
        write_text(d.path() / "f.json", feed_text);
        std::vector<std::string> argv{bin(), "sign", (d.path() / "f.json").string(), "--key", key.string(), "--feed-url",
                                      std::string(kFeedUrl), "--out", (d.path() / "s.json").string()};
        argv.insert(argv.end(), extra.begin(), extra.end());
        return run(argv).code;
    };
    CHECK(sign(feed("http://updates.example.com/A.dmg"), {}) != 0);
    CHECK(sign(feed("https://cdn.other.example/A.dmg"), {}) != 0);
    CHECK_EQ(sign(feed("https://cdn.other.example/A.dmg"), {"--download-host", "cdn.other.example"}), 0);
    CHECK(sign(feed("https://updates.example.com/A.dmg"), {"--expires-days", "0"}) != 0);
    CHECK(sign(feed("https://updates.example.com/A.dmg"), {"--expires-days", "4000"}) != 0);
    CHECK(sign("{\"version\": \"x\"}", {}) != 0);
    CHECK(sign("not json", {}) != 0);
    // Not a key file at all.
    write_text(d.path() / "junk.key", "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n");
    CHECK(run({bin(), "pubkey", "--key", (d.path() / "junk.key").string()}).code != 0);
    CHECK_EQ(run({bin()}).code, 2);
}

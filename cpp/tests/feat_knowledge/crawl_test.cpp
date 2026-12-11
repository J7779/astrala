// The crawler against a fake web site on 127.0.0.1:18852 (names resolve to a public address through a fake
// resolver; the netclient test seam connects that address to the loopback site). Checks robots.txt, depth, page
// and size caps, content types, duplicates, off-site links, and that redirects and links to this machine are
// refused hop by hop in server mode.
#include "fake_site.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;
using namespace kbtest;

TEST(crawler_follows_the_rules_in_server_mode) {
    FakeSite s(kSitePort, site());
    FakeSite inner(kInnerPort, {{"/inner", Reply{200, "text/html", html("Inner", "internal admin page", ""), ""}}});
    REQUIRE(s.ok());
    REQUIRE(inner.ok());
    CrawlOptions o;
    o.depth = 2;
    o.max_pages = 50;
    o.delay = 0;
    o.max_bytes = 10'000;
    auto c = Crawler::make("http://site.test/", o, true, client_to(kSitePort));
    REQUIRE(c.has_value());
    const auto rep = c->run({}, {}, plain());
    std::set<std::string> urls;
    for (const auto& p : rep.pages) urls.insert(p.url);
    CHECK(urls.contains("http://site.test/"));
    CHECK(urls.contains("http://site.test/a"));
    CHECK(urls.contains("http://site.test/b"));
    CHECK(urls.contains("http://site.test/text"));
    CHECK(!urls.contains("http://site.test/c"));          // depth 3
    CHECK(!urls.contains("http://site.test/secret/x"));   // robots.txt
    CHECK(!urls.contains("http://site.test/dup"));        // same text as /a
    CHECK(!urls.contains("http://site.test/big"));        // over max_bytes
    std::map<std::string, std::int64_t> skipped(rep.skipped.begin(), rep.skipped.end());
    for (const auto& [k, n] : skipped) std::fprintf(stderr, "  skipped %s: %lld\n", k.c_str(), static_cast<long long>(n));
    for (const auto& u : urls) std::fprintf(stderr, "  page %s\n", u.c_str());
    for (const auto& e : rep.errors) std::fprintf(stderr, "  error %s\n", e.c_str());
    CHECK_EQ(skipped["robots.txt"], std::int64_t{1});
    CHECK_EQ(skipped["content type"], std::int64_t{1});
    CHECK_EQ(skipped["duplicate"], std::int64_t{1});
    CHECK(skipped["refused or unreachable"] >= 2);         // /big and /redir (redirect to a private address)
    CHECK(inner.hits().empty());                           // never reached: not by link, not by redirect
    for (const auto& h : s.hits()) CHECK(h != "/img.png");  // skipped by extension, not fetched
    // second run: pages keep their validators; unchanged text is reported unchanged
    PreviousPages prev;
    for (const auto& p : rep.pages) prev.emplace(p.url, p);
    auto c2 = Crawler::make("http://site.test/", o, true, client_to(kSitePort), prev);
    REQUIRE(c2.has_value());
    const auto rep2 = c2->run({}, {}, plain());
    for (const auto& p : rep2.pages) CHECK_EQ(p.status, std::string("unchanged"));
}

TEST(crawler_caps_pages_and_stops_on_cancel) {
    FakeSite s(kSitePort, site());
    REQUIRE(s.ok());
    CrawlOptions o;
    o.depth = 5;
    o.max_pages = 2;
    o.delay = 0;
    auto c = Crawler::make("http://site.test/", o, true, client_to(kSitePort));
    REQUIRE(c.has_value());
    CHECK_EQ(c->run({}, {}, plain()).pages.size(), std::size_t{2});
    std::stop_source stop;
    stop.request_stop();
    auto c2 = Crawler::make("http://site.test/", o, true, client_to(kSitePort));
    REQUIRE(c2.has_value());
    CHECK(c2->run(stop.get_token(), {}, plain()).pages.empty());
}

TEST(crawler_refuses_hostile_start_urls) {
    FakeSite inner(kInnerPort, {{"/", Reply{200, "text/html", html("Inner", "internal", ""), ""}}});
    REQUIRE(inner.ok());
    const std::string P = std::to_string(kInnerPort);
    for (const std::string& u : std::vector<std::string>{"http://127.0.0.1:" + P + "/", "http://localhost:" + P + "/", "http://127.1:" + P + "/", "http://0x7f000001:" + P + "/",
                                 "http://2130706433:" + P + "/", "http://[::1]:" + P + "/", "http://[::ffff:127.0.0.1]:" + P + "/", "http://0.0.0.0:" + P + "/",
                                 "http://example.com@127.0.0.1:" + P + "/", "http://127.0.0.1:" + P + "\\@example.com/", "http://169.254.169.254/latest/",
                                 "http://[fd00::1]/", "http://10.0.0.1/", "http://192.168.1.1/", "HTTP://LOCALHOST:" + P + "/", "http://localhost.:" + P + "/"}) {
        CrawlOptions o;
        o.delay = 0;
        auto c = Crawler::make(u, o, true, client_to(kInnerPort));
        if (!c) continue;   // refused outright
        const auto rep = c->run({}, {}, plain());
        if (!rep.pages.empty()) std::fprintf(stderr, "  crawled: %s\n", u.c_str());
        CHECK(rep.pages.empty());
    }
    for (const std::string& u : std::vector<std::string>{"file:///etc/passwd", "gopher://127.0.0.1:" + P + "/_x", "ftp://127.0.0.1/x", "//127.0.0.1:" + P + "/u"}) {
        CrawlOptions o;
        CHECK(!Crawler::make(u, o, true, client_to(kInnerPort)).has_value());
    }
    CHECK(inner.hits().empty());
}

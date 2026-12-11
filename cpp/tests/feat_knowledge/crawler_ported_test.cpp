// Port of tests/unit/test_crawler.py (astrala/crawler.py -> feat_knowledge crawler), builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). The Python test site (robots.txt, a redirect, a canonical duplicate, noindex, a
// 300 kB page, a binary feed, ETags with 304 answers) is served by the netclient test RawServer on 127.0.0.1:19105
// and crawled in local mode (no guard), as in Python. Pages go through the plain extractor (body as text): the
// HTML -> text step is the knowledge store's extractor, not the crawler's, so "# Welcome" is checked as "Welcome".
#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <string>

#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/codec.hpp"
#include "fake_site.hpp"
// support.hpp names the repository root for its own scratch folders (unused here); the knowledge tests do not define it.
#ifndef ASTRALA_REPO_ROOT
#define ASTRALA_REPO_ROOT ASTRALA_APP_SCRATCH
#endif
#ifndef ASTRALA_NC_FAKE_HUB
#define ASTRALA_NC_FAKE_HUB ""
#endif
#ifndef ASTRALA_NC_TLS_SERVER
#define ASTRALA_NC_TLS_SERVER ""
#endif
#include "netclient/support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_knowledge;

namespace {

constexpr std::uint16_t kPort = 19105;

const std::map<std::string, std::string>& pages() {
    static const std::map<std::string, std::string> p = {
        {"/", "<html><head><title>Home</title></head><body><main><h1>Welcome</h1><p>Home page about comets.</p>"
              "<a href=\"/a\">A</a> <a href=\"/b?utm_source=x\">B</a> <a href=\"/b\">B again</a> <a href=\"/private/x\">P</a>"
              "<a href=\"http://elsewhere.invalid/\">ext</a> <a href=\"/go\">redirect</a> <a href=\"/img.png\">img</a>"
              "<a href=\"/copy\">copy</a> <a href=\"/noindex\">ni</a> <a href=\"/big\">big</a> <a href=\"/data.bin\">bin</a> "
              "<a href=\"/feed\">feed</a></main></body></html>"},
        {"/a", "<html><head><title>Page A</title></head><body><p>Alpha page talks about asteroids.</p><a href=\"/deep1\">d</a></body></html>"},
        {"/b", "<html><body><p>Beta page about nebulae.</p></body></html>"},
        {"/copy", "<html><head><link rel=\"canonical\" href=\"/a\"></head><body><p>Alpha page talks about asteroids.</p></body></html>"},
        {"/noindex", "<html><head><meta name=\"robots\" content=\"noindex\"></head><body><p>hidden text zebra</p><a href=\"/b\">b</a></body></html>"},
        {"/private/x", "<p>secret plans</p>"},
        {"/deep1", "<p>Depth one</p><a href=\"/deep2\">x</a>"},
        {"/deep2", "<p>Depth two too deep</p>"},
    };
    return p;
}

std::string tag_of(std::string_view s) {   // Python uses md5; any stable digest will do for an ETag
    const auto d = crypto::sha256(s);
    return crypto::codec::hex_encode(d);
}

std::string reply(int code, std::string_view body, std::string_view ctype, std::string_view etag = {}) {
    std::vector<std::pair<std::string, std::string>> h{{"Content-Type", std::string(ctype)}};
    if (!etag.empty()) h.emplace_back("ETag", std::string(etag));
    return nt::http_response(code, h, std::string(body));
}

// The Python Site handler.
struct PySite {
    nt::Recorder rec;
    std::unique_ptr<nt::RawServer> server;
    PySite() {
        rec.respond = [](const nt::SeenRequest& q) -> std::string {
            const std::string& p = q.target;
            if (p == "/robots.txt") return reply(200, "User-agent: *\nDisallow: /private/\n", "text/plain");
            if (p == "/go") return nt::http_response(302, {{"Location", "/b"}}, "");
            if (p == "/big") return reply(200, "<p>" + std::string(300'000, 'x') + "</p>", "text/html");
            if (p == "/feed") return reply(200, std::string("\0\1\2", 3), "application/octet-stream");
            const std::string path = p.substr(0, p.find('?'));
            const auto it = pages().find(path);
            if (it == pages().end()) return reply(404, "nope", "text/plain");
            const std::string etag = "\"" + tag_of(it->second) + "\"";
            if (q.headers.contains("if-none-match") && q.headers.at("if-none-match") == etag)
                return nt::http_response(304, {{"ETag", etag}}, "");
            return reply(200, it->second, "text/html; charset=utf-8", etag);
        };
        server = std::make_unique<nt::RawServer>(kPort, rec.handler());
    }
    ~PySite() { server.reset(); }
    std::string base() const { return std::format("http://127.0.0.1:{}", kPort); }
    std::vector<std::string> hits() {
        std::vector<std::string> out;
        for (const auto& s : rec.all()) out.push_back(s.target);
        return out;
    }
};

CrawlOptions opts(std::int64_t max_pages = 20) {
    CrawlOptions o;
    o.depth = 2;
    o.max_pages = max_pages;
    o.delay = 0;
    o.max_bytes = 100'000;
    return o;
}

std::int64_t skipped(const CrawlReport& r, std::string_view why) {
    for (const auto& [k, n] : r.skipped)
        if (k == why) return n;
    return 0;
}

}   // namespace

TEST(crawler_ported_normalize_and_same_site) {
    CHECK(normalize_url("HTTP://Example.COM:80/a?b=2&a=1&utm_source=x#frag") == std::optional<std::string>("http://example.com/a?a=1&b=2"));
    CHECK(normalize_url("https://example.com") == std::optional<std::string>("https://example.com/"));
    CHECK(!normalize_url("ftp://x/").has_value());
    CHECK(!normalize_url("http://u:p@x/").has_value());
    CHECK(same_site("https://www.example.com/", "https://docs.example.com/x"));
    CHECK(!same_site("https://example.com/", "https://example.org/"));
    auto o = CrawlOptions::from_json(Json::object({{"depth", 99}, {"max_pages", 0}, {"delay", 0}, {"same_site", false}}), true);
    REQUIRE(o.has_value());
    CHECK_EQ(o->depth, std::int64_t{5});
    CHECK_EQ(o->max_pages, std::int64_t{1});
    CHECK_EQ(o->delay, 0.5);
    CHECK(o->same_site);
}

TEST(crawler_ported_crawl_local_site) {
    PySite s;
    auto c = Crawler::make(s.base() + "/", opts(), false, netclient::ClientOptions{});
    REQUIRE(c.has_value());
    const auto rep = c->run({}, {}, kbtest::plain());
    std::set<std::string> urls;
    for (const auto& p : rep.pages) urls.insert(p.url.substr(s.base().size()));
    for (const auto& u : urls) std::fprintf(stderr, "  page %s\n", u.c_str());
    for (const auto& [k, n] : rep.skipped) std::fprintf(stderr, "  skipped %s: %lld\n", k.c_str(), static_cast<long long>(n));
    for (const auto& e : rep.errors) std::fprintf(stderr, "  error %s\n", e.c_str());
    CHECK((urls == std::set<std::string>{"/", "/a", "/b", "/deep1"}));
    const auto hits = s.hits();
    auto hit = [&](std::string_view p) { return std::ranges::count(hits, std::string(p)); };
    CHECK_EQ(hit("/private/x"), 0);
    CHECK_EQ(skipped(rep, "robots.txt"), std::int64_t{1});
    CHECK(skipped(rep, "duplicate") >= 1);   // /copy (canonical -> /a) and /go -> /b
    CHECK_EQ(skipped(rep, "content type"), std::int64_t{1});
    CHECK_EQ(hit("/deep2"), 0);              // depth 2 stops before deep2
    CHECK_EQ(hit("/data.bin"), 0);
    CHECK(std::ranges::any_of(rep.errors, [](const std::string& e) { return e.find("too large") != std::string::npos; }));   // /big
    CHECK(std::ranges::none_of(rep.pages, [](const CrawledPage& p) { return p.url.ends_with("/noindex"); }));
    const auto home = std::ranges::find_if(rep.pages, [&](const CrawledPage& p) { return p.url == s.base() + "/"; });
    REQUIRE(home != rep.pages.end());
    CHECK_EQ(home->title, std::string("Home"));
    CHECK(home->text.find("Welcome") != std::string::npos);
    CHECK(std::ranges::all_of(rep.pages, [](const CrawledPage& p) { return p.status == "new"; }));
    CHECK_EQ(hit("/robots.txt"), 1);
}

TEST(crawler_ported_incremental_recrawl_uses_etag) {
    PySite s;
    auto c = Crawler::make(s.base() + "/", opts(), false, netclient::ClientOptions{});
    REQUIRE(c.has_value());
    const auto first = c->run({}, {}, kbtest::plain());
    REQUIRE(!first.pages.empty());
    PreviousPages prev;
    for (const auto& p : first.pages) prev.emplace(p.url, p);
    const std::size_t before = s.hits().size();
    auto c2 = Crawler::make(s.base() + "/", opts(), false, netclient::ClientOptions{}, prev);
    REQUIRE(c2.has_value());
    const auto again = c2->run({}, {}, kbtest::plain());
    CHECK_EQ(again.pages.size(), first.pages.size());
    for (const auto& p : again.pages) CHECK_EQ(p.status, std::string("unchanged"));
    const auto a = std::ranges::find_if(again.pages, [](const CrawledPage& p) { return p.url.ends_with("/a"); });
    REQUIRE(a != again.pages.end());
    CHECK(a->text.find("Alpha page") != std::string::npos);
    // The second run sent the validators: every page request carried If-None-Match and got 304.
    const auto all = s.rec.all();
    int conditional = 0;
    for (std::size_t i = before; i < all.size(); ++i)
        if (all[i].headers.contains("if-none-match")) ++conditional;
    CHECK(conditional >= static_cast<int>(first.pages.size()));
}

TEST(crawler_ported_page_limit_and_progress) {
    PySite s;
    auto c = Crawler::make(s.base() + "/", opts(2), false, netclient::ClientOptions{});
    REQUIRE(c.has_value());
    std::vector<std::string> seen;
    const auto rep = c->run({}, [&](std::int64_t, std::int64_t, std::string_view url) { seen.emplace_back(url); }, kbtest::plain());
    CHECK_EQ(rep.pages.size(), 2u);
    REQUIRE(!seen.empty());
    CHECK_EQ(seen.back(), std::string());
}

TEST(crawler_ported_server_mode_refuses_private_and_redirect_to_private) {
    PySite s;
    auto c = Crawler::make(s.base() + "/", opts(), true, netclient::ClientOptions{});
    if (c.has_value()) {
        const auto rep = c->run({}, {}, kbtest::plain());
        CHECK(rep.pages.empty());
        CHECK(!rep.errors.empty());   // loopback refused before any request
    }
    CHECK(s.hits().empty());
    // A public name whose "/" redirects to loopback: nothing is read.
    nt::Recorder rec;
    rec.respond = [](const nt::SeenRequest& q) -> std::string {
        if (q.target == "/robots.txt") return nt::http_response(404, {}, "");
        if (q.target == "/") return nt::http_response(302, {{"Location", "http://127.0.0.1/a"}}, "");
        return nt::http_response(200, {{"Content-Type", "text/html"}}, "<p>should never be read</p>");
    };
    nt::RawServer pub(kPort + 1, rec.handler());
    auto c2 = Crawler::make("http://public.example/", opts(), true, kbtest::client_to(kPort + 1));
    REQUIRE(c2.has_value());
    const auto rep = c2->run({}, {}, kbtest::plain());
    CHECK(rep.pages.empty());
    CHECK(std::ranges::any_of(rep.errors, [](const std::string& e) {
        return e.find("private") != std::string::npos || e.find("reserved") != std::string::npos;
    }));
    for (const auto& q : rec.all()) CHECK(q.target != "/a");
}

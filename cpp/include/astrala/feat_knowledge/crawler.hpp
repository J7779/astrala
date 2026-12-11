// feat_knowledge (WP-08): the website crawler of knowledge bases. Python reference: astrala/crawler.py (Options,
// Report, normalize, site_of, same_site, fetch, Crawler, _charset, crawl_source) and urllib.robotparser
// (RobotFileParser: parse, can_fetch, crawl_delay) which it uses. Every fetch goes through astrala::netclient: server
// mode Policy::public_only() (public addresses only, each redirect hop re-checked, the connection pinned to the
// checked address), local mode Policy::local_owner() (private addresses allowed, never this app's own listeners).
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::feat_knowledge {

inline constexpr std::string_view kCrawlerUaToken = "AstralaBot";
inline constexpr std::string_view kCrawlerUserAgent = "Mozilla/5.0 (compatible; AstralaBot/1.0; knowledge-base crawler)";
inline constexpr std::size_t kRobotsMaxBytes = 512 * 1024;
inline constexpr std::chrono::seconds kCrawlFetchTimeout{20};
inline constexpr std::size_t kCrawlMaxLinks = 500;          // links kept per page
inline constexpr int kCrawlMaxRedirects = 5;               // fetch(): 6 hops

struct CrawlOptions {
    std::int64_t depth = 2;
    std::int64_t max_pages = 50;
    bool same_site = true;
    double delay = 1.0;
    std::int64_t max_bytes = 5 * 1024 * 1024;
    std::string path_prefix;
    // Options.from_dict: clamps depth 0..5, max_pages 1..500, delay 0 (0.5 in server mode)..30, max_bytes
    // 10,000..20 MiB; server mode is always same-site. Error "invalid": "Crawl options must be numbers."
    [[nodiscard]] static Result<CrawlOptions> from_json(const Json& d, bool server);
    [[nodiscard]] Json to_json() const;
};

// crawler.normalize: canonical URL for de-duplication, or nullopt.
[[nodiscard]] std::optional<std::string> normalize_url(std::string_view url);
[[nodiscard]] std::string site_of(std::string_view url);
// urlparse(url).hostname or "" (lower case, brackets removed).
[[nodiscard]] std::string url_hostname(std::string_view url);
[[nodiscard]] bool same_site(std::string_view a, std::string_view b);

// urllib.robotparser.RobotFileParser (Python 3.14 behaviour).
class RobotsTxt {
public:
    void parse(std::string_view text);
    bool disallow_all = false, allow_all = false;
    [[nodiscard]] bool can_fetch(std::string_view useragent, std::string_view url) const;
    [[nodiscard]] std::optional<double> crawl_delay(std::string_view useragent) const;

private:
    struct Rule {
        std::string path;
        bool allowance = true;
    };
    struct Entry {
        std::vector<std::string> agents;
        std::vector<Rule> rules;
        std::optional<std::int64_t> delay;
        [[nodiscard]] bool applies_to(std::string_view ua) const;
        [[nodiscard]] bool allowance(std::string_view path) const;
    };
    std::vector<Entry> entries_;
    std::optional<Entry> default_;
    bool parsed_ = false;
};

struct CrawledPage {
    std::string url, title, text;
    std::optional<std::string> etag, modified;
    std::string hash, status;            // status: new | changed | unchanged
    std::vector<std::string> links;
};
struct CrawlReport {
    std::vector<CrawledPage> pages;
    std::vector<std::pair<std::string, std::int64_t>> skipped;   // reason -> count, first-seen order
    std::vector<std::string> errors;
    void skip(const std::string& why);
};

// The previous crawl of a source (kbx_pages rows): url -> page.
using PreviousPages = std::map<std::string, CrawledPage, std::less<>>;
// Text of a non-HTML page (PDF, Markdown, plain): knowledge.extract_doc in the sandboxed child.
using PageExtractor = std::function<Result<std::string>(std::string_view name, std::string_view body, std::stop_token)>;

class Crawler {
public:
    // Error "invalid" "Enter a full http(s) URL to crawl." when start does not normalise.
    [[nodiscard]] static Result<Crawler> make(std::string_view start, CrawlOptions opts, bool guard,
                                             netclient::ClientOptions client, PreviousPages previous = {});
    // progress(done, total, url)
    [[nodiscard]] CrawlReport run(std::stop_token stop, const std::function<void(std::int64_t, std::int64_t, std::string_view)>& progress,
                                  const PageExtractor& extract);

private:
    Crawler() = default;
    struct Fetched {
        std::string final_url;
        int status = 0;
        std::map<std::string, std::string, std::less<>> headers;   // lower-case names
        std::string body;
    };
    [[nodiscard]] Result<Fetched> fetch(const std::string& url, const std::vector<netclient::Header>& headers,
                                        std::size_t max_bytes, std::stop_token stop) const;
    void polite(const std::string& origin, std::stop_token stop);
    const RobotsTxt* robots(const std::string& url, std::stop_token stop);
    [[nodiscard]] bool in_scope(std::string_view url) const;

    std::string start_;
    CrawlOptions opts_;
    bool guard_ = false;
    netclient::ClientOptions client_;
    PreviousPages previous_;
    std::map<std::string, std::optional<RobotsTxt>, std::less<>> robots_;
    std::map<std::string, double, std::less<>> delays_;
    std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> last_;
};

// crawler._charset: charset from Content-Type or <meta charset>, utf-8 when unknown.
[[nodiscard]] std::string page_charset(std::string_view content_type, std::string_view body);

}   // namespace astrala::feat_knowledge

// Astrala's metasearch: the web_search tool asks several search engines at once and merges their answers, the way
// SearXNG does, in C++ and compiled into the server (owner's decision, 2026-12-10: no API keys, no Python, no
// third-party search service of our own choosing in between).
//
// Engines (checked 2026-12-10 with one honest request each, User-Agent naming Astrala):
//   duckduckgo  POST html.duckduckgo.com/html/   HTML results (a.result__a; links wrapped as /l/?uddg=<url>)
//   bing        GET  www.bing.com/search          HTML results (li.b_algo h2 a; links wrapped as /ck/a?...&u=a1<base64url>)
//   brave       GET  search.brave.com/search      the results are read from the page's embedded data object
//   mwmbl       GET  api.mwmbl.org/search         JSON (an open-source, non-profit index)
//   wikipedia   GET  en.wikipedia.org/w/api.php   JSON (MediaWiki search API)
//   google      GET  www.google.com/search        HTML results (SearXNG google.py selectors)
//   startpage   GET  www.startpage.com/sp/search  HTML results
//   mojeek      GET  www.mojeek.com/search        HTML results
//   qwant       GET  api.qwant.com/v3/search/web  JSON (the endpoint SearXNG uses, no key)
//   yahoo       GET  search.yahoo.com/search      HTML results
// On 2026-12-10 Google, Startpage and Mojeek answered this machine with bot checks and Qwant / Yahoo refused; like
// SearXNG they are still asked, and suspended when they refuse.
//
// Anonymity (as SearXNG): engines see the Mac's address and the query, nothing else. No cookies are kept or sent,
// no Referer, the same generic User-Agent for everyone, no account or session data; result links are unwrapped from
// the engines' click-tracking redirects and stripped of tracking parameters (utm_*, fbclid, gclid, ...); queries
// are not logged. A proxy or Tor would also hide the address; Astrala has none built in.
//
// Astrala never tries to get around an engine's refusal: no browser disguise, no CAPTCHA solving, no address
// rotation. An engine that answers with a bot check, HTTP 403 or HTTP 429 is suspended (SearXNG's suspended_time: a day, or an hour for 429)
// and not asked again until the suspension ends; the others keep answering.
//
// Merging (SearXNG's result scoring): results are matched by a normalised URL; a result's score is the sum over the
// engines that returned it of weight / position, multiplied by the number of those engines, so results several
// engines agree on, near the top of each list, come first.
#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/netclient/client.hpp"

namespace astrala::feat_agent::websearch {

inline constexpr std::chrono::seconds kEngineTimeout{8};
// SearXNG's default suspended_time per error: CAPTCHA / access denied one day, too many requests one hour.
inline constexpr std::chrono::hours kCaptchaSuspension{24};       // bot check or CAPTCHA page
inline constexpr std::chrono::hours kDeniedSuspension{24};        // HTTP 403
inline constexpr std::chrono::hours kTooManySuspension{1};        // HTTP 429
inline constexpr std::size_t kMaxHitsPerEngine = 20;
inline constexpr std::size_t kMaxSnippetChars = 400;

struct Hit {
    std::string title, url, snippet;
    std::vector<std::string> engines;   // merge(): the engines that returned it, best first
    double score = 0;
};

// One engine's answer to one query.
struct EngineAnswer {
    std::string engine;
    std::vector<Hit> hits;
    std::string error;            // empty: answered (possibly with no hits)
    bool blocked = false;         // bot check / 403 / 429: the engine is now suspended
    bool skipped = false;         // suspended before the query: not asked
};

// The parsers (pure; exposed for tests). They never throw and return an empty list for anything unexpected.
[[nodiscard]] std::vector<Hit> parse_duckduckgo(std::string_view html);
[[nodiscard]] std::vector<Hit> parse_bing(std::string_view html);
[[nodiscard]] std::vector<Hit> parse_brave(std::string_view html);
[[nodiscard]] std::vector<Hit> parse_mwmbl(std::string_view json);
[[nodiscard]] std::vector<Hit> parse_wikipedia(std::string_view json);
[[nodiscard]] std::vector<Hit> parse_google(std::string_view html);
[[nodiscard]] std::vector<Hit> parse_startpage(std::string_view html);
[[nodiscard]] std::vector<Hit> parse_mojeek(std::string_view html);
[[nodiscard]] std::vector<Hit> parse_qwant(std::string_view json);
[[nodiscard]] std::vector<Hit> parse_yahoo(std::string_view html);

// True when an answer is a refusal rather than results: HTTP 403 / 429, DuckDuckGo's HTTP 202, or a page that says
// it is a bot check / CAPTCHA and holds no results.
[[nodiscard]] bool looks_blocked(int status, std::string_view body, std::size_t hits);

// The key results are matched by: scheme and "www." dropped, host lower-case, fragment and trailing "/" removed.
[[nodiscard]] std::string url_key(std::string_view url);

// SearXNG-style merge of the engines' answers (weights: engine_weight()), best first, at most `limit`.
[[nodiscard]] std::vector<Hit> merge(const std::vector<EngineAnswer>& answers, std::size_t limit);
[[nodiscard]] double engine_weight(std::string_view engine) noexcept;
[[nodiscard]] const std::vector<std::string>& engine_names();

struct SearchOptions {
    netclient::ClientOptions client;   // user agent, resolver and test seam
    // Tests: the address each engine is asked at; when not empty, ONLY these engines are asked (never the internet).
    std::map<std::string, std::string, std::less<>> endpoints;
    std::chrono::milliseconds timeout = kEngineTimeout;
    std::stop_token stop;
};

struct SearchResult {
    std::vector<Hit> hits;
    std::vector<EngineAnswer> answers;   // one per engine, in engine_names() order
    bool cancelled = false;
};

// Asks every engine (that is not suspended) in parallel, through the public-only network guard, and merges.
[[nodiscard]] SearchResult search(std::string_view query, std::size_t limit, const SearchOptions& options);

// Suspensions (process-wide). Tests clear them; suspended_until() is for status and tests.
void clear_suspensions();
[[nodiscard]] std::optional<std::chrono::steady_clock::time_point> suspended_until(std::string_view engine);

}   // namespace astrala::feat_agent::websearch

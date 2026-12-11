// Astrala's metasearch (feat_agent/websearch.hpp): every engine's parser on a page in that engine's layout, the
// SearXNG-style merge, the suspension of engines that refuse, and the anonymity rules (no cookies, no Referer,
// trackers stripped). Fake engines only: nothing here reaches the internet.
#include <cstdio>
#include <cstdlib>
#include <format>
#include <mutex>

#include "astrala/base/text.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_agent/websearch.hpp"
#include "netclient/support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_agent;
namespace ws = astrala::feat_agent::websearch;

TEST(websearch_parses_duckduckgo) {
    const auto hits = ws::parse_duckduckgo(
        R"(<div class="result results_links result--ad"><a class="result__a" href="https://ad.example/x">Ad</a></div>)"
        R"(<div class="result"><h2><a class="result__a" href="//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fa%3Futm_source%3Dddg%26id%3D7&amp;rut=x">First &amp; <b>best</b></a></h2>)"
        R"(<a class="result__snippet">Snippet <b>one</b></a></div>)");
    REQUIRE(hits.size() == 1u);   // the ad is left out
    CHECK(hits[0].title == "First & best");
    CHECK(hits[0].url == "https://example.org/a?id=7");   // unwrapped, utm_source removed
    CHECK(hits[0].snippet == "Snippet one");
}

TEST(websearch_parses_bing) {
    // Bing wraps links as /ck/a?...&u=a1<base64url>; stylesheets sit inside the result.
    const auto hits = ws::parse_bing(
        R"(<ol id="b_results"><li class="b_algo"><link rel="stylesheet" href="/rp/x.css"/><h2><a href="https://www.bing.com/ck/a?!&amp;&amp;p=abc&amp;u=a1aHR0cHM6Ly9naXRodWIuY29tL2dnbWwtb3JnL2xsYW1hLmNwcA&amp;ntb=1">GitHub - llama.cpp</a></h2>)"
        R"(<div class="b_caption"><p class="b_lineclamp2">LLM inference in <strong>C/C++</strong></p></div></li>)"
        R"(<li class="b_algo"><h2><a href="https://direct.example/page">Direct</a></h2><p>Plain</p></li></ol>)");
    REQUIRE(hits.size() == 2u);
    CHECK(hits[0].url == "https://github.com/ggml-org/llama.cpp");
    CHECK(hits[0].title == "GitHub - llama.cpp");
    CHECK(hits[0].snippet == "LLM inference in C/C++");
    CHECK(hits[1].url == "https://direct.example/page");
}

TEST(websearch_parses_brave) {
    const auto hits = ws::parse_brave(
        R"(<script>const data=[{type:"data",data:{body:{response:{web:{type:"search",choice:void 0,results:[)"
        R"({title:"Sponsored",url:"/go/v1/AXw",description:"ad"},)"
        R"({title:"Llama.cpp — guide",url:"https://llama-cpp.com/?fbclid=abc",description:"Run <strong>LLMs</strong> locally",age:void 0,rating:void 0,n:12,f:1.5,ok:true},)"
        R"({title:"Second",url:"https://example.com/two",description:"two",nested:{a:[1,2,{b:'x'}]}}]}}}}}];</script>)");
    REQUIRE(hits.size() == 2u);   // Brave's own /go/ link is skipped
    CHECK(hits[0].title == "Llama.cpp — guide");
    CHECK(hits[0].url == "https://llama-cpp.com/");   // fbclid removed
    CHECK(hits[0].snippet == "Run LLMs locally");
    CHECK(hits[1].url == "https://example.com/two");
    CHECK(ws::parse_brave("<html>no data</html>").empty());
    CHECK(ws::parse_brave(R"x(web:{type:"search",results:[{title:"cut)x").empty());   // truncated: nothing, no crash
}

TEST(websearch_parses_json_engines) {
    auto m = ws::parse_mwmbl(R"([{"url":"https://a.example/","title":[{"value":"Al","is_bold":false},{"value":"pha","is_bold":true}],)"
                             R"("extract":[{"value":"first","is_bold":false}]},{"url":"ftp://no.example/","title":"x","extract":"y"}])");
    REQUIRE(m.size() == 1u);   // only http(s) links
    CHECK(m[0].title == "Alpha");
    CHECK(m[0].snippet == "first");

    auto w = ws::parse_wikipedia(R"x({"query":{"search":[{"title":"Llama (language model)",)x"
                                 R"("snippet":"<span class=\"searchmatch\">Llama</span> is a family"}]}})");
    REQUIRE(w.size() == 1u);
    CHECK(w[0].url == "https://en.wikipedia.org/wiki/Llama_(language_model)");
    CHECK(w[0].snippet == "Llama is a family");

    auto q = ws::parse_qwant(R"({"status":"success","data":{"result":{"items":{"mainline":[)"
                             R"({"type":"ads","items":[{"title":"ad","url":"https://ad.example/","desc":"ad"}]},)"
                             R"({"type":"web","items":[{"title":"Q one","url":"https://q.example/1","desc":"d1"}]}]}}}})");
    REQUIRE(q.size() == 1u);   // ads left out
    CHECK(q[0].url == "https://q.example/1");
    CHECK(ws::parse_qwant(R"({"status":"error","data":{"error_code":24}})").empty());
    CHECK(ws::parse_mwmbl("not json").empty());
    CHECK(ws::parse_wikipedia("[]").empty());
}

TEST(websearch_parses_google_startpage_mojeek_yahoo) {
    auto g = ws::parse_google(
        R"(<div jscontroller="SC7lYd"><a href="https://g.example/one?gclid=zz"><h3>G one</h3></a><div data-sncf="1">Text one</div></div>)"
        R"(<div class="g"><a href="/url?q=https://g.example/two&amp;sa=U"><h3>G two</h3></a></div>)");
    REQUIRE(g.size() == 2u);
    CHECK(g[0].url == "https://g.example/one");
    CHECK(g[0].snippet == "Text one");
    CHECK(g[1].url == "https://g.example/two");

    auto s = ws::parse_startpage(R"(<div class="w-gl__result"><a class="w-gl__result-title" href="https://s.example/">S one</a>)"
                                 R"(<p class="w-gl__description">Desc</p></div>)");
    REQUIRE(s.size() == 1u);
    CHECK(s[0].title == "S one");
    CHECK(s[0].snippet == "Desc");

    auto mj = ws::parse_mojeek(R"(<ul class="results-standard"><li><a class="ob" href="https://m.example/">m</a>)"
                               R"(<h2><a href="https://m.example/">M one</a></h2><p class="s">Msnip</p></li></ul>)");
    REQUIRE(mj.size() == 1u);
    CHECK(mj[0].title == "M one");
    CHECK(mj[0].snippet == "Msnip");

    auto y = ws::parse_yahoo(R"(<div class="dd algo algo-sr relsrch"><h3 class="title"><a href="https://r.search.yahoo.com/_ylt=A/RV=2/RE=1/RO=10/RU=https%3a%2f%2fy.example%2fpage/RK=2/RS=x-">)"
                             R"(<span>y.example</span>Y one</a></h3><div class="compText aAbs"><p>Ysnip</p></div></div>)");
    REQUIRE(y.size() == 1u);
    CHECK(y[0].url == "https://y.example/page");
    CHECK(y[0].title == "Y one");
    CHECK(y[0].snippet == "Ysnip");
}

TEST(websearch_parsers_survive_hostile_input) {
    std::string deep;
    for (int i = 0; i < 5000; ++i) deep += "<div class=\"result b_algo algo-sr g\">";
    deep += "<a class=\"result__a\" href=\"javascript:alert(1)\">x</a>";
    for (auto* p : {&ws::parse_duckduckgo, &ws::parse_bing, &ws::parse_google, &ws::parse_startpage, &ws::parse_mojeek,
                    &ws::parse_yahoo, &ws::parse_brave, &ws::parse_mwmbl, &ws::parse_wikipedia, &ws::parse_qwant}) {
        CHECK((*p)(deep).empty());   // no javascript: links, no crash on deep nesting
        CHECK((*p)("").empty());
        CHECK((*p)(std::string("\xff\xfe<a \x00 href", 12)).empty());
    }
    std::string brace(200000, '[');
    CHECK(ws::parse_brave(R"(web:{type:"search",results:)" + brace).empty());
}

TEST(websearch_merges_like_searxng) {
    ws::EngineAnswer a{"bing", {{"A", "https://www.example.com/a/", "short", {}, 0}, {"B", "https://b.example/", "b", {}, 0}}, {}, false, false};
    ws::EngineAnswer b{"duckduckgo", {{"A2", "http://example.com/a#top", "a much longer snippet", {}, 0}, {"C", "https://c.example/", "c", {}, 0}}, {}, false, false};
    ws::EngineAnswer c{"mwmbl", {{"C", "https://c.example", "c", {}, 0}}, {}, false, false};
    const auto m = ws::merge({a, b, c}, 10);
    REQUIRE(m.size() == 3u);
    // A: both engines at position 1 → (1/1 + 1/1) × 2 = 4; C: ddg pos 2 + mwmbl pos 1 (0.7) → (0.5 + 0.7) × 2 = 2.4; B: 0.5
    CHECK(m[0].url == "https://www.example.com/a/");
    CHECK(m[0].engines.size() == 2u);
    CHECK(m[0].snippet == "a much longer snippet");
    CHECK(m[1].url == "https://c.example/");
    CHECK(m[2].url == "https://b.example/");
    CHECK(std::abs(m[0].score - 4.0) < 1e-9);
    CHECK(std::abs(m[1].score - 2.4) < 1e-9);
    CHECK(ws::merge({a, b, c}, 1).size() == 1u);
    CHECK(ws::url_key("HTTPS://WWW.Example.com/a/#x") == "example.com/a");
}

TEST(websearch_asks_engines_anonymously_and_suspends_the_ones_that_refuse) {
    ws::clear_suspensions();
    std::mutex mu;
    std::vector<std::string> requests;
    nt::RawServer site(18806, [&](nt::Conn& c) {
        const std::string raw = c.read_request();
        {
            std::lock_guard lock(mu);
            requests.push_back(raw);
        }
        std::string status = "200 OK", ctype = "text/html", body;
        if (raw.find("/ddg") != std::string::npos) {
            body = R"(<div class="result"><a class="result__a" href="https://shared.example/">Shared</a><a class="result__snippet">s</a></div>)"
                   R"(<div class="result"><a class="result__a" href="https://ddg-only.example/">D</a></div>)";
        } else if (raw.find("/bing") != std::string::npos) {
            body = R"(<li class="b_algo"><h2><a href="https://shared.example/?utm_medium=x">Shared</a></h2><p>b</p></li>)";
        } else if (raw.find("/google") != std::string::npos) {
            body = R"(<html><title>Sorry</title><form id="captcha-form">unusual traffic from your computer network</form></html>)";
        } else if (raw.find("/wiki") != std::string::npos) {
            status = "429 Too Many Requests";
            ctype = "text/plain";
            body = "You are making too many requests";
        } else {
            status = "404 Not Found";
        }
        (void)c.send(std::format("HTTP/1.1 {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nSet-Cookie: track=1\r\nConnection: close\r\n\r\n{}",
                                 status, ctype, body.size(), body));
    });
    auto resolver = std::make_shared<nt::FakeResolver>();
    resolver->set("engines.test", {nt::kPublicV4});
    auto seam = std::make_shared<netclient::TestSeam>();
    seam->connect_override = [port = site.port()](const netclient::IpAddress&, std::uint16_t) {
        return std::optional<netclient::Endpoint>(netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), port});
    };
    ws::SearchOptions opt;
    opt.client.user_agent = "Mozilla/5.0 (Macintosh) Astrala/4.0";
    opt.client.resolver = resolver;
    opt.client.test = *seam;
    opt.endpoints = {{"duckduckgo", "http://engines.test/ddg"}, {"bing", "http://engines.test/bing"},
                     {"google", "http://engines.test/google"}, {"wikipedia", "http://engines.test/wiki"}};

    auto r = ws::search("private question", 10, opt);
    REQUIRE(r.hits.size() == 2u);
    CHECK(r.hits[0].url == "https://shared.example/");   // both engines agree: first
    CHECK(r.hits[0].engines.size() == 2u);
    for (const auto& a : r.answers) {
        if (a.engine == "google") {
            CHECK(a.blocked);
            CHECK(a.error == "answered with a bot check");
        } else if (a.engine == "wikipedia") {
            CHECK(a.blocked);
        } else if (a.engine == "brave") {
            CHECK(a.skipped);   // not in the endpoints: never asked
        }
    }
    {
        std::lock_guard lock(mu);
        CHECK(requests.size() == 4u);
        for (const auto& raw : requests) {
            const std::string low = text::to_lower_ascii(raw);
            CHECK(low.find("\r\ncookie:") == std::string::npos);    // nothing remembered from Set-Cookie
            CHECK(low.find("\r\nreferer:") == std::string::npos);
            CHECK(raw.find("Astrala/4.0") != std::string::npos);     // the one honest, generic agent
        }
        requests.clear();
    }
    // Google (CAPTCHA) is suspended for a day, Wikipedia (429) for an hour, as SearXNG does; they are not asked again.
    const auto now = std::chrono::steady_clock::now();
    REQUIRE(ws::suspended_until("google").has_value());
    CHECK(*ws::suspended_until("google") - now > std::chrono::hours(23));
    REQUIRE(ws::suspended_until("wikipedia").has_value());
    CHECK(*ws::suspended_until("wikipedia") - now < std::chrono::hours(2));
    CHECK(!ws::suspended_until("bing").has_value());
    r = ws::search("private question", 10, opt);
    {
        std::lock_guard lock(mu);
        CHECK(requests.size() == 2u);   // duckduckgo and bing only
    }
    CHECK(r.hits.size() == 2u);

    // Through the tool: the engines' status is shown with the results; with every engine refusing, a clear error.
    ws::clear_suspensions();
    ToolEnv env;
    env.resolver = resolver;
    env.net_test = seam;
    env.search_endpoints = {{"duckduckgo", "http://engines.test/ddg"}, {"google", "http://engines.test/google"}};
    const auto* tool = builtin("web_search");
    REQUIRE(tool != nullptr);
    auto out = tool->run(Json::object({{"query", "astrala"}}), env);
    REQUIRE(out.has_value());
    CHECK(out->text.find("1. Shared\n   https://shared.example/") != std::string::npos);
    CHECK(out->text.find("google: answered with a bot check") != std::string::npos);
    env.search_endpoints = {{"google", "http://engines.test/google"}};
    ws::clear_suspensions();
    out = tool->run(Json::object({{"query", "astrala"}}), env);
    REQUIRE(!out.has_value());
    CHECK(out.error().message.find("google: answered with a bot check") != std::string::npos);
    ws::clear_suspensions();
}

// The real engines, one neutral query: only with ASTRALA_LIVE_SEARCH=1 (never in the normal suite). Prints what
// each engine answered; passes as long as at least one engine returned results.
TEST(websearch_live_engines) {
    const char* live = std::getenv("ASTRALA_LIVE_SEARCH");
    if (live == nullptr || std::string_view(live) != "1") return;
    ws::clear_suspensions();
    ws::SearchOptions opt;
    opt.client.user_agent = "Mozilla/5.0 (Macintosh) Astrala/4.0";
    const auto r = ws::search("llama.cpp", 8, opt);
    for (const auto& a : r.answers)
        std::printf("  %-11s %s\n", a.engine.c_str(),
                    a.error.empty() ? std::format("{} results", a.hits.size()).c_str() : a.error.c_str());
    for (const auto& h : r.hits) std::printf("  %.2f [%zu] %s  %s\n", h.score, h.engines.size(), h.url.c_str(), h.title.c_str());
    CHECK(!r.hits.empty());
    ws::clear_suspensions();
}

TEST(websearch_treats_javascript_challenges_as_refusals) {
    // Google's and Startpage's pages for clients that run no JavaScript (seen 2026-12-10): no results, a challenge.
    CHECK(ws::looks_blocked(200, R"(<noscript><meta http-equiv="refresh" content="0;url=/httpservice/retry/enablejs"></noscript>)", 0));
    CHECK(ws::looks_blocked(200, R"(<div id="challenge"></div>)", 0));
    CHECK(ws::looks_blocked(302, "https://www.google.com/sorry/index?continue=", 0));
    CHECK(!ws::looks_blocked(200, R"(<div id="challenge"></div>)", 3));   // results present: not a refusal
    CHECK(!ws::looks_blocked(200, "<html>nothing found</html>", 0));
}

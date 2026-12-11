// Port of tests/security/test_round5_web.py (X4): regression tests for the round-5 review, area `web`
// (findings WEB5-1 ... WEB5-6).
//
// WEB5-1  the owner's fetch tools never read this app's own listeners (first URL, redirects, the address reached)
// WEB5-2  one limiter for every place the lock passphrase is compared; configuration is refused while locked
// WEB5-3  the API request log takes no rows for refused requests from nobody, and has a row cap
// WEB5-4  CSV exports neutralise spreadsheet formulas
// WEB5-5  the raw shell is not served under /static/ by any spelling of its path
// WEB5-6  a locked app refuses the owner's model APIs; published agents (web keys, hosted page) keep working
//
// The live tests run the real server in local mode on scratch data with a fake model backend, as in Python. The
// Python tests that called functions of the old app in process (netguard, tools.web_fetch, crawler, appx on a
// FastAPI test app, apicompat._write_log, analytics.csv_safe) are listed under their names and skipped with the C++
// unit test that covers the same behaviour (or the request filed in cpp/docs/status/conformance_x4.md).
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <vector>

#include "kit/kit.hpp"
#include "x4_util.hpp"

using namespace astrala::kit;
using astrala::Json;
using x4::has;
using x4::lower;

namespace {

constexpr std::string_view SECRET = "QUOKKA-PRIVATE-7731";   // a word that only exists in the owner's conversation
constexpr std::string_view PASSPHRASE = "correct horse battery";

#define MAPPED(name, where)                                                                                     \
    TEST(name) { skip("in-process unit test of the old app; C++ coverage: " where " (see conformance_x4.md)"); }

// until(): polls fn every 0.25 s; AssertionError("condition not met in time") after `timeout`.
template <class F>
void until(F&& fn, double timeout = 30, double every = 0.25) {
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        if (fn()) return;
        sleep_s(every);
    }
    fail("condition not met in time");
}

std::string raw(std::uint16_t port, std::string_view data) { return raw_request(port, data, 5.0); }

int status_of(std::string_view resp) {
    const auto a = resp.find(' ');
    if (a == std::string_view::npos) fail(std::format("IndexError: no status line in {:?}", std::string(resp.substr(0, 80))));
    const auto b = resp.find(' ', a + 1);
    return std::stoi(std::string(resp.substr(a + 1, b == std::string_view::npos ? std::string_view::npos : b - a - 1)));
}

std::int64_t log_rows(const stdfs::path& data) {
    return x4::RoDb(data / "astrala.db").scalar("SELECT COUNT(*) FROM api_requests").int_or(-1);
}

// ---------------------------------------------------------------- Outside: another web server on this machine
std::mutex g_target_mu;
std::string g_target;   // Outside.target
void set_target(std::string t) {
    std::scoped_lock l(g_target_mu);
    g_target = std::move(t);
}

const std::vector<std::pair<std::string, std::string>> PAGES{
    {"/", "<html><title>Home</title><body><p>The okapi lives in the Ituri forest.</p>"
          "<a href='/leak'>more</a> <a href='/plain'>plain</a></body></html>"},
    {"/plain", "<html><title>Plain</title><body><p>The pangolin is covered in keratin scales.</p></body></html>"}};

struct OutsideFixture {
    std::unique_ptr<FakeHttpServer> srv;
    std::string base;
    ~OutsideFixture() {
        if (srv) srv->shutdown();
    }
};

const std::string& outside() {
    return fixture<OutsideFixture>("outside", [] {
               auto f = std::make_shared<OutsideFixture>();
               f->srv = std::make_unique<FakeHttpServer>("outside", [](astrala::http::Request& q) {
                   const std::string path = path_of(q);
                   if (path == "/leak" || path == "/article") {
                       std::string t;
                       {
                           std::scoped_lock l(g_target_mu);
                           t = g_target;
                       }
                       astrala::http::Response r(302);
                       r.header("Location", t);
                       return r;
                   }
                   for (const auto& [p, body] : PAGES)
                       if (p == path) return raw_reply(body, "text/html");
                   return astrala::http::Response(404);
               });
               f->base = f->srv->base();
               return f;
           })
        .base;
}

// ---------------------------------------------------------------- live: a local-mode server
struct Live {
    std::unique_ptr<FakeHttpServer> backend;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> c;
    std::string base, key, slug;
    std::uint16_t port = 0, lan_port = 0;
    stdfs::path data;
    Json agent;
    ~Live() {
        try {
            if (c) (void)c->put("/api/lanserve", {.json = J(R"({"enabled": false})")});
        } catch (...) {   // NOLINT(bugprone-empty-catch) the Python fixture ignores this failure too
        }
        c.reset();
        if (srv) srv->stop();
        if (backend) backend->shutdown();
    }
};

void need(bool ok, std::string_view what) {
    if (!ok) throw std::runtime_error(std::string(what));
}

Live& live() {
    return fixture<Live>("live", [] {
        auto L = std::make_shared<Live>();
        const auto bport = free_port();
        L->backend = fake::start("ollama", bport);
        L->data = make_data("round5-web-live", {.settings = obj({{"default_model", Json(FAKE)}}),
                                                .providers = fake_provider_config({{"ollama", bport}}), .lfm = false});
        L->srv = std::make_unique<Server>(L->data);
        L->srv->start();
        L->base = L->srv->base();
        L->port = L->srv->port();
        L->c = std::make_unique<Http>(L->base, HttpOptions{.timeout = 60});
        auto& c = *L->c;
        auto r = c.stream_lines("POST", "/api/chat",
                                {.json = obj({{"request_id", Json(uuid_hex())}, {"model", Json(FAKE)},
                                              {"session_id", "r5-private-01"},
                                              {"messages", arr({obj({{"role", "user"},
                                                                     {"content", Json(std::format("Remember the word {}.", SECRET))}})})}})},
                                [](std::string_view) { return true; });
        need(r.status_code == 200, "chat status");
        need(has(c.get("/api/export/sessions", {.params = {{"format", "md"}}}).text, SECRET), "the export holds the conversation");
        L->agent = c.post("/api/agents", {.json = J(R"({"name": "Shop Helper", "model": "ollama::fake-native",
                                                         "tools_enabled": false, "instructions": "Be brief."})")})
                       .json();
        const std::string aid = L->agent["id"].str();
        need(c.post("/api/publish/" + aid + "/publish", {.json = J(R"({"note": "v1"})")}).status_code == 200, "publish");
        const Json key = c.post("/api/publish/" + aid + "/keys", {.json = J(R"({"name": "api"})")}).json();
        need(c.post("/api/publish/" + aid + "/keys", {.json = J(R"({"name": "page", "kind": "page"})")}).status_code == 201,
             "page key");
        const Json slug = c.get("/api/publish/" + aid).json()["slug"];
        L->slug = slug.truthy() ? slug.str() : "shop-helper";
        L->lan_port = free_port();
        const Json st = c.put("/api/lanserve", {.json = obj({{"enabled", true}, {"interface", "127.0.0.1"},
                                                              {"port", Json(static_cast<int>(L->lan_port))}})})
                            .json();
        need(st["running"].truthy(), st.dump());
        L->key = key["secret"].str();
        return L;
    });
}

}   // namespace

// ================================================================ WEB5-1
MAPPED(test_web5_1_is_own_listener_knows_every_spelling_of_this_machine,
       "cpp/tests/netclient/address_test.cpp own_listener_knows_every_spelling_of_this_machine, "
       "this_machine_by_interface_address; cpp/tests/app/own_listener_test.cpp own_listener_registration_rules")
MAPPED(test_web5_1_the_running_lan_listener_counts_without_registration,
       "cpp/tests/feat_publish/lan_registry_test.cpp lan_listener_is_an_own_listener_while_it_runs, "
       "lanserve_switch_declares_and_removes")
PARAM_TEST(test_web5_1_web_fetch_refuses_the_apps_own_api, std::string,
           {{"127.0.0.1", "127.0.0.1"}, {"localhost", "localhost"}, {"0.0.0.0", "0.0.0.0"}, {"127.1", "127.1"},
            {"2130706433", "2130706433"}, {"[::ffff:127.0.0.1]", "[::ffff:127.0.0.1]"}}) {
    skip("in-process unit test of astrala.tools.web_fetch; C++ coverage: cpp/tests/app/own_listener_test.cpp "
         "guarded_clients_never_reach_the_servers_own_listener, cpp/tests/netclient/fetch_test.cpp "
         "local_mode_reaches_private_but_never_own_listeners (see conformance_x4.md) - host " + param);
}
MAPPED(test_web5_1_web_fetch_refuses_a_redirect_into_the_apps_own_api,
       "cpp/tests/netclient/fetch_test.cpp redirect_to_private_or_forbidden_is_blocked, redirect_limit, "
       "local_mode_reaches_private_but_never_own_listeners")
MAPPED(test_web5_1_the_address_really_reached_is_checked_too,
       "cpp/tests/netclient/fetch_test.cpp fetch_pins_the_resolved_address, rebinding_cannot_swap_the_address")
MAPPED(test_web5_1_crawler_refuses_the_apps_own_api,
       "cpp/tests/netclient/fetch_test.cpp local_mode_reaches_private_but_never_own_listeners; "
       "cpp/tests/app/own_listener_test.cpp guarded_clients_never_reach_the_servers_own_listener")

TEST(test_web5_1_the_server_process_refuses_it_end_to_end) {
    // Inside the real server: a crawl of an outside site whose link redirects into the owner's export must not
    // bring the conversation into the knowledge base (the server registers its listener at startup).
    auto& L = live();
    const std::string& out = outside();
    auto& c = *L.c;
    const Json a = c.post("/api/agents", {.json = J(R"({"name": "KX", "knowledge": [{"name": "Docs", "retrieval": "bm25"}]})")}).json();
    const std::string aid = a["id"].str(), kb = a["knowledge"][std::size_t{0}]["id"].str();
    ASSERT_MSG(!aid.empty() && !kb.empty(), a.dump());

    auto crawl = [&](const std::string& url) {
        auto r = c.post("/api/kbx/" + kb + "/crawl", {.json = obj({{"agent_id", Json(aid)}, {"url", Json(url)}, {"depth", 2},
                                                                    {"max_pages", 10}, {"delay", 0}})});
        ASSERT_MSG(r.status_code == 200, r.text);
        until([&] {
            const Json st = c.get("/api/kb/" + kb).json()["job"]["state"];
            return st == Json("done") || st == Json("error") || st == Json("cancelled");
        });
    };
    auto found = [&](std::string_view q) {
        return c.post("/api/kbx/" + kb + "/query", {.json = obj({{"agent_id", Json(aid)}, {"q", Json(q)}})}).json()["results"];
    };

    set_target(L.base + "/api/export/sessions?format=md");
    crawl(out + "/");
    ASSERT_MSG(found("okapi Ituri forest").truthy(), "the outside site itself was crawled");
    ASSERT_MSG(!found(SECRET).truthy(), "the owner's conversation reached the knowledge base through a redirect");
    crawl(L.base + "/api/export/sessions?format=md");
    ASSERT_MSG(!found(SECRET).truthy(), "the owner's conversation was crawled directly");
}

// ================================================================ WEB5-2
MAPPED(test_web5_2_configuring_the_lock_shares_the_unlock_limiter,
       "cpp/tests/feat_appmgmt/appx_test.cpp appx_lock_state_machine (partial; request filed)")
MAPPED(test_web5_2_wrong_current_passphrase_counts_and_backs_off_when_unlocked,
       "cpp/tests/feat_appmgmt/appx_test.cpp appx_lock_state_machine (partial; request filed)")
MAPPED(test_web5_2_only_status_and_unlock_are_open_while_locked,
       "cpp/tests/feat_appmgmt/appx_test.cpp appx_lock_state_machine, appx_lock_unlock_ok_and_idle (partial; request filed)")

// ================================================================ WEB5-6 (in-process part)
MAPPED(test_web5_6_locked_app_refuses_the_owners_model_apis,
       "live port test_web5_6_published_agents_keep_serving_while_the_owner_api_is_locked below (partial; request filed)")
MAPPED(test_web5_6_web_key_exception_needs_a_key_that_verifies_and_the_route_publish_answers,
       "none - C++ unit test request filed (route table of the lock's web-key exception)")

// ================================================================ WEB5-3
MAPPED(test_web5_3_refused_requests_from_nobody_are_not_logged,
       "cpp/tests/feat_apicompat/routes_test.cpp nobody_is_refused_and_not_logged_and_big_anonymous_bodies_are_capped, "
       "request_log_keeps_no_secrets_or_prompts")
MAPPED(test_web5_3_row_cap_prunes_the_oldest_first, "none - C++ unit test request filed (api_requests row cap)")

// ================================================================ WEB5-4
MAPPED(test_web5_4_metrics_csv_neutralises_formulas, "cpp/tests/feat_chats/units_test.cpp analytics_scope_and_csv")

TEST(test_web5_4_live_export_route) {
    auto& L = live();
    auto& c = *L.c;
    const Json a = c.post("/api/agents", {.json = J(R"({"name": "=1+1", "model": "ollama::fake-native", "tools_enabled": false})")}).json();
    (void)c.stream_lines("POST", "/api/chat",
                         {.json = obj({{"request_id", Json(uuid_hex())}, {"model", Json(FAKE)}, {"agent_id", a["id"]},
                                       {"session_id", "r5-csv-01"},
                                       {"messages", arr({obj({{"role", "user"}, {"content", "hi"}})})}})},
                         [](std::string_view) { return true; });
    const std::string text = c.get("/api/export/metrics", {.params = {{"format", "csv"}}}).text;
    ASSERT_MSG(has(text, ",'=1+1,") && !has(text, ",=1+1,"), text.substr(0, 400));
}

// ================================================================ WEB5-5
PARAM_TEST(test_web5_5_the_raw_shell_is_never_served_under_static, std::string,
           {{"/static/index.html", "/static/index.html"}, {"/static//index.html", "/static//index.html"},
            {"/static/%2e/index.html", "/static/%2e/index.html"}, {"/static/./index.html", "/static/./index.html"},
            {"/static/js/../index.html", "/static/js/../index.html"},
            {"/static/js/%2e%2e/index.html", "/static/js/%2e%2e/index.html"},
            {"/static///index.html", "/static///index.html"}, {"/static/index.html/", "/static/index.html/"},
            {"/static/INDEX.HTML", "/static/INDEX.HTML"}, {"/static/css/..//index.html", "/static/css/..//index.html"}}) {
    auto& L = live();
    const std::string resp = raw(L.port, std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n",
                                                     param, L.port));
    const auto sep = resp.find("\r\n\r\n");
    const std::string head = resp.substr(0, sep);
    const std::string body = sep == std::string::npos ? std::string() : resp.substr(sep + 4);
    if (status_of(resp) == 307) {
        // re.search(rb"(?im)^location: /\r?$", head)
        bool loc = false;
        std::size_t p = 0;
        while (p <= head.size()) {
            auto e = head.find('\n', p);
            std::string line = head.substr(p, e == std::string::npos ? std::string::npos : e - p);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (lower(line) == "location: /") loc = true;
            if (e == std::string::npos) break;
            p = e + 1;
        }
        ASSERT_MSG(loc, head);
    } else {
        ASSERT_MSG(status_of(resp) == 404, head);
    }
    ASSERT_MSG(!has(lower(body), "<html"), body.substr(0, 200));
}

TEST(test_web5_5_other_static_files_are_untouched) {
    auto& L = live();
    for (const char* path : {"/static/js/app.js", "/static/offline.html", "/static/css/tokens.css", "/static//js/app.js"})
        ASSERT_MSG(L.c->get(path).status_code == 200, path);
    auto r = L.c->get("/");
    ASSERT_MSG(r.status_code == 200 && has(r.text, "id=\"bootstrap\""), r.status_code);
}

// ================================================================ WEB5-6 (live)
TEST(test_web5_6_published_agents_keep_serving_while_the_owner_api_is_locked) {
    // Locked: the owner's API, /v1 and /ollama answer 423; the hosted page works end to end; a web key behaves the
    // same on the main listener and on the LAN listener.
    auto& L = live();
    auto& c = *L.c;
    const std::vector<Header> key{{"Authorization", "Bearer " + L.key}};
    const Json chat = obj({{"model", Json(FAKE)}, {"messages", arr({obj({{"role", "user"}, {"content", "hi"}})})}});
    ASSERT_MSG(c.post("/v1/chat/completions", {.json = chat}).status_code == 200, "unlocked: the owner's API works");
    ASSERT_MSG(c.put("/api/appx/lock", {.json = obj({{"passphrase", Json(PASSPHRASE)}, {"enabled", true}, {"idle_minutes", 0}})})
                       .status_code == 200, "");
    ASSERT_MSG(c.post("/api/appx/lock/lock").json()["locked"].truthy(), "");
    auto finally = [&] {
        ASSERT_MSG(c.post("/api/appx/lock/unlock", {.json = obj({{"passphrase", Json(PASSPHRASE)}})}).status_code == 200, "");
        ASSERT_MSG(c.put("/api/appx/lock", {.json = obj({{"current", Json(PASSPHRASE)}, {"enabled", false}})}).status_code == 200, "");
    };
    try {
        struct Call {
            const char* method;
            const char* path;
            std::optional<Json> body;
        };
        const std::vector<Call> calls{{"GET", "/api/chats", std::nullopt}, {"GET", "/api/settings", std::nullopt},
                                      {"GET", "/v1/models", std::nullopt}, {"GET", "/ollama/api/tags", std::nullopt},
                                      {"POST", "/v1/chat/completions", chat}, {"POST", "/v1/embeddings", J(R"({"input": "x"})")},
                                      {"POST", "/ollama/api/chat", chat}, {"POST", "/v1/messages", chat},
                                      {"POST", "/v1/responses", J(R"({"input": "x"})")},
                                      {"GET", "/api/export/sessions?format=md", std::nullopt},
                                      {"PUT", "/api/appx/lock", J(R"({"current": "x"})")},
                                      {"PUT", "/api/lanserve", J(R"({"enabled": false})")}};
        for (const auto& [method, path, body] : calls) {
            auto r = c.request(method, path, {.json = body});
            ASSERT_MSG(r.status_code == 423 && !has(r.text, SECRET), std::format("({}, {}, {})", method, path, r.status_code));
        }
        const std::vector<std::vector<Header>> bogus{{{"Authorization", "Bearer wk_aaaaaaaaaaaa"}},
                                                     {{"X-Astrala-Key", L.key.substr(0, L.key.size() - 2) + "zz"}},
                                                     {{"Authorization", "Bearer ak_" + std::string(40, 'c')}}};
        for (const auto& h : bogus) {
            ASSERT_MSG(c.get("/v1/models", {.headers = h}).status_code == 423, h.front().name);
            ASSERT_MSG(c.post("/v1/chat/completions", {.json = chat, .headers = h}).status_code == 423, h.front().name);
        }
        // a good web key on a route publish does not answer would be the owner's API: still locked
        ASSERT_MSG(c.post("/v1/embeddings", {.json = J(R"({"input": "x"})"), .headers = key}).status_code == 423, "");
        ASSERT_MSG(c.get("/ollama/api/tags", {.headers = key}).status_code == 423, "");
        auto r = c.get("/", {.follow_redirects = false});
        ASSERT_MSG(r.status_code == 303 && r.headers.value("location") == "/lock", r.status_code);
        ASSERT_MSG(c.get("/lock").status_code == 200 && c.get("/healthz").status_code == 200, "");
        ASSERT_MSG(c.get("/static/js/applock.js").status_code == 200, "");

        // ---- web key: same answers on the main listener and on the LAN listener
        Http lan(std::format("http://127.0.0.1:{}", L.lan_port), {.timeout = 60});
        for (Http* client : {&c, &lan}) {
            r = client->get("/api/pub/agent", {.headers = key});
            ASSERT_MSG(r.status_code == 200 && r.json().truthy(), r.text);
            r = client->get("/v1/models", {.headers = key});
            if (client == &c) {
                ASSERT_MSG(r.status_code == 200 && x4::strs_of(r.json()["data"], "id") == std::vector<std::string>{L.slug}, r.text);
            } else {
                ASSERT_MSG(r.status_code == 404, r.status_code);   // not on the LAN allow-list at all
            }
            r = client->post("/v1/chat/completions",
                             {.json = J(R"({"messages": [{"role": "user", "content": "hi"}]})"), .headers = key});
            ASSERT_MSG(r.status_code == 200 && r.json()["model"] == Json(L.slug) &&
                           r.json()["choices"][std::size_t{0}]["message"]["content"].truthy(),
                       r.text);
            r = client->post("/api/pub/chat", {.json = J(R"({"message": "hello"})"), .headers = key});
            ASSERT_MSG(r.status_code == 200, r.text);
            ASSERT_MSG(client->get("/api/pub/agent").status_code == 401, "no key: refused by publish, not served");
            ASSERT_MSG(client->options("/v1/chat/completions", {.headers = {{"origin", "https://shop.example"},
                                                                            {"access-control-request-method", "POST"}}})
                               .status_code < 500, "");
        }
        ASSERT_MSG(c.get("/api/pub/agent", {.headers = key}).json() == lan.get("/api/pub/agent", {.headers = key}).json(), "");

        // ---- the hosted page, end to end, on the main listener (the report's breakage: its /api/pub calls were 423)
        auto page = c.get("/a/" + L.slug);
        ASSERT_MSG(page.status_code == 200, page.status_code);
        std::string unq = page.text;
        for (const std::string ent : {"&#34;", "&quot;"})
            for (auto p = unq.find(ent); p != std::string::npos; p = unq.find(ent, p + 1)) unq.replace(p, ent.size(), "\"");
        std::smatch boot;
        ASSERT_MSG(std::regex_search(unq, boot, std::regex(R"(wb_[A-Za-z0-9_\-.]+)")), "the page carries its bootstrap token");
        const std::string boot_token = boot.str(0);
        const std::regex asset_re(R"re((?:src|href)="(/static/[^"]+)")re");
        for (std::sregex_iterator it(page.text.begin(), page.text.end(), asset_re), end; it != end; ++it)
            ASSERT_MSG(c.get((*it)[1].str()).status_code == 200, (*it)[1].str());
        auto s = c.post("/api/pub/session", {.json = Json::object(),
                                             .headers = {{"Authorization", "Bearer " + boot_token}, {"Origin", L.base}}});
        ASSERT_MSG(s.status_code == 200, s.text);
        const std::vector<Header> ws{{"Authorization", "Bearer " + s.json()["token"].str()}, {"Origin", L.base}};
        ASSERT_MSG(c.get("/api/pub/agent", {.headers = ws}).status_code == 200, "");
        std::string text;
        auto sr = c.stream_lines("POST", "/api/pub/chat", {.json = J(R"({"message": "hello", "stream": true})"), .headers = ws},
                                 [&](std::string_view line) {
                                     text += line;
                                     return true;
                                 });
        ASSERT_MSG(sr.status_code == 200, sr.status_code);
        const std::string cid = sr.headers.value("x-conversation-id");
        ASSERT_MSG(!cid.empty() && !has(lower(text).substr(0, 200), "error") && text.size() > 20, text.substr(0, 300));
        ASSERT_MSG(c.get("/api/pub/conversations/" + cid, {.headers = ws}).status_code == 200, "");
        ASSERT_MSG(c.get("/v1/models", {.headers = ws}).status_code == 200, "a session token is a web credential too");
        // and none of it opened the owner's side
        ASSERT_MSG(c.get("/api/chats").status_code == 423 && c.get("/v1/models").status_code == 423, "");
    } catch (...) {
        finally();
        throw;
    }
    finally();
    ASSERT_MSG(c.get("/api/chats").status_code == 200 && c.get("/v1/models").status_code == 200, "");
}

// ================================================================ WEB5-3 (live; last: its bogus keys trip the failed-key block for 127.0.0.1)
TEST(test_web5_3_live_refused_requests_add_no_rows) {
    // The reviewer's proof (probe.py): 41 bogus-key calls on the LAN listener and 20 refused calls on the main
    // listener added 61 rows.
    auto& L = live();
    auto& c = *L.c;
    ASSERT_MSG(c.get("/v1/models").status_code == 200, "the owner's own call is logged");
    until([&] { return log_rows(L.data) >= 1; }, 5);
    const auto before = log_rows(L.data);
    const std::string host = std::format("Host: 127.0.0.1:{}\r\n", L.lan_port);
    std::string last;
    for (int i = 0; i < 25; ++i)
        last = raw(L.lan_port, "POST /v1/chat/completions HTTP/1.1\r\n" + host + "Authorization: Bearer wk_aaaaaaaaaaaa\r\n"
                               "User-Agent: " + std::string(300, 'A') +
                               "\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    ASSERT_MSG(status_of(last) == 401 || status_of(last) == 429, status_of(last));
    const int st = status_of(raw(L.lan_port, "POST /v1/chat/completions HTTP/1.1\r\n" + host +
                                                 "Content-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}"));
    ASSERT_MSG(st == 401 || st == 429, st);
    const Header evil{"origin", "http://evil.example"};
    for (int i = 0; i < 10; ++i) {
        ASSERT_MSG(http_get(L.base + "/v1/models", {.headers = {{"host", "evil.example"}}}).status_code == 403, "");
        // another website in the owner's browser: the guard lets /v1 POSTs through for web keys, the handler refuses
        ASSERT_MSG(http_post(L.base + "/v1/chat/completions", {.json = Json::object(), .headers = {evil}}).status_code == 403, "");
        ASSERT_MSG(http_post(L.base + "/v1/embeddings", {.json = J(R"({"input": "x"})"), .headers = {evil}}).status_code == 403, "");
        ASSERT_MSG(http_post(L.base + "/ollama/api/chat", {.json = Json::object(), .headers = {evil}}).status_code == 403, "");
        const int s = http_post(L.base + "/v1/chat/completions",
                                {.json = Json::object(), .headers = {evil, {"authorization", "Bearer wk_aaaaaaaaaaaa"}}})
                          .status_code;
        ASSERT_MSG(s == 401 || s == 429, s);
    }
    sleep_s(0.5);
    ASSERT_MSG(log_rows(L.data) == before, std::format("{} rows, {} before", log_rows(L.data), before));
    ASSERT_MSG(c.get("/v1/models").status_code == 200, "");
    until([&] { return log_rows(L.data) == before + 1; }, 5);
}

KIT_MAIN

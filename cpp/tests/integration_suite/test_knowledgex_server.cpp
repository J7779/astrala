// Port of tests/integration/test_knowledgex_server.py (slice I3).
//
// knowledgex on real harness servers: ingest -> retrieve with rerank / filters, chunk editor, test sets, watched
// folders, a crawl of a tiny local site (robots.txt honoured), chat-with-this-file; and in server mode the ownership
// checks, admin-only watching and refusal of private crawl targets.
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;
namespace http = astrala::http;

namespace {

// The tiny site (class Site in Python): robots.txt forbids /secret/, /hop redirects to /guide.
struct Site {
    std::mutex mu;
    std::vector<std::string> hits;
    std::unique_ptr<FakeHttpServer> srv;
    std::string base;
    ~Site() {
        if (srv) srv->shutdown();
    }
    void clear() {
        std::scoped_lock l(mu);
        hits.clear();
    }
    bool hit(const std::string& p) {
        std::scoped_lock l(mu);
        return std::ranges::find(hits, p) != hits.end();
    }
};

Site& site_fx() {
    return fixture<Site>("site", [] {
        auto s = std::make_shared<Site>();
        Site* raw = s.get();
        s->srv = std::make_unique<FakeHttpServer>("kbx-site", [raw](http::Request& q) -> http::Response {
            const std::string path = path_of(q);
            {
                std::scoped_lock l(raw->mu);
                raw->hits.push_back(path);
            }
            static const std::map<std::string, std::string> PAGES{
                {"/", "<html><head><title>Docs</title></head><body><a href=\"/guide\">g</a><a href=\"/secret/x\">s</a>"
                      "<a href=\"/hop\">h</a></body></html>"},
                {"/guide", "<html><head><title>Guide</title></head><body><main><h2>Setup</h2><p>Turn the brass key twice "
                           "to start the orrery.</p></main></body></html>"},
                {"/secret/x", "<p>robots says no: platypus</p>"}};
            if (path == "/robots.txt") return raw_reply("User-agent: *\nDisallow: /secret/\n", "text/plain");
            if (path == "/hop") return http::Response::redirect("/guide", 302);
            if (auto it = PAGES.find(path); it != PAGES.end()) return raw_reply(it->second, "text/html");
            return raw_reply("", "text/plain", 404);
        });
        s->base = s->srv->base();
        return s;
    });
}
const std::string& site() { return site_fx().base; }

struct FakesFx {
    Fakes f;
    ~FakesFx() { f.shutdown(); }
};
const std::map<std::string, std::uint16_t>& fakes() {
    return fixture<FakesFx>("fakes", [] {
               auto x = std::make_shared<FakesFx>();
               x->f = start_fakes();
               return x;
           }).f.ports;
}

template <class F>
auto until(F&& fn, double timeout = 30, double every = 0.3) {
    const double t0 = wall_s();
    while (wall_s() - t0 < timeout) {
        auto v = fn();
        if (v) return v;
        sleep_s(every);
    }
    throw std::runtime_error("condition not met in time");
}

std::string job_state(const Json& kb) { return kb["job"].is_object() ? kb["job"]["state"].str() : std::string(); }

Json wait_index(Client& c, const std::string& kb) {
    until([&] {
        const auto s = job_state(c.get("/api/kb/" + kb));
        return s == "done" || s == "error" || s == "cancelled";
    });
    return c.get("/api/kb/" + kb);
}

struct LocalFx {
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
    stdfs::path folder;
    ~LocalFx() {
        if (srv) srv->stop();
    }
};
LocalFx& local() {
    return fixture<LocalFx>("local", [] {
        auto l = std::make_shared<LocalFx>();
        auto data = make_data("knowledgex-local", {.settings = obj({{"default_model", std::string(FAKE)}}),
                                                   .providers = fake_provider_config(fakes()), .lfm = false});
        l->srv = std::make_unique<Server>(data, ServerOptions{.env = {{"ASTRALA_KBX_WATCH_POLL", "0.4"}}});
        l->srv->start();
        l->c = std::make_unique<Client>(l->srv->base());
        l->folder = run_dir("kbx-folder") / "folder";
        stdfs::create_directories(l->folder);
        return l;
    });
}

struct SmFx {
    std::unique_ptr<ServerMode> sm;
    ~SmFx() {
        if (sm) sm->stop();
    }
};
ServerMode& sm() {
    return *fixture<SmFx>("sm", [] {
               auto s = std::make_shared<SmFx>();
               s->sm = std::make_unique<ServerMode>("knowledgex-sm", fakes());
               s->sm->start();
               return s;
           }).sm;
}

std::vector<std::string> docs(const Json& results) { return ids(results, "doc"); }

}   // namespace

TEST(test_local_end_to_end) {
    auto& L = local();
    Client& c = *L.c;
    const auto& folder = L.folder;
    const std::string& st_site = site();
    write_file(folder / "notes.md", "---\ntags: [ops]\ndate: 2026-03-01\n---\n# Ops\n\nThe backup runs at 02:00 every night.");
    write_file(folder / "faq.txt", "The backup drive is labelled ZEBRA-9 and lives in the server room.");
    const Json a = c.post("/api/agents", J(R"({"name": "KX", "knowledge": [{"name": "Docs", "retrieval": "bm25", "rerank": "fallback"}]})"));
    const std::string aid = a["id"].str(), kb = a["knowledge"][0]["id"].str();
    CHECK_EQ(a["knowledge"][0]["rerank"], Json("fallback"));
    const Json src = c.post("/api/kb/" + kb + "/sources", obj({{"agent_id", aid}, {"kind", "folder"}, {"ref", folder.string()}}));
    (void)c.post("/api/kb/" + kb + "/index", obj({{"agent_id", aid}}));
    CHECK_EQ(wait_index(c, kb)["chunks"], Json(2));
    const std::string kx = "/api/kbx/" + kb;
    auto query = [&](Json body) {
        body.set("agent_id", aid);
        return c.post(kx + "/query", body);
    };

    // retrieval with rerank (before/after), filters, citations
    Json r = query(J(R"({"q": "when does the backup run", "compare": true})"));
    CHECK(r["rerank"] == Json("fallback") && r["results"][0]["doc"] == Json("notes.md") && r.contains("baseline") &&
          r["before"].truthy());
    r = query(J(R"({"q": "backup", "filters": {"tag": "ops"}})"));
    CHECK(docs(r["results"]) == std::vector<std::string>{"notes.md"} && r["results"][0]["type"] == Json("markdown"));
    r = query(J(R"({"q": "backup", "filters": {"type": "text"}})"));
    CHECK(docs(r["results"]) == std::vector<std::string>{"faq.txt"});
    const Json hit = r["results"][0];
    const Json cite = c.get(kx + "/chunks/" + to_text(hit["chunk_id"]), {.params = {{"agent_id", aid}}});
    CHECK(cite["chunk"]["start"] == Json(0) && cite["source"]["id"] == src["id"]);

    // chunk editor: edit (re-embed path), disable
    const std::string src_id = to_text(src["id"]);
    const Json lst = c.get(kx + "/sources/" + src_id + "/chunks", {.params = {{"agent_id", aid}}});
    CHECK_EQ(lst["total"], Json(2));
    Json faq;
    for (const auto& ch : lst["chunks"].items()) {
        if (ch["doc"] == Json("faq.txt")) {
            faq = ch;
            break;
        }
    }
    REQUIRE(!faq.is_null());
    const std::string faq_id = to_text(faq["id"]);
    auto e = c.http().patch(kx + "/chunks/" + faq_id, {.json = obj({{"agent_id", aid}, {"text", "The backup drive is labelled OKAPI-3."}})});
    CHECK(e.status_code == 200 && e.json()["edited"] == Json(1));
    CHECK_EQ(query(J(R"({"q": "okapi"})"))["results"][0]["doc"], Json("faq.txt"));
    (void)c.http().patch(kx + "/chunks/" + faq_id, {.json = obj({{"agent_id", aid}, {"disabled", true}})});
    CHECK_EQ(query(J(R"({"q": "okapi"})"))["results"], J("[]"));
    (void)c.http().patch(kx + "/chunks/" + faq_id, {.json = obj({{"agent_id", aid}, {"disabled", false}})});

    // retrieval test set
    Json ts = J(R"({"items": [{"q": "backup time", "expect": "notes.md"}, {"q": "okapi drive", "expect": ["faq.txt"]}]})");
    ts.set("agent_id", aid);
    (void)c.put(kx + "/testset", ts);
    const Json run = c.post(kx + "/testset/run", obj({{"agent_id", aid}, {"k", 3}}));
    CHECK(run["recall"] == Json(1.0) && run["mrr"].double_or(0) > 0.5 && run["n"] == Json(2));
    const Json run2 = c.post(kx + "/testset/run", obj({{"agent_id", aid}, {"k", 3}, {"overrides", J(R"({"rerank": "off"})")}}));
    CHECK(run2["runs"].size() == 2 && run2["runs"][0]["settings"]["rerank"] == Json("off"));

    // watched folder: change, add, delete
    auto w = c.http().patch(kx + "/sources/" + src_id, {.json = obj({{"agent_id", aid}, {"watch", true}, {"tags", arr({"handbook"})}})});
    CHECK(w.status_code == 200 && w.json()["watch"] == Json(true));
    write_file(folder / "new.txt", "The generator is fuelled with diesel on Mondays.");
    stdfs::remove(folder / "notes.md");
    until([&] { return query(J(R"({"q": "diesel"})"))["results"].truthy(); }, 20);
    until([&] { return !query(J(R"({"q": "02:00 night"})"))["results"].truthy(); }, 20);
    const Json info = c.get(kx + "/info", {.params = {{"agent_id", aid}}});
    Json st;
    for (const auto& s : info["sources"].items()) {
        if (s["id"] == src["id"]) {
            st = s["state"];
            break;
        }
    }
    CHECK(st["mode"] == Json("watching") && st["files"] == Json(2) && st["last_result"]["removed"].int_or(-1) >= 0);
    // the person's chunk edit survived the partial re-index of other files
    CHECK(query(J(R"({"q": "okapi"})"))["results"].truthy());
    CHECK(query(J(R"({"q": "diesel", "filters": {"tag": "handbook"}})"))["results"].truthy());
    (void)c.http().patch(kx + "/sources/" + src_id, {.json = obj({{"agent_id", aid}, {"watch", false}})});

    // crawl a tiny local site: robots respected, redirect followed, readable text
    site_fx().clear();
    const Json cr = c.post(kx + "/crawl", obj({{"agent_id", aid}, {"url", st_site + "/"}, {"depth", 2}, {"max_pages", 10}, {"delay", 0}}));
    CHECK_EQ(cr["options"]["depth"], Json(2));
    (void)wait_index(c, kb);
    const Json res = query(J(R"({"q": "brass key orrery"})"))["results"];
    CHECK(res.truthy() && res[0]["url"] == Json(st_site + "/guide") && res[0]["title"] == Json("Guide"));
    CHECK(!site_fx().hit("/secret/x") && site_fx().hit("/robots.txt"));
    CHECK_EQ(query(J(R"({"q": "platypus"})"))["results"], J("[]"));
}

TEST(test_local_chat_with_this_file) {
    Client& c = *local().c;
    const std::string sid = "kx-chat-0001";
    auto r = c.chat(J(R"([{"role": "user", "content": "hello"}])"), obj({{"model", std::string(FAKE)}, {"session_id", sid}}));
    ASSERT_MSG(r.errors.empty(), r.text);
    auto up = c.http().post("/api/kbx/chatfile", {.content = "# Terms\n\nThe notice period is ninety days.",
                                                  .params = {{"chat_id", sid}, {"name", "contract.md"}}});
    ASSERT_MSG(up.status_code == 200, up.text);
    until([&] { return c.get("/api/kbx/chatfile", {.params = {{"chat_id", sid}}})["files"][0]["status"] == Json("indexed"); });
    const Json hits = c.post("/api/kbx/chatfile/query", obj({{"chat_id", sid}, {"q", "notice period"}}))["results"];
    CHECK(hits.truthy() && hits[0]["text"].str().contains("ninety"));
    const Json tools = c.http().get("/api/tools").json();
    const Json list = tools.is_object() ? tools["tools"] : tools;
    const auto names = ids(list, "name");
    const std::set<std::string> nset(names.begin(), names.end());
    CHECK(nset.contains("chat_file_search") && nset.contains("knowledge_lookup"));
    CHECK_EQ(c.http().del("/api/kbx/chatfile/" + to_text(up.json()["kb_id"])).status_code, 200);
    CHECK_EQ(c.get("/api/kbx/chatfile", {.params = {{"chat_id", sid}}})["files"], J("[]"));
}

TEST(test_server_mode_ownership_and_guards) {
    auto& s_m = sm();
    const std::string& st_site = site();
    const stdfs::path tmp = tmp_path();
    Api& b = *s_m.builder;
    const Json a = b.r("POST", "/api/agents", J(R"({"name": "Owned", "visibility": "private", "knowledge": [{"name": "K", "retrieval": "bm25"}]})")).json();
    const std::string aid = a["id"].str(), kb = a["knowledge"][0]["id"].str(), kx = "/api/kbx/" + kb;
    const Json s = b.r("POST", "/api/kb/" + kb + "/sources",
                       obj({{"agent_id", aid}, {"kind", "text"}, {"title", "t"}, {"ref", "The vault code is 4417."}})).json();
    (void)b.r("POST", "/api/kb/" + kb + "/index", obj({{"agent_id", aid}}));
    until([&] { return job_state(b.r("GET", "/api/kb/" + kb).json()) == "done"; });
    CHECK(b.r("POST", kx + "/query", obj({{"agent_id", aid}, {"q", "vault code"}})).json()["results"].truthy());
    const RequestOptions pa{.params = {{"agent_id", aid}}};

    // another builder cannot read, query, edit or test this knowledge base; ordinary users are refused by policy
    Api& other = *s_m.builder_b;
    CHECK_EQ(other.r("GET", kx + "/info", std::nullopt, pa).status_code, 404);
    CHECK_EQ(other.r("POST", kx + "/query", obj({{"agent_id", aid}, {"q", "vault"}})).status_code, 404);
    const Json chunk = b.r("GET", kx + "/sources/" + to_text(s["id"]) + "/chunks", std::nullopt, pa).json()["chunks"][0];
    const std::string cid = to_text(chunk["id"]);
    CHECK_EQ(other.r("PATCH", kx + "/chunks/" + cid, obj({{"agent_id", aid}, {"text", "pwned"}})).status_code, 404);
    CHECK_EQ(other.r("GET", kx + "/chunks/" + cid, std::nullopt, pa).status_code, 404);
    CHECK_EQ(other.r("PUT", kx + "/testset", obj({{"agent_id", aid}, {"items", Json::array()}})).status_code, 404);
    CHECK_EQ(s_m.user_a->r("GET", kx + "/info", std::nullopt, pa).status_code, 403);
    const int anon = s_m.anon->r("GET", kx + "/info", std::nullopt, pa).status_code;
    CHECK(anon == 401 || anon == 403);
    // a chunk id of another knowledge base is not reachable through this one
    const Json a2 = other.r("POST", "/api/agents", J(R"({"name": "B2", "knowledge": [{"name": "K2", "retrieval": "bm25"}]})")).json();
    CHECK_EQ(other.r("GET", "/api/kbx/" + a2["knowledge"][0]["id"].str() + "/chunks/" + cid, std::nullopt,
                     {.params = {{"agent_id", a2["id"].str()}}}).status_code, 404);

    // watching host folders: admin only; crawling private addresses: refused
    CHECK_EQ(b.r("PATCH", kx + "/sources/" + to_text(s["id"]), obj({{"agent_id", aid}, {"watch", true}})).status_code, 403);
    auto r = b.r("POST", kx + "/crawl", obj({{"agent_id", aid}, {"url", st_site + "/"}}));
    CHECK(r.status_code == 400 && r.text.contains("not allowed"));
    r = b.r("POST", kx + "/crawl", obj({{"agent_id", aid}, {"url", "http://169.254.169.254/latest/"}}));
    CHECK_EQ(r.status_code, 400);
    Api& adm = *s_m.admin;
    const Json aa = adm.r("POST", "/api/agents", J(R"({"name": "Adm", "knowledge": [{"name": "AK", "retrieval": "bm25"}]})")).json();
    const std::string akb = aa["knowledge"][0]["id"].str();
    write_file(tmp / "f.txt", "hello");
    const Json fs = adm.r("POST", "/api/kb/" + akb + "/sources",
                          obj({{"agent_id", aa["id"]}, {"kind", "folder"}, {"ref", tmp.string()}})).json();
    auto w = adm.r("PATCH", "/api/kbx/" + akb + "/sources/" + to_text(fs["id"]), obj({{"agent_id", aa["id"]}, {"watch", true}}));
    CHECK(w.status_code == 200 && w.json()["watch"] == Json(true));
    // the admin's own crawl of a private address is still refused at fetch time (netguard applies to every role)
    auto cr = adm.r("POST", "/api/kbx/" + akb + "/crawl", obj({{"agent_id", aa["id"]}, {"url", st_site + "/"}}));
    CHECK_EQ(cr.status_code, 400);
}

TEST(test_server_mode_chat_files_are_private) {
    auto& s_m = sm();
    Api &ua = *s_m.user_a, &ub = *s_m.user_b;
    const std::string sid = "kx-sm-chat-01";
    const Json body = obj({{"messages", J(R"([{"role": "user", "content": "hi"}])")}, {"model", std::string(FAKE)}, {"session_id", sid}});
    auto sr = ua.http().stream_lines("POST", "/api/chat", {.json = body}, [](std::string_view) { return true; });
    CHECK_EQ(sr.status_code, 200);
    auto up = ua.http().post("/api/kbx/chatfile", {.content = "The password hint is heron.", .params = {{"chat_id", sid}, {"name", "a.txt"}}});
    ASSERT_MSG(up.status_code == 200, up.text);
    const std::string kid = to_text(up.json()["kb_id"]);
    const RequestOptions pc{.params = {{"chat_id", sid}}};
    until([&] { return ua.r("GET", "/api/kbx/chatfile", std::nullopt, pc).json()["files"][0]["status"] == Json("indexed"); });
    CHECK(ua.r("POST", "/api/kbx/chatfile/query", obj({{"chat_id", sid}, {"q", "password hint"}})).json()["results"].truthy());
    CHECK_EQ(ub.r("GET", "/api/kbx/chatfile", std::nullopt, pc).status_code, 404);
    CHECK_EQ(ub.r("POST", "/api/kbx/chatfile/query", obj({{"chat_id", sid}, {"q", "hint"}})).status_code, 404);
    CHECK_EQ(ub.r("DELETE", "/api/kbx/chatfile/" + kid).status_code, 404);
    CHECK_EQ(ub.http().post("/api/kbx/chatfile", {.content = "x", .params = {{"chat_id", sid}, {"name", "x.txt"}}}).status_code, 404);
}

KIT_MAIN

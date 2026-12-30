// The HTTP routes of the knowledge features in server mode with several accounts ("X-Test-User: id:role"):
// every route refuses another account's knowledge base, server-file sources keep the admin rule and the data-folder
// refusal, upload names and sizes behave as in Python, URL sources from non-admins must be public.
#include <chrono>
#include <filesystem>
#include <thread>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "support.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_knowledge();

using namespace astrala;
using astrala::testing::HttpReply;
using astrala::testing::TestApp;
namespace stdfs = std::filesystem;

namespace {

class HeaderAuth final : public app::AuthService {
public:
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("X-Test-User");
        if (!h) return std::optional<app::Principal>();
        const auto colon = h->find(':');
        app::Principal p;
        p.id = std::string(h->substr(0, colon));
        p.role = app::parse_role(colon == std::string_view::npos ? "user" : h->substr(colon + 1)).value_or(app::Role::user);
        p.via = app::Via::session;
        return std::optional<app::Principal>(p);
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("X-Test-User").has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view) const override { return fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}
};

const app::Feature& header_auth() {
    static const app::Feature f{.name = "test_header_auth", .order = -2, .policy = {}, .schema = {},
                                .install = [](app::Routes&, app::Services& svc) { return svc.provide<app::AuthService>(std::make_shared<HeaderAuth>()); },
                                .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

testing::TestAppOptions server_options(std::string name) {
    testing::TestAppOptions o;
    for (const auto* f : astrala_features_knowledge()) o.features.push_back(f);
    o.features.push_back(&header_auth());
    o.name = std::move(name);
    o.scratch = ASTRALA_APP_SCRATCH;
    o.mode = "local";
    o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    return o;
}

HttpReply call(TestApp& app, std::string_view method, std::string_view target, std::string_view body, std::string_view who,
               std::string_view type = "application/json") {
    std::string head = "X-Test-User: " + std::string(who) + "\r\nAuthorization: Bearer test\r\n";
    if (!body.empty() || method != "GET") head += "Content-Type: " + std::string(type) + "\r\n";
    return testing::http_request(app.port(), method, target, body, head);
}

void seed(app::Services& svc) {
    auto& db = svc.db();
    const auto agent = [&](const char* id, const char* owner, const char* vis, const char* kb) {
        const std::string data = std::format(R"({{"id":"{}","name":"{}","knowledge":[{{"id":"{}","name":"KB {}","retrieval":"bm25"}}]}})", id, id, kb, kb);
        REQUIRE(db.execute("INSERT INTO agents (id, owner_id, visibility, data, created, updated) VALUES (?,?,?,?,1,1)",
                           {db::Value(id), db::Value(owner), db::Value(vis), db::Value(data)})
                    .has_value());
    };
    agent("agentA", "alice", "org", "kbAAAAAAAAAA");   // shared with the organisation: others may use it, not edit it
    agent("agentB", "bob", "private", "kbBBBBBBBBBB");
    // dated now: the retention sweep at the app's start removes chats older than 28 days
    REQUIRE(db.execute("INSERT INTO sessions (id, created, updated, user_id) VALUES ('chatA', unixepoch(), unixepoch(), 'alice')").has_value());
}

void wait_idle(TestApp& app, std::string_view kb) {
    for (int i = 0; i < 200; ++i) {
        auto r = call(app, "GET", "/api/kb/" + std::string(kb), "", "alice:builder");
        if (r.json()["job"].is_null() || r.json()["job"]["state"].str() != "running") return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

}   // namespace

TEST(every_route_refuses_another_accounts_knowledge_base) {
    TestApp app(server_options("routes"));
    REQUIRE(app.ok());
    seed(app.services());
    const std::string kb = "kbAAAAAAAAAA";
    auto added = call(app, "POST", "/api/kb/" + kb + "/sources", R"({"agent_id":"agentA","kind":"text","ref":"the telescope dome","title":"t.txt"})", "alice:builder");
    REQUIRE(added.status == 200);
    const std::string sid = added.jstr("id");
    CHECK(call(app, "POST", "/api/kb/" + kb + "/index", R"({"agent_id":"agentA"})", "alice:builder").status == 200);
    wait_idle(app, kb);
    auto chunks = call(app, "GET", "/api/kbx/" + kb + "/sources/" + sid + "/chunks?agent_id=agentA", "", "alice:builder");
    REQUIRE(chunks.status == 200);
    REQUIRE(chunks.json()["chunks"].size() > 0);
    const std::string cid = std::to_string(chunks.json()["chunks"][0]["id"].int_or(0));
    auto tmp = call(app, "POST", "/api/kbx/chatfile?chat_id=chatA&name=f.txt", "file text for the chat", "alice:user", "text/plain");
    REQUIRE(tmp.status == 200);
    const std::string tmp_kb = tmp.jstr("kb_id");

    struct Row {
        std::string method, target, body;
        std::string who_ok;   // the owner (or a role with access to the route)
    };
    const std::string A = R"("agent_id":"agentA")";
    const std::vector<Row> rows = {
        {"GET", "/api/kb/" + kb, "", "alice:builder"},
        {"POST", "/api/kb/" + kb + "/sources", "{" + A + R"(,"kind":"text","ref":"x","title":"y"})", "alice:builder"},
        {"POST", "/api/kb/" + kb + "/upload?agent_id=agentA&name=u.txt", "upload body", "alice:builder"},
        {"DELETE", "/api/kb/" + kb + "/sources/nosuchsource", "", "alice:builder"},
        {"POST", "/api/kb/" + kb + "/index", "{" + A + "}", "alice:builder"},
        {"POST", "/api/kb/" + kb + "/query", "{" + A + R"(,"q":"telescope"})", "alice:builder"},
        {"GET", "/api/kbx/" + kb + "/info?agent_id=agentA", "", "alice:builder"},
        {"POST", "/api/kbx/" + kb + "/query", "{" + A + R"(,"q":"telescope","compare":true,"rerank":"fallback"})", "alice:builder"},
        {"POST", "/api/kbx/" + kb + "/crawl", "{" + A + R"(,"url":"http://203.0.113.9/"})", "alice:builder"},
        {"POST", "/api/kbx/" + kb + "/cancel", "{" + A + "}", "alice:builder"},
        {"PATCH", "/api/kbx/" + kb + "/sources/" + sid, "{" + A + R"(,"tags":["a","b"]})", "alice:builder"},
        {"GET", "/api/kbx/" + kb + "/sources/" + sid + "/chunks?agent_id=agentA", "", "alice:builder"},
        {"GET", "/api/kbx/" + kb + "/chunks/" + cid + "?agent_id=agentA", "", "alice:builder"},
        {"PATCH", "/api/kbx/" + kb + "/chunks/" + cid, "{" + A + R"(,"disabled":false})", "alice:builder"},
        {"GET", "/api/kbx/" + kb + "/testset?agent_id=agentA", "", "alice:builder"},
        {"PUT", "/api/kbx/" + kb + "/testset", "{" + A + R"(,"items":[{"q":"telescope","expect":"t.txt"}]})", "alice:builder"},
        {"POST", "/api/kbx/" + kb + "/testset/run", "{" + A + "}", "alice:builder"},
        {"POST", "/api/kbx/chatfile?chat_id=chatA&name=g.txt", "more", "alice:user"},
        {"GET", "/api/kbx/chatfile?chat_id=chatA", "", "alice:user"},
        {"POST", "/api/kbx/chatfile/query", R"({"chat_id":"chatA","q":"chat"})", "alice:user"},
        {"DELETE", "/api/kbx/chatfile/" + tmp_kb, "", "alice:user"},
    };
    for (const auto& r : rows) {
        // another account (a builder, and an admin of nothing in particular is not needed: admins may edit any agent)
        for (const std::string& body : {r.body, [&] {
                 std::string b = r.body;
                 if (auto p = b.find("agentA"); p != std::string::npos) b.replace(p, 6, "agentB");   // own agent, other base
                 return b;
             }()}) {
            std::string target = r.target;
            if (body != r.body) {
                if (auto p = target.find("agent_id=agentA"); p != std::string::npos) target.replace(p + 9, 6, "agentB");
            }
            auto got = call(app, r.method, target, body, "bob:builder");
            if (got.status != 404) std::fprintf(stderr, "  %s %s as bob: %d %s\n", r.method.c_str(), target.c_str(), got.status, got.body.substr(0, 120).c_str());
            CHECK_EQ(got.status, 404);
        }
        // a plain user is stopped by the policy before ownership is even looked at (chat files are for users)
        if (r.who_ok == "alice:builder") CHECK_EQ(call(app, r.method, r.target, r.body, "carol:user").status, 403);
    }
    // the owner gets through every row (no 404 "No such knowledge base", no server error)
    for (const auto& r : rows) {
        auto got = call(app, r.method, r.target, r.body, r.who_ok);
        const bool fine = got.status < 500 && got.body.find("No such knowledge base") == std::string::npos;
        if (!fine) std::fprintf(stderr, "  %s %s as owner: %d %s\n", r.method.c_str(), r.target.c_str(), got.status, got.body.substr(0, 160).c_str());
        CHECK(fine);
        wait_idle(app, kb);
    }
    wait_idle(app, kb);
}

TEST(server_files_uploads_and_urls_follow_python_rules) {
    TestApp app(server_options("rules"));
    REQUIRE(app.ok());
    seed(app.services());
    const std::string kb = "/api/kb/kbAAAAAAAAAA";
    const std::string data = app.services().paths().data;
    // builders may not index server files; admins may, but never the data folder (any spelling, symlinks included)
    CHECK_EQ(call(app, "POST", kb + "/sources", R"({"agent_id":"agentA","kind":"file","ref":"/etc/hosts"})", "alice:builder").status, 403);
    stdfs::create_directories(stdfs::path(data).parent_path() / "outside");
    std::error_code ec;
    stdfs::create_directory_symlink(data, stdfs::path(data).parent_path() / "outside" / "link", ec);
    for (const std::string& ref : {data + "/config.json", data, data + "/../data/./", stdfs::path(data).parent_path().string() + "/outside/link",
                                   stdfs::path(data).parent_path().string() + "/outside/link/astrala.db"}) {
        for (const char* kind : {"file", "folder"}) {
            auto r = call(app, "POST", kb + "/sources", Json::object({{"agent_id", "agentA"}, {"kind", kind}, {"ref", ref}}).dump(), "alice:admin");
            CHECK_EQ(r.status, 400);
        }
    }
    auto refused = call(app, "POST", kb + "/sources", Json::object({{"agent_id", "agentA"}, {"kind", "file"}, {"ref", data + "/astrala.db"}}).dump(), "alice:admin");
    CHECK_EQ(refused.jstr("detail"), std::string("Astrala's data folder cannot be added to a knowledge base."));
    // upload names (p8_ssrf.py) are reduced to a safe file name inside the knowledge base's folder
    for (const std::string& name : {std::string("../../../../pt-escape.txt"), std::string("..%2f..%2fpt-escape2.txt"), std::string("/tmp/pt-abs.txt"),
                                    std::string("a\0b.txt", 7), std::string("evil.html"), std::string("x.pdf")}) {
        auto r = call(app, "POST", kb + "/upload?agent_id=agentA&name=" + encoding::percent_encode(name, ""), "x", "alice:builder", "application/octet-stream");
        if (name.find('\0') != std::string::npos) {   // the core refuses NUL in a query string before any route runs
            CHECK_EQ(r.status, 400);
            continue;
        }
        if (r.status != 200) std::fprintf(stderr, "  upload %s: %d %s\n", name.c_str(), r.status, r.body.c_str());
        CHECK_EQ(r.status, 200);
        const std::string ref = r.jstr("ref");
        CHECK(ref.find('/') == std::string::npos);   // non-admins see the file name only
        CHECK(ref.find("..") == std::string::npos || ref.find("..") == ref.find(".._"));
    }
    for (const auto& e : stdfs::recursive_directory_iterator(app.services().paths().kb_files)) {
        const auto rel = e.path().lexically_relative(app.services().paths().kb_files).string();
        CHECK(rel.starts_with("kbAAAAAAAAAA"));
    }
    CHECK(!stdfs::exists("/tmp/pt-abs.txt") || stdfs::last_write_time("/tmp/pt-abs.txt") < stdfs::file_time_type::clock::now() - std::chrono::minutes(5));
    const std::string big(11 * 1024 * 1024, 'A');
    auto r = call(app, "POST", kb + "/upload?agent_id=agentA&name=big.txt", big, "alice:builder", "application/octet-stream");
    CHECK_EQ(r.status, 413);
    CHECK_EQ(r.jstr("detail"), std::string("Too large: the limit is 10 MB."));
    CHECK_EQ(call(app, "POST", kb + "/upload?name=x.txt", "x", "alice:builder").status, 422);   // agent_id is required
    // URL sources from non-admins must name a public address
    const std::string P = "18854";
    for (const std::string& t : std::vector<std::string>{"http://127.0.0.1:" + P + "/a", "http://localhost:" + P + "/b", "http://127.1:" + P + "/c", "http://0x7f000001:" + P + "/d",
                                 "http://2130706433:" + P + "/e", "http://017700000001:" + P + "/f", "http://[::1]:" + P + "/g", "http://[::ffff:127.0.0.1]:" + P + "/h",
                                 "http://[::ffff:7f00:1]:" + P + "/i", "http://0.0.0.0:" + P + "/j", "http://0:" + P + "/k", "http://example.com@127.0.0.1:" + P + "/n",
                                 "http://127.0.0.1:" + P + "#@example.com/o", "http://①②⑦.⓪.⓪.①:" + P + "/q",
                                 "http://127.0.0.1%2509:" + P + "/r", "http://169.254.169.254/latest/meta-data/", "http://[fd00::1]/", "http://192.168.1.1/",
                                 "http://10.0.0.1/", "file:///etc/passwd", "gopher://127.0.0.1:" + P + "/_x", "ftp://127.0.0.1/x", "HTTP://LOCALHOST:" + P + "/s",
                                 "http://localhost.:" + P + "/t", "//127.0.0.1:" + P + "/u", " http://127.0.0.1:" + P + "/v", "http://127.0.0.1:" + P + "/w\r\nX: y"}) {
        auto res = call(app, "POST", kb + "/sources", Json::object({{"agent_id", "agentA"}, {"kind", "url"}, {"ref", t}, {"title", "x"}}).dump(), "alice:builder");
        if (res.status != 400) std::fprintf(stderr, "  url accepted: %s -> %d\n", t.c_str(), res.status);
        CHECK_EQ(res.status, 400);
    }
    // "http://127.0.0.1:P\@example.com/": Python's urlparse sees the host example.com (public), so the source is
    // accepted as in Python; the fetch refuses it (credentials / backslash in the authority), the site is never hit
    auto bs = call(app, "POST", kb + "/sources", Json::object({{"agent_id", "agentA"}, {"kind", "url"}, {"ref", "http://127.0.0.1:" + P + "\\@example.com/p"}, {"title", "x"}}).dump(),
                   "alice:admin");
    if (bs.status == 200) {
        CHECK_EQ(call(app, "POST", kb + "/index", R"({"agent_id":"agentA","sources":[")" + bs.jstr("id") + R"("]})", "alice:admin").status, 200);
        for (int i = 0; i < 100; ++i) {
            auto cur = call(app, "GET", kb, "", "alice:admin");
            if (cur.json()["job"]["state"].str() != "running") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        auto info = call(app, "GET", kb, "", "alice:admin");
        bool fetch_refused = false;
        for (const auto& src : info.json()["sources"].items())
            if (src["id"].str() == bs.jstr("id")) fetch_refused = src["status"].str() == "error" && src["error"].str().find("not allowed") != std::string::npos;
        CHECK(fetch_refused);
    }
}

astrala::app::FeatureSet astrala_features_localmodels();

// With WP-05's localmodels feature installed, the embedder lists and loads built-in models through its Library
// (HF cache + models/embeddings) and the model-safety check on the weights file.
TEST(embedder_uses_the_localmodels_library) {
    testing::TestAppOptions o;
    for (const auto* f : astrala_features_localmodels()) o.features.push_back(f);
    for (const auto* f : astrala_features_knowledge()) o.features.push_back(f);
    o.name = "library";
    o.scratch = ASTRALA_APP_SCRATCH;
    TestApp app(o);
    if (!app.ok()) std::fprintf(stderr, "  app: %s\n", app.error().c_str());
    REQUIRE(app.ok());
    const stdfs::path d = stdfs::path(app.services().paths().models) / "embeddings" / "tiny--lib-model";
    stdfs::create_directories(d);
    const stdfs::path fix = stdfs::path(ASTRALA_KB_FIXTURES) / "model-mean";
    std::error_code ec;
    for (const auto& e : stdfs::directory_iterator(fix)) stdfs::copy(e.path(), d / e.path().filename(), stdfs::copy_options::recursive, ec);
    auto& emb = app.services().embeddings();
    const Json avail = emb.available();
    CHECK(avail.dump().find("tiny/lib-model") != std::string::npos);
    auto v = emb.embed("builtin::tiny/lib-model", {"a telescope"}, "passage", {});
    if (!v) std::fprintf(stderr, "  embed: %s\n", v.error().message.c_str());
    REQUIRE(v.has_value());
    CHECK_EQ(v->size(), std::size_t{1});
    // a pickle disguised as model.safetensors is refused by the model-safety check before the parser sees it
    const stdfs::path bad = stdfs::path(app.services().paths().models) / "embeddings" / "tiny--pickled";
    stdfs::create_directories(bad);
    for (const auto& e : stdfs::directory_iterator(fix)) stdfs::copy(e.path(), bad / e.path().filename(), stdfs::copy_options::recursive, ec);
    REQUIRE(fs::write_file_atomic(bad / "model.safetensors", std::string("\x80\x04\x95\x10\x00\x00\x00\x00\x00\x00\x00}\x94.", 14), 0600).has_value());
    app.services().find<feat_localmodels::LocalModels>()->library->invalidate();   // the scan is cached for 5 s
    auto refused = emb.embed("builtin::tiny/pickled", {"x"}, "passage", {});
    CHECK(!refused.has_value());
    if (!refused) std::fprintf(stderr, "  pickled: %s %s\n", refused.error().code.c_str(), refused.error().message.c_str());
    if (!refused) CHECK_EQ(refused.error().code, std::string("unsafe"));
}

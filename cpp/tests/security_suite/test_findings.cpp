// Port of tests/security/test_findings.py (slice X1). Regression tests for the phase-3 security findings that can be
// shown without a server (ids as in docs/SECURITY.md).
//
// C++ stand-ins for the Python modules: studio -> feat_agent studio (clean_topic, match_topic) and the import route
// (StudioStore needs the app's services, so EXEC-1 goes through POST /api/agents/import of a server-mode binary);
// knowledge -> feat_knowledge::KnowledgeStore (guard_urls, netclient resolver / connect seam as netguard's fakes);
// rules -> feat_studiotest::rules::evaluate; access -> app::tool_policy / shared_policy; netguard.safe_fetch ->
// netclient::Client; security.BodyLimitMiddleware -> http::Request::set_body_limit in a router middleware (what the
// app pipeline does per request); selfcheck -> app::selfcheck; tools -> feat_agent::run_builtin.
// safe_search(p, t) is studio.match_topic over one topic {"regex": p} (the C++ code has no separate function).
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#endif

#include <chrono>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_studiotest/rules.hpp"
#include "astrala/http/router.hpp"
#include "astrala/http/server.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/textlib/regex.hpp"
#include "astrala/base/fs.hpp"
#include "kit/kit.hpp"

using namespace astrala::kit;
namespace app = astrala::app;
namespace nc = astrala::netclient;

namespace {

bool safe_search(std::string_view pattern, std::string_view text) {
    return !astrala::feat_agent::match_topic(arr({obj({{"name", "t"}, {"regex", std::string(pattern)}})}), text).is_null();
}

class PublicDns final : public nc::Resolver {
public:
    astrala::Result<std::vector<nc::IpAddress>> resolve(std::string_view, std::uint16_t, const nc::ResolveContext&) override {
        return std::vector<nc::IpAddress>{*nc::parse_ip("93.184.216.34")};
    }
};

// A KnowledgeStore in server mode on scratch, its kb tables created as the schema does.
struct Kb {
    stdfs::path dir;
    std::optional<astrala::db::Database> db;
    std::unique_ptr<astrala::feat_knowledge::EmbeddingsService> emb;
    std::unique_ptr<astrala::feat_knowledge::KnowledgeStore> store;
    explicit Kb(nc::ClientOptions client = {}) {
        dir = tmp_path();
        auto d = astrala::db::Database::open(dir / "kb.db");
        if (!d) throw std::runtime_error(d.error().message);
        db.emplace(std::move(*d));
        if (!db->script("CREATE TABLE IF NOT EXISTS kb_sources (\n  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,\n"
                        "  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL\n);\n"
                        "CREATE TABLE IF NOT EXISTS kb_chunks (\n  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,\n"
                        "  ord INTEGER, text TEXT NOT NULL, emb BLOB\n);\n"))
            throw std::runtime_error("kb schema");
        emb = std::make_unique<astrala::feat_knowledge::EmbeddingsService>(
            astrala::feat_knowledge::folder_embedding_models(dir / "nomodels"), nullptr);
        astrala::feat_knowledge::KnowledgeOptions opt;
        opt.guard_urls = true;
        opt.kb_files = dir / "kbfiles";
        opt.data_dir = dir / "nodata";
        opt.work_dir = dir / "work";
        opt.extractor = dir / "no-extractor";
        opt.client = std::move(client);
        store = std::make_unique<astrala::feat_knowledge::KnowledgeStore>(nullptr, *db, *emb, opt);
    }
    // k._load_source({"kind": "url", "ref": url}): the source row is fetched by an index run; its error text.
    Json load_url(const std::string& url) {
        const std::string kb = "kbfind" + random_hex(4);
        if (!db->execute("INSERT INTO kb_sources (id, kb_id, kind, ref, title, status, updated) VALUES (?,?,'url',?,'','pending',0)",
                         {astrala::db::Value(std::string("src1")), astrala::db::Value(kb), astrala::db::Value(url)}))
            throw std::runtime_error("insert");
        (void)store->start_index(obj({{"id", kb}, {"name", "U"}, {"retrieval", "bm25"}}), std::nullopt);
        store->wait(kb);
        auto s = store->sources(kb);
        if (!s || s->size() != 1) throw std::runtime_error("no source row");
        return (*s)[0];
    }
};

}   // namespace

// ---- EXEC-1: an agent import must be an object (a list of pairs skipped the non-admin stripping)
TEST(test_import_refuses_agent_that_is_not_an_object) {
    if (server_bin().empty()) skip("no server binary");
    ServerMode sm("findings-import");
    sm.start();
    for (const auto& bad : {J(R"([["name", "p"], ["cwd", "/"]])"), J(R"("x")"), J("3"), J("null")}) {
        const auto r = sm.builder->r("POST", "/api/agents/import", obj({{"astrala_agent", 1}, {"agent", bad}}));
        ASSERT_MSG(r.status_code == 400, std::format("{} {} {}", dumps(bad), r.status_code, r.text.substr(0, 200)));   // ValueError
    }
    sm.stop();
}

// ---- NET-1 / EXEC-2: knowledge URL sources go through the SSRF guard in server mode
PARAM_TEST(test_knowledge_url_source_is_guarded, std::string,
           {{"http://127.0.0.1:9/v1/models", "http://127.0.0.1:9/v1/models"},
            {"http://169.254.169.254/latest/meta-data/", "http://169.254.169.254/latest/meta-data/"},
            {"http://[::1]/", "http://[::1]/"},
            {"file:///etc/passwd", "file:///etc/passwd"},
            {"http://2130706433/", "http://2130706433/"}}) {
    Kb k;
    const Json s = k.load_url(param);
    ASSERT_MSG(s["status"] == Json("error") && s["error"].str().find("not allowed") != std::string::npos, dumps(s));
}

TEST(test_knowledge_url_redirect_to_loopback_is_refused) {
    // lookup -> 93.184.216.34; the "public" site (a loopback fake reached through the connect seam) redirects to
    // http://127.0.0.1:8080/api/status. Plain http: the seam cannot terminate TLS for https://attacker.test.
    FakeHttpServer site("attacker", [](astrala::http::Request&) {
        auto r = raw_reply("", "text/plain", 302);
        r.add_header("Location", "http://127.0.0.1:8080/api/status");
        return r;
    });
    const auto port = site.port();
    nc::ClientOptions co;
    co.resolver = std::make_shared<PublicDns>();
    co.test.connect_override = [port](const nc::IpAddress& ip, std::uint16_t) -> std::optional<nc::Endpoint> {
        if (ip.to_string() != "93.184.216.34") return std::nullopt;
        return nc::Endpoint{*nc::parse_ip("127.0.0.1"), port};
    };
    Kb k(co);
    const Json s = k.load_url("http://attacker.test/page");
    ASSERT_MSG(s["status"] == Json("error") && s["error"].str().find("not allowed") != std::string::npos, dumps(s));
}

// ---- NET-2: topic patterns cannot stall the server
PARAM_TEST(test_runaway_topic_patterns_are_refused, std::string,
           {{"(a+)+$", "(a+)+$"}, {"(a|aa)+$", "(a|aa)+$"}, {"(.*a){12}", "(.*a){12}"}, {"(?=a+)+b", "(?=a+)+b"},
            {"(a+)\\1+", "(a+)\\1+"}, {".*.*.*.*.*=", ".*.*.*.*.*="}, {"(", "("}}) {
    CHECK(astrala::textlib::regex_problem(param).has_value());
    CHECK_EQ(astrala::feat_agent::clean_topic(obj({{"name", "t"}, {"regex", param}}))["regex"], Json(""));
    const double t0 = now_s();
    CHECK(safe_search(param, std::string(60, 'a') + "!") == false);
    CHECK(now_s() - t0 < 0.5);
}

TEST(test_ordinary_topic_patterns_still_match_and_are_time_bounded) {
    CHECK(!astrala::textlib::regex_problem(R"(\b(refund|return)s?\b)").has_value());
    CHECK(safe_search(R"(\b(refund|return)s?\b)", "I want a REFUND please"));
    CHECK(!safe_search(R"(\b(refund|return)s?\b)", "hello"));
    const Json topics = arr({astrala::feat_agent::clean_topic(obj({{"name", "t"}, {"regex", R"(order\s+#?\d+)"}}))});
    CHECK_EQ(astrala::feat_agent::match_topic(topics, "where is order #1234")["topic"]["name"], Json("t"));
    const double t0 = now_s();
    (void)safe_search(R"(.*.*.*=)", std::string(100000, 'a'));   // allowed shape, long text: capped and with a deadline
    CHECK(now_s() - t0 < 1.0);
}

// ---- EXEC-3: an allow rule never covers zsh forms that run other commands
using RuleCase = std::pair<std::string, std::string>;
PARAM_TEST(test_allow_rule_does_not_cover_shell_code_forms, RuleCase,
           {{"git status*-git status =(touch pwned1)", {"git status*", "git status =(touch pwned1)"}},
            {"ls *-ls *(e:'touch pwned2':)", {"ls *", "ls *(e:'touch pwned2':)"}},
            {"ls *-ls <(touch x)", {"ls *", "ls <(touch x)"}},
            {"ls *-ls $(touch x)", {"ls *", "ls $(touch x)"}},
            {"ls *-(ls; touch x)", {"ls *", "(ls; touch x)"}}}) {
    const Json rule = arr({obj({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", param.first}})});
    CHECK(astrala::feat_studiotest::rules::evaluate(rule, "run_command", obj({{"command", param.second}}), tmp_path().string())
              .effect != "allow");
}

TEST(test_allow_rule_still_covers_the_plain_command) {
    const Json rule = arr({obj({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "git status*"}})});
    const auto tmp = tmp_path().string();
    namespace R = astrala::feat_studiotest::rules;
    CHECK_EQ(R::evaluate(rule, "run_command", obj({{"command", "git status -s"}}), tmp).effect, "allow");
    CHECK_EQ(R::evaluate(rule, "run_command", obj({{"command", "git status 'a (b)'"}}), tmp).effect, "allow");
}

// ---- EXEC-4: a shared agent gets the tools both its owner and its user may have
TEST(test_shared_agent_policy_is_the_intersection) {
    app::Config cfg;
    cfg.mode = "server";
    app::Principal admin_p;
    admin_p.role = app::Role::admin;
    const auto admin = app::tool_policy(cfg, &admin_p);
    CHECK(admin.all && admin.auto_mode && admin.mcp);
    const auto shared = app::shared_policy(cfg, admin, app::Role::builder);
    CHECK(!shared.all && !shared.auto_mode && !shared.mcp);
    bool overlap = false;
    for (auto h : app::host_tools()) overlap = overlap || shared.names.contains(std::string(h));
    CHECK(!overlap);
    CHECK(shared.names.contains("web_search"));
    CHECK(app::shared_policy(cfg, admin, app::Role::admin).all);   // an admin's agent keeps the user's own policy
    // unknown owner role: least privilege (the caller maps an unknown role to user, feat_agent support.cpp)
    const auto unknown = app::parse_role("nonsense");
    CHECK(!app::shared_policy(cfg, admin, unknown.value_or(app::Role::user)).all);
    app::Principal user_p;
    user_p.role = app::Role::user;
    const auto user = app::tool_policy(cfg, &user_p);
    CHECK(app::shared_policy(cfg, user, app::Role::admin).names == user.names);   // never widens
}

// ---- NET-4: the fetch size cap is not defeated by compressed responses
TEST(test_safe_fetch_asks_for_uncompressed_bodies) {
    std::mutex mu;
    std::string seen;
    FakeHttpServer site("example", [&](astrala::http::Request& q) {
        const std::scoped_lock l(mu);
        seen = std::string(q.header("accept-encoding").value_or("<none>"));
        return raw_reply("ok", "text/plain");
    });
    const auto port = site.port();
    nc::ClientOptions co;
    co.resolver = std::make_shared<PublicDns>();
    co.test.connect_override = [port](const nc::IpAddress&, std::uint16_t) -> std::optional<nc::Endpoint> {
        return nc::Endpoint{*nc::parse_ip("127.0.0.1"), port};
    };
    nc::Client client(nc::Policy::public_only(), co);
    // plain http: the connect seam cannot terminate TLS for https://example.test/
    const auto r = client.fetch({.method = "GET", .url = "http://example.test/", .headers = {{"Accept-Encoding", "gzip, br"}}}, {});
    REQUIRE(r.has_value());
    const std::scoped_lock l(mu);
    CHECK_EQ(seen, "identity");
}

// ---- NET-3: request bodies are capped before a handler buffers or parses them
TEST(test_body_limit_declared_and_streamed) {
    auto router = std::make_shared<astrala::http::Router>();
    router->use([](astrala::http::Request& q, const astrala::http::Next& next) {
        q.set_body_limit(q.header("authorization") ? 1000 : 100);   // limit_for
        return next(q);
    });
    auto echo = [](astrala::http::Request& q) -> astrala::Result<astrala::http::Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        return astrala::http::Response::json_text(std::format("{{\"n\": {}}}", b->size()));
    };
    REQUIRE(router->add({"POST", "GET"}, "/", echo).has_value());
    astrala::http::Server server(router, {});
    REQUIRE(server.start().has_value());
    Http c(std::format("http://127.0.0.1:{}", server.port()));
    CHECK_EQ(c.post("/", {.content = std::string(100, 'x')}).json(), J(R"({"n": 100})"));
    CHECK_EQ(c.post("/", {.content = std::string(101, 'x')}).status_code, 413);
    CHECK_EQ(c.post("/", {.content = std::string(1000, 'x'), .headers = {{"authorization", "Bearer k"}}}).json(), J(R"({"n": 1000})"));
    CHECK_EQ(c.post("/", {.content = std::string(1001, 'x'), .headers = {{"authorization", "Bearer k"}}}).status_code, 413);
    // no Content-Length: counted as it arrives (50 chunks of 10 bytes)
    std::string chunked = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
    for (int i = 0; i < 50; ++i) chunked += "a\r\n" + std::string(10, 'y') + "\r\n";
    chunked += "0\r\n\r\n";
    CHECK_EQ(parse_raw_response(raw_request(server.port(), chunked)).status_code, 413);
    CHECK_EQ(c.get("/").status_code, 200);
    server.stop();
}

// ---- hardening: startup self-check and refusal
namespace {
app::Config cfg_server(std::string host, bool insecure = false, std::vector<std::string> proxies = {}, std::string public_url = {}) {
    app::Config c;
    c.mode = "server";
    c.server.host = std::move(host);
    c.server.allow_insecure_http = insecure;
    c.server.trusted_proxies = std::move(proxies);
    c.server.public_url = std::move(public_url);
    return c;
}
std::vector<std::string> ids_of(const std::vector<Json>& items) {
    std::vector<std::string> out;
    for (const auto& i : items) out.push_back(i["id"].str());
    return out;
}
std::vector<Json> run_check(const app::Config& c, const stdfs::path& data) {
    return app::selfcheck::run(c, c.server.host, std::nullopt, nullptr, data.string());
}
}   // namespace

TEST(test_server_mode_refuses_network_without_tls_or_proxy) {
    const auto tmp = tmp_path();
    auto cfg = cfg_server("0.0.0.0");
    CHECK_EQ(ids_of(app::selfcheck::fatal(cfg, run_check(cfg, tmp))), std::vector<std::string>{"transport"});
    cfg = cfg_server("0.0.0.0", true);
    CHECK(app::selfcheck::fatal(cfg, run_check(cfg, tmp)).empty());
    cfg = cfg_server("0.0.0.0", false, {"10.0.0.2"}, "https://ai.example.com");
    CHECK(app::selfcheck::fatal(cfg, run_check(cfg, tmp)).empty());
    cfg = cfg_server("127.0.0.1");
    CHECK(app::selfcheck::fatal(cfg, run_check(cfg, tmp)).empty());
}

PARAM_TEST(test_server_mode_refuses_wildcard_trusted_proxies, std::string,
           {{"0.0.0.0/0", "0.0.0.0/0"}, {"::/0", "::/0"}, {"0.0.0.0/1", "0.0.0.0/1"}}) {
    const auto cfg = cfg_server("0.0.0.0", false, {param}, "https://ai.example.com");
    const auto ids = ids_of(app::selfcheck::fatal(cfg, run_check(cfg, tmp_path())));
    CHECK(std::ranges::find(ids, "trusted_proxies") != ids.end());
}

TEST(test_selfcheck_flags_risky_role_grants_and_loose_files) {
    app::Config cfg;
    cfg.mode = "server";
    cfg.tools.user = {"run_command", "web_fetch"};
    cfg.tools.builders_can_author_code = true;
    cfg.tools.allow_auto_mode = {"admin", "builder"};
    const auto tmp = tmp_path();
    write_file(tmp / "config.json", "{}");
#if ASTRALA_WINDOWS
    (void)astrala::fs::set_mode(tmp, 0755);
#else
    ::chmod(tmp.c_str(), 0755);
#endif
#if ASTRALA_WINDOWS
    (void)astrala::fs::set_mode((tmp / "config.json"), 0644);
#else
    ::chmod((tmp / "config.json").c_str(), 0644);
#endif
    std::map<std::string, std::string> ids;
    for (const auto& i : run_check(cfg, tmp)) ids[i["id"].str()] = i["level"].str();
    CHECK(ids["host_tools_user"] == "warning" && ids["author_code"] == "warning" && ids["auto_mode_builder"] == "warning" &&
          ids["data_permissions"] == "warning");
    CHECK(!app::selfcheck::harden_data_dir(tmp.string()).empty());
#if ASTRALA_WINDOWS
    CHECK(astrala::fs::get_mode(tmp).value_or(0) == 0700u);
    CHECK(astrala::fs::get_mode(tmp / "config.json").value_or(0) == 0600u);
#else
    struct stat st{};
    ::stat(tmp.c_str(), &st);
    CHECK_EQ(st.st_mode & 07777, 0700u);
    ::stat((tmp / "config.json").c_str(), &st);
    CHECK_EQ(st.st_mode & 07777, 0600u);
#endif
    ids.clear();
    for (const auto& i : run_check(cfg, tmp)) ids[i["id"].str()] = i["level"].str();
    CHECK_EQ(ids["data_permissions"], "ok");
}

TEST(test_weak_local_token_is_fatal) {
    app::Config cfg;
    const auto tmp = tmp_path();
    auto items = app::selfcheck::run(cfg, "0.0.0.0", std::string_view("hunter2"), nullptr, tmp.string());
    CHECK_EQ(ids_of(app::selfcheck::fatal(cfg, items)), std::vector<std::string>{"weak_token"});
    const std::string strong(24, 'x');
    CHECK(app::selfcheck::fatal(cfg, app::selfcheck::run(cfg, "0.0.0.0", std::string_view(strong), nullptr, tmp.string())).empty());
}

// ---- EXEC-7 (phase 4): the file tools and @mentions do not read Astrala's data folder
TEST(test_read_tools_and_mentions_leave_the_data_folder_alone) {
    const auto data = run_dir("exec7") / "data";   // the scratch data folder (paths.DATA)
    ASSERT_MSG(data.generic_string().find("/.test-data/") != std::string::npos, "tests must run on a scratch data folder");
    stdfs::create_directories(data);
    const auto secret = data / "config.json.exec7";
    write_file(secret, R"({"api_key": "EXEC7-MARKER"})");
    const auto outside = data.parent_path() / "exec7-work";
    stdfs::create_directories(outside);
    write_file(outside / "notes.txt", "EXEC7-MARKER is also the word in this ordinary file");
    const auto link = outside / "innocent.txt";
    if (!stdfs::exists(stdfs::symlink_status(link))) stdfs::create_symlink(secret, link);
    astrala::feat_agent::ToolEnv env;
    env.cwd = outside.string();
    env.data_dir = data;
    auto run = [&](std::string_view tool, const Json& args) { return astrala::feat_agent::run_builtin(tool, args, env); };
    auto permission_error = [](const auto& r) { return !r && r.error().message.starts_with("PermissionError"); };
    for (const std::string& path : {secret.string(), link.string(), std::string("innocent.txt"),
                                   "../" + data.filename().string() + "/config.json.exec7"}) {
        const auto r = run("read_file", obj({{"path", path}}));
        ASSERT_MSG(permission_error(r), path + ": " + (r ? r->text.substr(0, 200) : r.error().message));
    }
    const std::vector<std::pair<std::string, Json>> calls{
        {"list_directory", obj({{"path", data.string()}})},
        {"glob", obj({{"path", data.string()}, {"pattern", "*"}})},
        {"grep", obj({{"path", data.string()}, {"pattern", "MARKER"}})},
        {"grep", obj({{"path", secret.string()}, {"pattern", "MARKER"}})}};
    for (const auto& [fn, args] : calls) {
        const auto r = run(fn, args);
        ASSERT_MSG(permission_error(r), fn + " " + dumps(args) + ": " + (r ? r->text.substr(0, 200) : r.error().message));
    }
    // searching from above the data folder finds the ordinary file and nothing inside the data folder
    const auto found = run("grep", obj({{"path", data.parent_path().string()}, {"pattern", "EXEC7-MARKER"}}));
    REQUIRE(found.has_value());
    CHECK(found->text.find("notes.txt") != std::string::npos && found->text.find("config.json.exec7") == std::string::npos &&
          found->text.find("innocent.txt") == std::string::npos);
    const auto listed = run("glob", obj({{"path", data.parent_path().string()}, {"pattern", "**/*exec7*"}}));
    REQUIRE(listed.has_value());
    CHECK(listed->text.find("config.json.exec7") == std::string::npos);
    const auto normal = run("read_file", obj({{"path", "notes.txt"}}));   // normal reads still work
    REQUIRE(normal.has_value());
    CHECK(normal->text.find("ordinary file") != std::string::npos);
    stdfs::remove(secret);
    stdfs::remove(link);
    // Agent._expand_mentions is file-local in src/feat_agent/loop.cpp (no entry point a test can call)
    skip("the @mention half waits for feat_agent to expose expand_mentions; the file-tool half above passed");
}

KIT_MAIN

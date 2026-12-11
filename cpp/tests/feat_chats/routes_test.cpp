// HTTP tests on a scratch folder (TestApp, real requests). Ports of tests/integration/test_chatx.py,
// tests/integration/test_chatcore.py and the chats/sessions/export/clear parts of tests/integration/test_api.py,
// plus the ownership table: a second account using the first account's ids gets exactly Python's answer.
#include <cstdlib>
#include <algorithm>
#include <format>
#include <mutex>

#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "chats_internal.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "fixture.hpp"
#include "test.hpp"
#include "db/win_posix.hpp"

using namespace chats_test;
using astrala::Json;

namespace {

constexpr std::string_view kAlice = "alice:user";
constexpr std::string_view kBob = "bob:user";
constexpr std::string_view kAdmin = "root:admin";
constexpr std::string_view kBuilder = "bert:builder";

std::string body_of(const Json& j) { return j.dump(); }

void use_extractor() { ::setenv("ASTRALA_CHATS_EXTRACT", ASTRALA_CHATS_EXTRACT_BIN, 1); }

HttpReply raw_post(TestApp& app, std::string_view target, std::string_view body, std::string_view who) {
    return astrala::testing::http_request(app.port(), "POST", target, body, as(who) + "Content-Type: application/octet-stream\r\n");
}

std::string fixture(std::string_view name) {
    auto r = astrala::fs::read_file(std::string(ASTRALA_DOCS_FIXTURES) + "/" + std::string(name), 64 * 1024 * 1024);
    return r ? *r : std::string();
}

}   // namespace

TEST(ownership_table_every_route) {
    TestApp app(options(true, "own"));
    REQUIRE(app.ok());
    const std::string sid = "alicechat0001";
    const std::string chat = R"({"title":"Alice secret","model":"m","messages":[{"role":"user","content":"alice private words"}]})";
    REQUIRE(call(app, "PUT", "/api/chats/" + sid, chat, kAlice).status == 200);
    const auto prompt = call(app, "POST", "/api/prompts", R"({"title":"Mine","text":"alice prompt"})", kAlice);
    REQUIRE(prompt.status == 200);
    const std::string pid = prompt.jstr("id");
    const auto run = call(app, "POST", "/api/compare/runs", R"({"prompt":"q","answers":[{"model":"m","text":"a"}]})", kAlice);
    REQUIRE(run.status == 200);
    const std::string rid = run.jstr("id");
    (void)app.services().db().execute("INSERT INTO replies (ts, user_id, session_id, agent_id, model, output_tokens) VALUES (?,?,?,?,?,?)",
                                      {astrala::db::Value(astrala::feat_chats::now_unix()), astrala::db::Value("alice"),
                                       astrala::db::Value(sid), astrala::db::Value("default"), astrala::db::Value("m"), astrala::db::Value(42)});

    struct Row {
        std::string method, target, body;
        int status;
        std::string want;   // exact body ("" = not compared)
    };
    const std::string no_chat = R"({"detail":"No such chat"})";
    const std::string no_prompt = R"({"detail":"No such prompt"})";
    const std::string no_run = R"({"detail":"No such run"})";
    const std::vector<Row> rows = {
        {"GET", "/api/chats/" + sid, "", 404, no_chat},
        {"PUT", "/api/chats/" + sid, R"({"title":"pwned","messages":[]})", 404, no_chat},
        {"DELETE", "/api/chats/" + sid, "", 200, R"({"ok":true})"},
        {"PUT", "/api/chats/" + sid + "/context", R"({"context":4096})", 404, no_chat},
        {"POST", "/api/chats/" + sid + "/meta", R"({"pinned":true})", 404, no_chat},
        {"GET", "/api/chats/" + sid + "/share", "", 404, no_chat},
        {"GET", "/api/sessions/" + sid + "/export", "", 404, no_chat},
        {"GET", "/api/sessions/" + sid + "/export?format=json", "", 404, no_chat},
        {"GET", "/api/chats", "", 200, R"({"chats":[]})"},
        {"GET", "/api/chats?q=alice", "", 200, R"({"chats":[]})"},
        {"GET", "/api/sessions", "", 200, R"({"sessions":[],"total":0,"retention_days":28})"},
        {"GET", "/api/chatlist", "", 200, R"({"chats":[],"total":0})"},
        {"GET", "/api/chatlist/facets", "", 200, R"({"folders":[],"tags":[],"archived":0,"pinned":0})"},
        {"PUT", "/api/prompts/" + pid, R"({"title":"pwned"})", 404, no_prompt},
        {"DELETE", "/api/prompts/" + pid, "", 404, no_prompt},
        {"GET", "/api/prompts", "", 200, R"({"prompts":[],"can_share":false})"},
        {"GET", "/api/compare/runs/" + rid, "", 404, no_run},
        {"PUT", "/api/compare/runs/" + rid, R"({"votes":{"best":0}})", 404, no_run},
        {"DELETE", "/api/compare/runs/" + rid, "", 404, no_run},
        {"GET", "/api/compare/runs", "", 200, R"({"runs":[],"retention_days":28})"},
        {"GET", "/api/retention", "", 200, R"({"days":28,"allowed":[7,28,90,0],"agents":{}})"},
        {"POST", "/api/data/clear", R"({"scope":"everyone","confirm":"everyone"})", 403,
         R"x({"detail":"Only an administrator can clear everyone's data (confirm must be 'everyone')."})x"},
        {"POST", "/api/data/clear", R"({"scope":"all","confirm":"all"})", 200, ""},
        {"POST", "/api/data/clear", R"({"scope":"agent","agent":"default"})", 200, ""},
    };
    for (const auto& r : rows) {
        const auto got = call(app, r.method, r.target, r.body, kBob);
        if (got.status != r.status || (!r.want.empty() && got.body != r.want))
            std::fprintf(stderr, "  %s %s -> %d %s\n", r.method.c_str(), r.target.c_str(), got.status, got.body.c_str());
        CHECK_EQ(got.status, r.status);
        if (!r.want.empty()) CHECK_EQ(got.body, r.want);
    }
    // bob's clears touched nothing of alice's; his exports and analytics show none of it
    CHECK_EQ(call(app, "GET", "/api/chats/" + sid, "", kAlice).status, 200);
    CHECK_EQ(call(app, "GET", "/api/analytics", "", kBob).json()["totals"]["replies"].int_or(-1), 0);
    CHECK_EQ(call(app, "GET", "/api/analytics", "", kAlice).json()["totals"]["output_tokens"].int_or(-1), 42);
    CHECK(call(app, "GET", "/api/export/sessions", "", kBob).body.find("alice private") == std::string::npos);
    CHECK(call(app, "GET", "/api/export/sessions?format=md", "", kBob).body.find("Alice secret") == std::string::npos);
    CHECK(call(app, "GET", "/api/export/metrics", "", kBob).body.find("alicechat") == std::string::npos);
    CHECK(call(app, "GET", "/api/export/metrics?format=json", "", kBob).body.find("alicechat") == std::string::npos);
    CHECK(call(app, "GET", "/api/prompts/export", "", kBob).body.find("alice prompt") == std::string::npos);
    // an admin is not the owner either (no admin override on conversations or runs)
    CHECK_EQ(call(app, "GET", "/api/chats/" + sid, "", kAdmin).status, 404);
    CHECK_EQ(call(app, "GET", "/api/chats/" + sid + "/share", "", kAdmin).status, 404);
    CHECK_EQ(call(app, "GET", "/api/compare/runs/" + rid, "", kAdmin).status, 404);
    // the owner still sees everything
    CHECK(call(app, "GET", "/api/export/sessions", "", kAlice).body.find("alice private") != std::string::npos);
    CHECK_EQ(call(app, "GET", "/api/compare/runs/" + rid, "", kAlice).status, 200);
    CHECK_EQ(call(app, "GET", "/api/chatlist", "", kAlice).json()["total"].int_or(-1), 1);
    // anonymous callers are refused before any handler
    for (const auto& r : rows) CHECK_EQ(call(app, r.method, r.target, r.body, "").status, 401);
    CHECK_EQ(call(app, "GET", "/canvas/frame", "", "").status, 401);
    CHECK_EQ(call(app, "GET", "/canvas/katex.css", "", "").status, 200);
    // the owner cannot be changed by a body field; a new id becomes the caller's
    REQUIRE(call(app, "PUT", "/api/chats/bobchat0001", R"({"title":"b","user_id":"alice","messages":[]})", kBob).status == 200);
    CHECK_EQ(std::string(call(app, "GET", "/api/chats/bobchat0001", "", kBob).json()["user_id"].str()), "bob");
    CHECK_EQ(call(app, "GET", "/api/chats/bobchat0001", "", kAlice).status, 404);
    // admin clear of everyone works only with the confirmation
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"everyone"})", kAdmin).status, 403);
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"everyone","confirm":"everyone"})", kAdmin).status, 200);
    CHECK_EQ(call(app, "GET", "/api/chats/" + sid, "", kAlice).status, 404);
}

TEST(chats_put_validation_and_meta) {
    TestApp app(options(true, "put"));
    REQUIRE(app.ok());
    CHECK_EQ(call(app, "PUT", "/api/chats/bad%20id", "{}", kAlice).body, R"({"detail":"Bad chat id"})");
    CHECK_EQ(call(app, "PUT", "/api/chats/c1", R"({"messages":"x"})", kAlice).body, R"({"detail":"messages must be a list of message objects"})");
    CHECK_EQ(call(app, "PUT", "/api/chats/c1", R"({"messages":[1]})", kAlice).status, 400);
    CHECK_EQ(call(app, "PUT", "/api/chats/c1", R"({"title":5})", kAlice).body, R"({"detail":"title must be text"})");
    CHECK_EQ(call(app, "PUT", "/api/chats/c1", R"({"folder":[]})", kAlice).body, R"({"detail":"folder must be text"})");
    CHECK_EQ(call(app, "PUT", "/api/chats/c1", "[1]", kAlice).status, 422);
    REQUIRE(call(app, "PUT", "/api/chats/c1", R"({"title":"One","messages":[{"role":"user","content":"x"}],"tags":["a"]})", kAlice).status == 200);
    const auto meta = call(app, "POST", "/api/chats/c1/meta", R"({"pinned":true,"folder":" F ","title":"Two","messages":[]})", kAlice);
    CHECK_EQ(meta.status, 200);
    CHECK_EQ(std::string(meta.json()["folder"].str()), "F");
    CHECK_EQ(std::string(meta.json()["title"].str()), "Two");
    CHECK_EQ(call(app, "POST", "/api/chats/c1/meta", R"({"tags":"x"})", kAlice).body, R"({"detail":"tags must be a list of strings"})");
    CHECK_EQ(call(app, "GET", "/api/chatlist?archived=maybe", "", kAlice).body, R"({"detail":"Use 0 or 1"})");
    CHECK_EQ(call(app, "GET", "/api/chatlist?limit=x", "", kAlice).status, 422);
    const auto list = call(app, "GET", "/api/chatlist?pinned=1&folder=F", "", kAlice);
    CHECK_EQ(list.json()["total"].int_or(-1), 1);
    CHECK_EQ(call(app, "GET", "/api/chats/c1", "", kAlice).json()["messages"].size(), 1u);
    const auto exp = call(app, "GET", "/api/sessions/c1/export?format=json", "", kAlice);
    CHECK_EQ(exp.header("content-disposition"), "attachment; filename=\"Two.json\"");
    CHECK_EQ(call(app, "GET", "/api/export/metrics?table=nope", "", kAlice).body, R"({"detail":"Unknown table"})");
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"all"})", kAlice).body, R"({"detail":"confirm must be 'all'"})");
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"x"})", kAlice).body,
             R"x({"detail":"scope must be 'all' or 'agent' (with an agent id)"})x");
    CHECK_EQ(call(app, "PUT", "/api/chats/c1/context", R"({"context":4096})", kAlice).status, 503);   // model package absent
}

TEST(prompts_crud_isolation_and_sharing) {
    TestApp app(options(true, "prompts"));
    REQUIRE(app.ok());
    auto p = call(app, "POST", "/api/prompts", R"({"title":"Summary","text":"Summarise {{text}}","tags":"writing, short"})", kAlice);
    REQUIRE(p.status == 200);
    CHECK_EQ(p.json()["tags"].dump(), R"(["writing","short"])");
    CHECK(p.json()["mine"].bool_or(false));
    CHECK_EQ(call(app, "POST", "/api/prompts", R"({"title":"x","text":"y","shared":true})", kAlice).status, 403);
    CHECK_EQ(call(app, "POST", "/api/prompts", R"({"title":"","text":"y"})", kAlice).body, R"({"detail":"Give the prompt a title."})");
    CHECK_EQ(call(app, "POST", "/api/prompts", R"({"title":"t","text":"  "})", kAlice).body, R"({"detail":"The prompt text is empty."})");
    CHECK_EQ(call(app, "POST", "/api/prompts", body_of(Json::object({{"title", "t"}, {"text", std::string(50'001, 'x')}})), kAlice).body,
             R"x({"detail":"The prompt is too long (50 000 characters at most)."})x");
    const std::string pid = p.jstr("id");
    CHECK_EQ(std::string(call(app, "PUT", "/api/prompts/" + pid, R"({"title":"Summary 2"})", kAlice).json()["title"].str()), "Summary 2");
    CHECK_EQ(call(app, "GET", "/api/prompts?q=WRITING", "", kAlice).json()["prompts"].size(), 1u);
    auto s = call(app, "POST", "/api/prompts", R"({"title":"Team","text":"Hello team","shared":true})", kBuilder);
    REQUIRE(s.status == 200);
    const std::string sp = s.jstr("id");
    const auto seen = call(app, "GET", "/api/prompts", "", kBob).json()["prompts"];
    CHECK_EQ(seen.size(), 1u);
    CHECK(!seen[0]["mine"].bool_or(true));
    CHECK_EQ(call(app, "PUT", "/api/prompts/" + sp, R"({"text":"changed"})", kBob).body, R"({"detail":"This shared prompt belongs to someone else."})");
    CHECK_EQ(call(app, "DELETE", "/api/prompts/" + sp, "", kBob).status, 403);
    CHECK_EQ(call(app, "DELETE", "/api/prompts/" + sp, "", kAdmin).status, 200);
    const auto exp = call(app, "GET", "/api/prompts/export", "", kAlice);
    CHECK_EQ(exp.header("content-disposition"), "attachment; filename=\"prompts.json\"");
    const auto imp = raw_post(app, "/api/prompts/import", exp.body, kBob);
    CHECK_EQ(imp.body, R"({"imported":1,"skipped":0})");
    CHECK_EQ(raw_post(app, "/api/prompts/import", "not json", kBob).body, R"({"detail":"That is not a JSON file."})");
    CHECK_EQ(raw_post(app, "/api/prompts/import", R"({"prompts":5})", kBob).body, R"({"detail":"Expected a list of prompts."})");
    CHECK_EQ(raw_post(app, "/api/prompts/import", R"([{"title":"a","text":"b"},{"title":""},7])", kBob).body, R"({"imported":1,"skipped":2})");
    std::string many = "[";
    for (int i = 0; i < 1001; ++i) many += i == 0 ? "{}" : ",{}";
    CHECK_EQ(raw_post(app, "/api/prompts/import", many + "]", kBob).body, R"({"detail":"At most 1000 prompts at once."})");
    CHECK_EQ(raw_post(app, "/api/prompts/import", std::string(10 * 1024 * 1024 + 1, ' '), kBob).body,
             R"({"detail":"Too large: the limit is 10 MB."})");
    CHECK_EQ(call(app, "PUT", "/api/prompts/NOT_AN_ID", "{}", kAlice).status, 404);
}

TEST(compare_runs_validation) {
    TestApp app(options(true, "compare"));
    REQUIRE(app.ok());
    auto run = call(app, "POST", "/api/compare/runs",
                    R"({"prompt":"Which?","system":"Be brief","answers":[{"model":"a","text":"One","stats":{"tokens":5,"tps":12.5,"time":0.4,"evil":"x"}},{"model":"b","text":"Two"}]})",
                    kAlice);
    REQUIRE(run.status == 200);
    CHECK_EQ(run.json()["models"].dump(), R"(["a","b"])");
    CHECK_EQ(run.json()["answers"][0]["stats"].dump(), R"({"tokens":5,"tps":12.5,"time":0.4})");
    CHECK(run.json()["council"].is_null());
    const std::string rid = run.jstr("id");
    auto upd = call(app, "PUT", "/api/compare/runs/" + rid, R"({"votes":{"best":1},"council":{"chair":"a","text":"Synthesis","labels":["A","B"]}})", kAlice);
    CHECK_EQ(upd.status, 200);
    CHECK_EQ(upd.json()["votes"].dump(), R"({"best":1})");
    CHECK_EQ(std::string(upd.json()["council"]["text"].str()), "Synthesis");
    CHECK_EQ(call(app, "PUT", "/api/compare/runs/" + rid, R"({"votes":{"best":5}})", kAlice).body,
             R"({"detail":"The best answer is the index of an answer."})");
    CHECK_EQ(call(app, "PUT", "/api/compare/runs/" + rid, R"({"votes":{"best":true}})", kAlice).status, 400);
    CHECK_EQ(call(app, "POST", "/api/compare/runs", R"({"prompt":"x","answers":[{},{},{},{},{}]})", kAlice).body,
             R"({"detail":"A run has 1 to 4 answers."})");
    CHECK_EQ(call(app, "POST", "/api/compare/runs", R"({"prompt":" ","answers":[]})", kAlice).body, R"({"detail":"The prompt is empty."})");
    CHECK_EQ(call(app, "POST", "/api/compare/runs", R"({"prompt":"x","answers":[1]})", kAlice).body, R"({"detail":"Each answer is an object."})");
    CHECK_EQ(call(app, "POST", "/api/compare/runs", R"({"prompt":"x","council":[1]})", kAlice).body, R"({"detail":"Council is an object."})");
    CHECK_EQ(call(app, "POST", "/api/compare/runs", R"({"prompt":"x","votes":[1]})", kAlice).body, R"({"detail":"Votes are an object."})");
    CHECK_EQ(call(app, "POST", "/api/compare/runs", "[1]", kAlice).body, R"({"detail":"Expected an object."})");
    CHECK_EQ(call(app, "POST", "/api/compare/runs", "{bad", kAlice).body, R"({"detail":"Invalid JSON."})");
    const auto listed = call(app, "GET", "/api/compare/runs", "", kAlice).json()["runs"];
    CHECK_EQ(std::string(listed[0]["id"].str()), rid);
    CHECK(listed[0]["council"].bool_or(false));
    CHECK(!listed[0].contains("answers"));
    CHECK_EQ(call(app, "DELETE", "/api/compare/runs/" + rid, "", kAlice).status, 200);
    CHECK_EQ(call(app, "GET", "/api/compare/runs/" + rid, "", kAlice).status, 404);
}

TEST(canvas_frame_headers_and_katex) {
    TestApp app(options(true, "canvas"));
    REQUIRE(app.ok());
    const auto r = call(app, "GET", "/canvas/frame", "", kAlice);
    CHECK_EQ(r.status, 200);
    CHECK(r.header("content-type").starts_with("text/html"));
    const std::string csp = r.header("content-security-policy");
    for (const char* part : {"default-src 'none'", "connect-src 'none'", "form-action 'none'", "base-uri 'none'", "frame-ancestors 'self'",
                             "sandbox allow-scripts"})
        CHECK(csp.find(part) != std::string::npos);
    CHECK(csp.find("allow-same-origin") == std::string::npos);
    CHECK_EQ(r.header("x-content-type-options"), "nosniff");
    CHECK_EQ(r.header("referrer-policy"), "no-referrer");
    CHECK_EQ(r.header("cache-control"), "no-store");
    const auto css = call(app, "GET", "/canvas/katex.css", "", "");
    CHECK_EQ(css.status, 200);
    CHECK(css.body.find("data:font/woff2;base64,") != std::string::npos);
    CHECK(css.body.find("url(fonts/") == std::string::npos);
    CHECK_EQ(css.header("cache-control"), "public, max-age=86400");
}

TEST(share_route_is_owned_and_inert) {
    TestApp app(options(true, "share"));
    REQUIRE(app.ok());
    const std::string hostile = R"(<script>alert(1)</script> [x](javascript:alert(1)) <img src=x onerror=alert(1)>)";
    Json chat = Json::object({{"title", "Share <b>me</b>"}, {"model", "m"}});
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", hostile}}));
    Json call1 = Json::object({{"id", "t1"}, {"name", "web_search"}, {"arguments", Json::object({{"q", "x"}})}});
    Json calls = Json::array();
    calls.push_back(call1);
    msgs.push_back(Json::object({{"role", "assistant"}, {"content", "**Hi** " + hostile}, {"reasoning_content", "secret thoughts"}, {"tool_calls", calls}}));
    msgs.push_back(Json::object({{"role", "tool"}, {"tool_call_id", "t1"}, {"content", "<script>tool()</script>"}}));
    chat.set("messages", msgs);
    REQUIRE(call(app, "PUT", "/api/chats/chatx-share-0001", chat.dump(), kAlice).status == 200);
    const auto r = call(app, "GET", "/api/chats/chatx-share-0001/share", "", kAlice);
    CHECK_EQ(r.status, 200);
    CHECK(r.header("content-type").starts_with("text/html"));
    CHECK_EQ(r.header("content-disposition"), "attachment; filename=\"Share--b-me-b-.html\"");
    CHECK(r.body.find("<strong>Hi</strong>") != std::string::npos);
    CHECK(r.body.find("<script") == std::string::npos);
    CHECK(r.body.find("<img") == std::string::npos);
    CHECK(r.body.find("href=\"javascript") == std::string::npos);
    const auto r2 = call(app, "GET", "/api/chats/chatx-share-0001/share?reasoning=0&tools=0", "", kAlice);
    CHECK(r2.body.find("secret thoughts") == std::string::npos);
    CHECK(r2.body.find("web_search") == std::string::npos);
    CHECK_EQ(call(app, "GET", "/api/chats/chatx-share-0001/share?reasoning=x", "", kAlice).status, 422);
}

TEST(attachment_extraction_through_the_sandboxed_child) {
    use_extractor();
    TestApp app(options(true, "extract"));
    REQUIRE(app.ok());
    auto r = raw_post(app, "/api/attachments/extract?name=notes.md", "# Hello\nworld", kAlice);
    CHECK_EQ(r.body, R"({"name":"notes.md","kind":"markdown","text":"# Hello\nworld","chars":13,"truncated":false})");
    struct Doc {
        const char* file;
        const char* key;
    };
    for (const Doc d : {Doc{"report.docx", ""}, Doc{"budget.xlsx", "sheets"}, Doc{"a.pdf", "pages"}, Doc{"deck.pptx", "slides"},
                        Doc{"book.epub", "title"}, Doc{"t.csv", ""}, Doc{"legacy.txt", ""}}) {
        const auto res = raw_post(app, std::string("/api/attachments/extract?name=") + d.file, fixture(d.file), kAlice);
        CHECK_EQ(res.status, 200);
        const Json j = res.json();
        CHECK_EQ(j["name"].str(), d.file);
        CHECK_EQ(j["text"].str(), fixture(std::string(d.file) + ".attach"));
        if (*d.key != 0) CHECK(j.contains(d.key));
    }
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=budget.xlsx", fixture("budget.xlsx"), kAlice).json()["sheets"].dump(),
             R"(["Budget","Notes","Gone"])");
    // refusals as Python refuses them
    // a broken picture: recognised as a PNG, read by the text recogniser, which cannot decode it
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=x.png", std::string("\x89PNG\r\n\x1a\n") + std::string(100, '\0'), kAlice).status, 422);
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=x.docx", "garbage", kAlice).status, 422);
    // archives: the files inside are read (by extension or by content)
    for (const char* n : {"archive.zip", "archive.dat"}) {
        const auto ar = raw_post(app, std::string("/api/attachments/extract?name=") + n, fixture("archive.zip"), kAlice);
        CHECK_EQ(ar.status, 200);
        CHECK_EQ(std::string(ar.json()["kind"].str()), "archive");
        CHECK(ar.json()["text"].str().find("=== a.txt ===\nhello") != std::string::npos);
    }
    CHECK_EQ(std::string(raw_post(app, "/api/attachments/extract?name=renamed.bin", fixture("renamed_docx.bin"), kAlice).json()["kind"].str()), "docx");
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=data.csv", fixture("report.docx"), kAlice).body,
             R"({"detail":"This looks like binary data, not CSV."})");
    for (const char* hostile : {"zip_bomb_ratio.zip", "zip_bomb_total.zip", "zip_name_dotdot.zip", "zip_name_abs.zip", "zip_lie_big.zip"})
        CHECK_EQ(raw_post(app, std::string("/api/attachments/extract?name=") + hostile + ".docx", fixture(hostile), kAlice).status, 422);
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=xxe.docx", fixture("xxe.docx"), kAlice).body,
             R"({"detail":"The document contains XML entity declarations, which are refused."})");
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=locked.pdf", fixture("locked.pdf"), kAlice).body, R"({"detail":"The PDF is password protected."})");
    CHECK_EQ(std::string(raw_post(app, "/api/attachments/extract?name=../../etc/passwd", "root:x", kAlice).json()["name"].str()), "passwd");
    CHECK_EQ(std::string(raw_post(app, "/api/attachments/extract?name=%0a-x.txt", "hello", kAlice).json()["name"].str()), "\n-x.txt");
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=a.txt", "", kAlice).body, R"({"detail":"The file is empty."})");
    // over the server-wide 25 MB cap: the body-limit layer answers first, as in Python
    CHECK_EQ(raw_post(app, "/api/attachments/extract?name=big.txt", std::string(26 * 1024 * 1024, 'x'), kAlice).body,
             R"({"error":"Request body too large.","detail":"Request body too large."})");
    // nothing is left in the work folder
    std::error_code ec;
    const auto work = std::filesystem::path(app.services().paths().runtime) / "chats-extract";
    CHECK(std::filesystem::is_empty(work, ec));
}

// Every kind of file has an answer (2026-12-10): pictures and scanned PDFs give the text recognised on this Mac (for a
// model that cannot see), and the kinds no extractor reads are refused with what to do instead.
TEST(attachments_every_kind_of_file_is_read_or_refused_with_a_reason) {
    TestApp app(options(true, "kinds"));
    REQUIRE(app.ok());
    // The first text recognition on a Mac prepares Vision's model cache (about 25 s, once; the app keeps it in
    // runtime/kb-extract, shared with the knowledge base): done here, outside the HTTP client's 20 s timeout.
    REQUIRE(astrala::feat_knowledge::image_text(std::filesystem::path(app.services().paths().runtime) / "kb-extract",
                                                fixture("text_on_transparent.png")).has_value());
    const auto post = [&](std::string_view name, const std::string& data) {
        return raw_post(app, "/api/attachments/extract?name=" + std::string(name), data, kAlice);
    };
    // pictures (a transparent PNG: black text on no background), by extension and by content
    for (const char* name : {"note.png", "note"}) {
        const auto r = post(name, fixture("text_on_transparent.png"));
        REQUIRE(r.status == 200);
        CHECK_EQ(std::string(r.json()["kind"].str()), "image");
        CHECK(r.json()["text"].str().find("Dogs are loyal companions.") != std::string::npos);
        CHECK(r.json()["text"].str().find("domesticated from wolves") != std::string::npos);
    }
    // a scanned PDF (a page that is only a picture): its pages are recognised
    {
        const auto r = post("scan.pdf", fixture("scanned_text.pdf"));
        REQUIRE(r.status == 200);
        CHECK_EQ(std::string(r.json()["kind"].str()), "pdf");
        CHECK(r.json()["scanned"].bool_or(false));
        CHECK(r.json()["text"].str().starts_with("[page 1]\nDogs are loyal companions."));
    }
    // a PDF with text keeps its text layer
    CHECK(!post("doc.pdf", fixture("a.pdf")).json()["scanned"].bool_or(false));
    // every kind of file is read: old Office, OpenDocument, databases, archives, pictures of every format
    const auto kind_of = [&](std::string_view name, const std::string& data) {
        const auto r = post(name, data);
        CHECK_EQ(r.status, 200);
        return std::string(r.json()["kind"].str());
    };
    CHECK_EQ(kind_of("Dogs.doc", fixture("more/dogs.doc")), "doc");
    CHECK_EQ(kind_of("Dogs.odt", fixture("more/dogs.odt")), "odt");
    CHECK_EQ(kind_of("pets.sqlite", fixture("more/db.sqlite")), "sqlite");
    CHECK_EQ(kind_of("logs.tar.gz", fixture("more/arc.tar.gz")), "archive");
    CHECK_EQ(kind_of("Budget.numbers", fixture("archive.zip")), "archive");   // a plain ZIP whatever its name
    // what still cannot be read says why and what to do
    const std::string ole("\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1" + std::string(500, '\0'));
    const auto reason = [&](std::string_view name, const std::string& data, int status) {
        const auto r = post(name, data);
        CHECK_EQ(r.status, status);
        return std::string(r.json()["detail"].str());
    };
    CHECK(reason("old.doc", ole, 422).starts_with("The file is not a valid Office 97-2003 document."));
    CHECK(reason("clip.mov", std::string("\0\0\0\x14" "ftypqt  ", 12) + std::string(100, 'x'), 415).starts_with("This video could not be played here"));
    CHECK(reason("clip.bin", std::string("\0\0\0\x18" "ftypisom", 12) + std::string(100, 'x'), 415).starts_with("This video could not be played here"));
    CHECK(reason("logs.tar.gz", std::string("\x1f\x8b\x08\0", 4) + std::string(100, 'x'), 422).starts_with("The archive could not be read"));
    CHECK(reason("tool", std::string("\xcf\xfa\xed\xfe", 4) + std::string(100, '\0'), 415).starts_with("This is a 64-bit Mach-O program"));
    CHECK_EQ(post("data.sqlite", std::string("SQLite format 3\0", 16) + std::string(600, '\0')).status, 422);
    CHECK(reason("art.psd", "8BPS" + std::string(100, '\0'), 422).starts_with("The image could not be read"));
    // pictures: a model that sees gets them as images, any other model the text in them
    const auto vpost = [&](std::string_view name, const std::string& data, bool vision) {
        return raw_post(app, "/api/attachments/extract?vision=" + std::string(vision ? "1" : "0") + "&name=" + std::string(name), data, kAlice);
    };
    {
#if ASTRALA_MACOS
        const auto see = vpost("art.psd", fixture("more/pic.psd"), true);   // Photoshop: drawn here, sent as a JPEG
        REQUIRE(see.status == 200);
        CHECK_EQ(see.json()["pictures"].size(), 1u);
        CHECK(see.json()["pictures"][0].str().starts_with("data:image/jpeg;base64,/9j/"));
        const auto read = vpost("art.psd", fixture("more/pic.psd"), false);
        CHECK(read.json()["text"].str().find("Dogs are loyal companions.") != std::string::npos);
#else
        // Photoshop files are an ImageIO format; off macOS they are refused like any picture that cannot be drawn.
        std::fprintf(stderr, "  [note] Photoshop pictures are read only on macOS (ImageIO): refused here\n");
        const auto see = vpost("art.psd", fixture("more/pic.psd"), true);
        CHECK_EQ(see.status, 422);
        CHECK(std::string(see.json()["detail"].str()).starts_with("The image could not be read"));
#endif
    }
    {
        const auto see = vpost("dogs.docx", fixture("more/dogspic.docx"), true);   // a picture inside a document
        REQUIRE(see.status == 200);
        CHECK_EQ(see.json()["pictures"].size(), 1u);
        CHECK(see.json()["text"].str().find("Dogs Paper") != std::string::npos);
        CHECK(see.json()["text"].str().ends_with("[This file has 1 picture; it is attached as image after this text.]"));
        const auto read = vpost("dogs.docx", fixture("more/dogspic.docx"), false);
        CHECK(!read.json().contains("pictures"));
        CHECK(read.json()["text"].str().find("--- Text found in the pictures of this file ---\n\n[Picture 1: word/media/image1.png]\nDogs are loyal companions.") != std::string::npos);
    }
    {
        const auto see = vpost("pic.pdf", fixture("more/picture.pdf"), true);   // a PDF that is one picture
        REQUIRE(see.status == 200);
        CHECK(see.json()["scanned"].bool_or(false));
        CHECK_EQ(see.json()["pictures"].size(), 1u);
        const auto read = vpost("pic.pdf", fixture("more/picture.pdf"), false);
        CHECK(read.json()["text"].str().starts_with("[page 1]\nDogs are loyal companions."));
        CHECK(read.json()["text"].str().find("Text found in the pictures") == std::string::npos);   // the page text covers it
    }
    {
        // pictures the page took itself (video frames), read for a model that cannot see
        const std::string png = fixture("more/pic.png");
        std::string bundle = "ASTRALA-PICTURES-1\n";
        const auto u32 = [&](std::size_t n) { for (int k = 0; k < 4; ++k) bundle.push_back(static_cast<char>((n >> (8 * k)) & 0xFF)); };
        u32(4);
        bundle += "0:05";
        u32(png.size());
        bundle += png;
        const auto r = raw_post(app, "/api/attachments/pictures", bundle, kAlice);
        REQUIRE(r.status == 200);
        CHECK_EQ(std::string(r.json()["items"][0]["name"].str()), "0:05");
        CHECK(r.json()["items"][0]["text"].str().find("Dogs are loyal companions.") != std::string::npos);
        CHECK_EQ(raw_post(app, "/api/attachments/pictures", "not a bundle", kAlice).status, 400);
    }
    // an SVG is text (XML), not a picture to recognise
    const auto svg = post("logo.svg", R"(<svg xmlns="http://www.w3.org/2000/svg"><text>Hello</text></svg>)");
    CHECK_EQ(svg.status, 200);
    CHECK(svg.json()["text"].str().find("Hello") != std::string::npos);
}

TEST(local_mode_owner_sees_everything) {
    TestApp app(options(false, "local"));
    REQUIRE(app.ok());
    REQUIRE(app.put("/api/chats/l1", R"({"title":"L","messages":[]})").status == 200);
    CHECK_EQ(std::string(app.get("/api/chats/l1").json()["user_id"].str()), "owner");
    CHECK_EQ(app.get("/api/chats").json()["chats"].size(), 1u);
    CHECK_EQ(app.get("/api/prompts").json()["can_share"].bool_or(true), false);
    CHECK_EQ(app.post("/api/data/clear", R"({"scope":"all","confirm":"all"})").json()["deleted"].dump(),
             R"({"sessions":1,"replies":0,"tool_events":0,"approvals":0,"downloads":0,"checkpoints":0})");
}

TEST(export_redaction_fails_closed_without_a_redactor) {
    TestApp app(options(true, "redact503"));
    REQUIRE(app.ok());
    REQUIRE(call(app, "PUT", "/api/chats/r1", R"({"title":"k","messages":[{"role":"user","content":"sk-proj-abcdefghijklmnopqrstuvwxyz0123456789"}]})", kAlice).status == 200);
    CHECK_EQ(call(app, "GET", "/api/export/sessions", "", kAlice).status, 200);   // setting off: plain export
    REQUIRE(app.services().settings().update_settings(Json::object({{"redact_exports", true}})));
    const auto r = call(app, "GET", "/api/export/sessions?format=md", "", kAlice);
    CHECK_EQ(r.status, 503);
    CHECK(r.body.find("sk-proj") == std::string::npos);
}

TEST(deletion_listeners_fire_after_the_row_is_gone) {
    TestApp app(options(true, "listeners"));
    REQUIRE(app.ok());
    auto store = app.services().find<astrala::feat_chats::ChatStore>();
    REQUIRE(store != nullptr);
    std::mutex m;
    std::vector<std::string> seen;
    store->on_chat_deleted([&](std::string_view id, const std::optional<std::string>& owner) {
        const bool gone = !*store->owner(id);   // called after the row is deleted
        std::scoped_lock lock(m);
        seen.push_back(std::string(id) + "/" + owner.value_or("-") + (gone ? "" : "/STILL-THERE"));
    });
    for (const char* id : {"d1", "d2", "d3"}) REQUIRE(call(app, "PUT", std::string("/api/chats/") + id, R"({"title":"x","messages":[],"agent_id":"ag1"})", kAlice).status == 200);
    REQUIRE(call(app, "PUT", "/api/chats/b1", R"({"title":"x","messages":[],"agent_id":"ag1"})", kBob).status == 200);
    REQUIRE(call(app, "PUT", "/api/chats/b2", R"({"title":"x","messages":[]})", kBob).status == 200);
    CHECK_EQ(call(app, "DELETE", "/api/chats/d1", "", kBob).status, 200);    // not bob's: nothing deleted, nobody told
    CHECK(seen.empty());
    CHECK_EQ(call(app, "DELETE", "/api/chats/d1", "", kAlice).status, 200);
    CHECK_EQ(call(app, "DELETE", "/api/chats/d1", "", kAlice).status, 200);  // already gone: no second call
    CHECK((seen == std::vector<std::string>{"d1/alice"}));
    seen.clear();
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"agent","agent":"ag1"})", kBob).status, 200);
    CHECK((seen == std::vector<std::string>{"b1/bob"}));
    seen.clear();
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"all","confirm":"all"})", kAlice).status, 200);
    std::ranges::sort(seen);
    CHECK((seen == std::vector<std::string>{"d2/alice", "d3/alice"}));
    seen.clear();
    CHECK_EQ(call(app, "POST", "/api/data/clear", R"({"scope":"everyone","confirm":"everyone"})", kAdmin).status, 200);
    CHECK((seen == std::vector<std::string>{"b2/bob"}));
}

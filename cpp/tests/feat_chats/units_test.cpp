// Unit tests: ports of tests/unit/test_chatcore.py (organisation fields, filters, facets, update_meta, retention
// plan), tests/unit/test_analytics_scope.py, the share-as-HTML escaping rules (tests/security/test_markdown.py idea)
// and the Python text helpers.
#include <filesystem>
#include <format>
#include <unistd.h>

#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "chats_internal.hpp"
#include "test.hpp"

using astrala::Json;
using namespace std::literals;
using namespace astrala::feat_chats;
namespace db = astrala::db;

namespace {

db::Database open_db() {
    auto d = db::Database::open(":memory:");
    if (!d) std::abort();
    if (!db::apply_core_schema(*d)) std::abort();
    return std::move(*d);
}

Json parse(std::string_view s) {
    auto j = Json::parse(s);
    return j ? *j : Json();
}

void put(ChatStore& s, db::Database& d, const std::string& sid, const std::string& user = "owner", const std::string& agent = "default",
         std::optional<double> updated = std::nullopt, Json extra = Json::object()) {
    Json chat = Json::object({{"title", sid}, {"messages", Json::array()}, {"agent_id", agent}, {"user_id", user}});
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", "hi " + sid}}));
    chat.set("messages", msgs);
    for (const auto& [k, v] : extra.members()) chat.set(k, v);
    if (!s.put(sid, chat)) std::abort();
    if (updated) (void)d.execute("UPDATE sessions SET updated=?, created=? WHERE id=?", {db::Value(*updated), db::Value(*updated), db::Value(sid)});
}

std::vector<std::string> ids(const Json& rows) {
    std::vector<std::string> out;
    for (const Json& r : rows.items()) out.push_back(r["id"].str());
    return out;
}

}   // namespace

TEST(python_text_helpers) {
    CHECK_EQ(std::string(py_strip("  x y　\n")), "x y");
    CHECK_EQ(std::string(cp_prefix("héllo", 2)), "hé");
    CHECK_EQ(cp_len("héllo"), 5u);
    CHECK_EQ(py_str(parse(R"([1, "a'b", null, true, 1.5, {"k": "v"}])")), R"([1, "a'b", None, True, 1.5, {'k': 'v'}])");
    CHECK_EQ(dumps(parse(R"({"a":[1,2],"b":"é"})")), "{\"a\": [1, 2], \"b\": \"é\"}");
    CHECK_EQ(collapse_space("  a \t b\n", "-"), "-a-b-");
    CHECK(valid_id("abc_DEF-123"));
    CHECK(!valid_id(""));
    CHECK(!valid_id("a/b"));
    CHECK(!valid_id(std::string(65, 'a')));
    CHECK_EQ(attachment_name("..\\..\\etc/passwd"), "passwd");
    CHECK_EQ(attachment_name(""), "file");
    CHECK_EQ(attachment_name("dir/"), "dir");
    CHECK_EQ(attachment_name("/"), "file");
    CHECK_EQ(cp_len(attachment_name(std::string(300, 'x') + ".txt")), 200u);
}

TEST(clean_org_rules) {
    Json o = clean_org(parse(R"({"pinned": 1, "folder": "  Work  ", "tags": ["x", "y", "x", "", "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"], "keep": 0})"));
    CHECK_EQ(o.dump(), R"({"pinned":true,"keep":false,"folder":"Work","tags":["x","y","zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"]})");
    CHECK_EQ(clean_org(parse(R"({"tags": "notalist", "folder": null})")).dump(), R"({"folder":null,"tags":[]})");
    Json many = Json::object();
    Json tags = Json::array();
    for (int i = 0; i < 20; ++i) tags.push_back(std::to_string(i));
    many.set("tags", tags);
    many.set("folder", std::string(100, 'f'));
    Json c = clean_org(many);
    CHECK_EQ(c["tags"].size(), 12u);
    CHECK_EQ(c["folder"].str().size(), 80u);
}

TEST(org_fields_roundtrip_and_unknown_fields) {
    auto d = open_db();
    ChatStore s(d);
    put(s, d, "a", "owner", "default", std::nullopt,
        parse(R"({"pinned": true, "folder": "  Work  ", "tags": ["x", "y", "x", ""], "keep": 1, "tree": {"n": [1, 2]}})"));
    auto got = s.get("a");
    REQUIRE(got && *got);
    CHECK((**got)["pinned"].bool_or(false));
    CHECK_EQ((**got)["folder"].str(), "Work");
    CHECK_EQ((**got)["tags"].dump(), R"(["x","y"])");
    CHECK_EQ((**got)["tree"].dump(), R"({"n":[1,2]})");
    CHECK_EQ((**got)["user_id"].str(), "owner");
    // A save without the organisation fields keeps what the row had.
    REQUIRE(s.put("a", parse(R"({"title": "a2", "messages": [], "tree": {"n": [3]}})")));
    got = s.get("a");
    CHECK((**got)["pinned"].bool_or(false));
    CHECK_EQ((**got)["folder"].str(), "Work");
    CHECK_EQ((**got)["tree"].dump(), R"({"n":[3]})");
    // owner never changes
    REQUIRE(s.put("a", parse(R"({"title": "x", "user_id": "mallory"})")));
    CHECK_EQ(**s.owner("a"), "owner");
    CHECK(!*s.get("a", std::string("mallory")));
}

TEST(list_filters_sort_and_facets) {
    auto d = open_db();
    ChatStore s(d);
    const double now = now_unix();
    put(s, d, "p1", "owner", "default", now - 100, parse(R"({"pinned": true, "folder": "Work", "tags": ["red"]})"));
    put(s, d, "n1", "owner", "default", now - 10, parse(R"({"folder": "Work", "tags": ["red", "blue"]})"));
    put(s, d, "ar", "owner", "default", now - 5, parse(R"({"archived": true, "tags": ["blue"]})"));
    put(s, d, "other", "bob", "default", std::nullopt, parse(R"({"pinned": true, "folder": "Work", "tags": ["red"]})"));
    auto lst = [&](ListQuery q) {
        q.user = "owner";
        auto r = s.list(q);
        return r ? ids(*r) : std::vector<std::string>{"error"};
    };
    CHECK((lst({}) == std::vector<std::string>{"ar", "n1", "p1"}));
    CHECK((lst({.pinned_first = true}) == std::vector<std::string>{"p1", "ar", "n1"}));
    CHECK((lst({.archived = false, .pinned_first = true}) == std::vector<std::string>{"p1", "n1"}));
    CHECK((lst({.archived = true}) == std::vector<std::string>{"ar"}));
    CHECK((lst({.folder = "Work"}) == std::vector<std::string>{"n1", "p1"}));
    CHECK((lst({.tag = "blue"}) == std::vector<std::string>{"ar", "n1"}));
    CHECK((lst({.pinned = true}) == std::vector<std::string>{"p1"}));
    CHECK_EQ(*s.count({.user = "owner", .tag = "red"}), 2);
    auto f = s.facets(std::string("owner"));
    REQUIRE(f);
    CHECK_EQ((*f)["folders"].dump(), R"([{"name":"Work","count":2}])");
    CHECK_EQ((*f)["tags"].dump(), R"([{"name":"blue","count":2},{"name":"red","count":2}])");
    CHECK_EQ((*f)["archived"].int_or(-1), 1);
    CHECK_EQ((*f)["pinned"].int_or(-1), 1);
    // search with LIKE escaping and a snippet
    put(s, d, "q1", "owner", "default", std::nullopt, parse(R"({"messages": [{"role": "user", "content": "find 100% of_it here"}]})"));
    auto rows = s.list({.q = "100%", .user = "owner"});
    REQUIRE(rows);
    CHECK_EQ(rows->size(), 1u);
    CHECK_EQ((*rows)[0]["snippet"].str(), "q1 find 100% of_it here…");
    CHECK(!(*rows)[0].contains("text"));
    CHECK_EQ(s.list({.q = "_x", .user = "owner"})->size(), 0u);
}

TEST(update_meta_keeps_updated_and_transcript) {
    auto d = open_db();
    ChatStore s(d);
    REQUIRE(s.put("m", parse(R"({"title": "m", "messages": [{"role": "user", "content": "x", "id": "u1"}]})")));
    (void)d.execute("UPDATE sessions SET updated=1000.0 WHERE id='m'");
    auto row = s.update_meta("m", parse(R"({"pinned": true, "tags": ["t"], "title": "Renamed", "messages": []})"));
    REQUIRE(row && *row);
    CHECK((**row)["pinned"].bool_or(false));
    CHECK_EQ((**row)["tags"].dump(), R"(["t"])");
    CHECK_EQ((**row)["title"].str(), "Renamed");
    CHECK_EQ((**row)["updated"].double_or(0), 1000.0);
    auto got = s.get("m");
    CHECK_EQ((**got)["messages"].dump(), R"([{"role":"user","content":"x","id":"u1"}])");
    CHECK(!*s.update_meta("m", parse(R"({"archived": true})"), std::string("bob")));
    CHECK(!*s.update_meta("nope", parse(R"({"archived": true})")));
    auto blank = s.update_meta("m", parse(R"({"title": "   "})"));
    CHECK_EQ((**blank)["title"].str(), "Renamed");
}

TEST(transcript_text_is_python_json) {
    auto d = open_db();
    ChatStore s(d);
    REQUIRE(s.put("t", parse(R"({"title": "été", "messages": [{"role": "user", "content": "a"}], "created": 5})")));
    auto row = d.one("SELECT transcript, tags, provider, message_count, text FROM sessions WHERE id='t'");
    REQUIRE(row && *row);
    const std::string tr((*row)->text_or("transcript", ""));
    CHECK(tr.starts_with("{\"title\": \"été\", \"messages\": [{\"role\": \"user\", \"content\": \"a\"}], \"created\": 5, \"id\": \"t\", \"updated\": "));
    CHECK(tr.ends_with("\"pinned\": false, \"archived\": false, \"folder\": null, \"tags\": [], \"keep\": false}"));
    CHECK_EQ((*row)->text_or("tags", "?"), "[]");
    CHECK((*row)->is_null("provider"));
    CHECK_EQ((*row)->text_or("text", ""), "été\na");
}

TEST(share_markdown_escapes_everything) {
    auto html = share_inline("<script>alert(1)</script> [x](javascript:alert(1)) <img src=x onerror=alert(1)> **b** `<i>` [ok](https://e.com/?a=1&b=2)");
    REQUIRE(html);
    CHECK(html->find("<script") == std::string::npos);
    CHECK(html->find("<img") == std::string::npos);
    CHECK(html->find("javascript:") == std::string::npos || html->find("href=\"javascript") == std::string::npos);
    CHECK(html->find("<strong>b</strong>") != std::string::npos);
    CHECK(html->find("<code>&lt;i&gt;</code>") != std::string::npos);
    CHECK(html->find("<a href=\"https://e.com/?a=1&amp;b=2\" rel=\"noopener noreferrer\">ok</a>") != std::string::npos);
    auto md = share_markdown("# T\n\n- a\n- b\n\n1. x\n2. y\n\n> q\n\n```py\n<x>\n```\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\n---\n");
    REQUIRE(md);
    CHECK_EQ(*md, "<h2>T</h2>\n<ul><li>a</li><li>b</li></ul>\n<ol><li>x</li><li>y</li></ol>\n<blockquote><p>q</p></blockquote>\n"
                  "<pre><div class=\"lang\">py</div><code class=\"lang-py\">&lt;x&gt;</code></pre>\n"
                  "<table><thead><tr><th>a</th><th>b</th></tr></thead><tbody><tr><td>1</td><td>2</td></tr></tbody></table>\n<hr>");
    auto start = share_markdown("3. c\n4. d");
    CHECK_EQ(*start, "<ol start=\"3\"><li>c</li><li>d</li></ol>");
    auto auto_link = share_inline("see https://x.org/a. and \"https://y.org\"");
    CHECK_EQ(*auto_link, "see <a href=\"https://x.org/a\" rel=\"noopener noreferrer\">https://x.org/a</a>. and &quot;"
                         "<a href=\"https://y.org&quot\" rel=\"noopener noreferrer\">https://y.org&quot</a>;");
    CHECK_EQ(share_inline("![alt <b>](http://x/y.png)").value_or(""), "<span class=\"img\">[image: alt &lt;b&gt;]</span>");
    CHECK_EQ(share_inline("``a`b`` and `c`").value_or(""), "<code>a`b</code> and <code>c</code>");
    CHECK_EQ(share_inline("a\0b"sv).value_or(""), "ab");
}

TEST(render_chat_page_is_inert) {
    Json chat = parse(R"({"title": "Share <b>me</b>", "model": "m", "updated": 0, "messages": [
        {"role": "user", "content": "<script>alert(1)</script>", "images": ["/etc/passwd"]},
        {"role": "assistant", "content": "**Hi**", "reasoning_content": "secret thoughts",
         "tool_calls": [{"id": "t1", "name": "web_search", "arguments": {"q": "x"}}], "stats": {"output_tokens": 5, "tps": 12.5}},
        {"role": "tool", "tool_call_id": "t1", "content": "<script>tool()</script>"},
        {"role": "notice", "content": "<b>n</b>"}]})");
    auto page = render_chat(chat, true, true, "/nonexistent-uploads", "Astrala <x>", 0);
    REQUIRE(page);
    CHECK(page->find("<script") == std::string::npos);
    CHECK(page->find("<title>Share &lt;b&gt;me&lt;/b&gt;</title>") != std::string::npos);
    CHECK(page->find("secret thoughts") != std::string::npos);
    CHECK(page->find("Tool call: web_search") != std::string::npos);
    CHECK(page->find("&lt;script&gt;tool()&lt;/script&gt;") != std::string::npos);
    CHECK(page->find("5 tokens · 12.5 tok/s") != std::string::npos);
    CHECK(page->find("Shared from Astrala &lt;x&gt; on ") != std::string::npos);
    CHECK(page->find("<img") == std::string::npos);
    auto bare = render_chat(chat, false, false, "", "Astrala", 0);
    CHECK(bare->find("secret thoughts") == std::string::npos);
    CHECK(bare->find("web_search") == std::string::npos);
}

TEST(analytics_scope_and_csv) {
    auto d = open_db();
    for (const auto& [user, agent, tps] : std::vector<std::tuple<std::string, std::string, double>>{
             {"alice", "a1", 10.0}, {"alice", "a1", 20.0}, {"bob", "b1", 99.0}}) {
        (void)d.execute("INSERT INTO replies (ts, user_id, agent_id, model, output_tokens, tps, ttft, elapsed) VALUES (?,?,?,?,?,?,?,?)",
                        {db::Value(now_unix() - 60), db::Value(user), db::Value(agent), db::Value("m"), db::Value(10), db::Value(tps),
                         db::Value(0.5), db::Value(1.0)});
    }
    Scope alice{.user = "alice", .channel = std::nullopt, .end_user = std::nullopt, .channels = std::nullopt};
    auto sum = analytics_summary(d, std::nullopt, std::nullopt, std::nullopt, std::nullopt, alice, now_unix());
    REQUIRE(sum);
    CHECK_EQ((*sum)["totals"]["replies"].int_or(-1), 2);
    CHECK_EQ((*sum)["totals"]["avg_tps"].double_or(0), 15.0);
    CHECK_EQ((*sum)["totals"]["output_tokens"].int_or(-1), 20);
    CHECK_EQ((*sum)["by_agent"][0]["key"].str(), "a1");
    auto all = analytics_summary(d, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, now_unix());
    CHECK_EQ((*all)["totals"]["replies"].int_or(-1), 3);
    auto csv = metrics_csv(d, "replies", std::nullopt, std::nullopt, std::nullopt, std::nullopt, alice);
    REQUIRE(csv);
    CHECK(csv->starts_with("id,time,session_id,agent_id,"));
    CHECK_EQ(std::count(csv->begin(), csv->end(), '\n'), 3);
    CHECK_EQ(csv_safe("=1+1"), "'=1+1");
    CHECK_EQ(csv_safe("-x"), "'-x");
    CHECK_EQ(csv_safe("ok"), "ok");
}

TEST(session_markdown_shape) {
    Json chat = parse(R"({"title": "T", "agent_name": "Ag", "model": "m", "updated": 0, "messages": [
        {"role": "user", "content": "hi\nthere"}, {"role": "assistant", "content": "yo", "tool_calls": [{"id": "1", "name": "x", "arguments": {"a": 1}}],
         "stats": {"output_tokens": 3, "ttft": 0.25}}, {"role": "tool", "tool_call_id": "1", "content": "res", "is_error": true}]})");
    const std::string md = session_markdown(chat, 1, 0);
    CHECK(md.starts_with("# T\n\n_Ag · m · "));
    CHECK(md.find("## User\n\nhi\nthere\n\n## Assistant\n\nyo\n\n**Tool call: `x`**\n\n```json\n{\n \"a\": 1\n}\n```\n\nResult (error):\n\n```\nres\n```\n\n_3 tokens · first token 0.25 s_\n") != std::string::npos);
}

namespace {
// tests/unit/test_analytics_scope.py's fixture: six replies and tool events across accounts, channels and end users.
db::Database scope_db() {
    auto d = open_db();
    const double now = now_unix();
    const std::vector<std::tuple<std::string, std::optional<std::string>, std::optional<std::string>>> rows = {
        {"alice", std::nullopt, std::nullopt}, {"alice", "key1", "visitor-1"}, {"alice", "key1", "visitor-2"},
        {"alice", "key2", "visitor-1"}, {"bob", std::nullopt, std::nullopt}, {"bob", std::nullopt, std::nullopt}};
    int i = 0;
    for (const auto& [user, channel, end_user] : rows) {
        const db::Value ch = channel ? db::Value(*channel) : db::Value();
        const db::Value eu = end_user ? db::Value(*end_user) : db::Value();
        (void)d.execute("INSERT INTO replies (ts, user_id, channel, end_user, agent_id, model, session_id, output_tokens) VALUES (?,?,?,?,?,?,?,?)",
                        {db::Value(now - i), db::Value(user), ch, eu, db::Value("ag"), db::Value("m"), db::Value("s" + std::to_string(i)), db::Value(10)});
        (void)d.execute("INSERT INTO tool_events (ts, user_id, channel, end_user, agent_id, name, ok) VALUES (?,?,?,?,?,?,?)",
                        {db::Value(now - i), db::Value(user), ch, eu, db::Value("ag"), db::Value("web_search"), db::Value(1)});
        ++i;
    }
    return d;
}
Scope sc(std::optional<std::string> user, std::optional<std::string> channel = std::nullopt, std::optional<std::string> end_user = std::nullopt,
         std::optional<bool> channels = std::nullopt) {
    return Scope{.user = std::move(user), .channel = std::move(channel), .end_user = std::move(end_user), .channels = channels};
}
Json summary_of(db::Database& d, const std::optional<Scope>& s) {
    auto r = analytics_summary(d, std::nullopt, std::nullopt, std::nullopt, std::nullopt, s, now_unix());
    return r ? *r : Json();
}
}   // namespace

TEST(analytics_summary_scope_table) {   // test_summary_scope
    auto d = scope_db();
    const std::vector<std::pair<std::optional<Scope>, int>> cases = {
        {std::nullopt, 6}, {sc("alice"), 4}, {sc("bob"), 2}, {sc("carol"), 0}, {sc("alice", "key1"), 2},
        {sc("alice", std::nullopt, "visitor-1"), 2}, {sc("alice", "key1", "visitor-2"), 1}, {sc("bob", "key1"), 0},
        {sc("alice", std::nullopt, std::nullopt, true), 3}, {sc("alice", std::nullopt, std::nullopt, false), 1}};
    for (const auto& [s, n] : cases) CHECK_EQ(summary_of(d, s)["totals"]["replies"].int_or(-1), n);
}

TEST(analytics_exports_respect_scope) {   // test_exports_respect_scope
    auto d = scope_db();
    auto csv = metrics_csv(d, "replies", std::nullopt, std::nullopt, std::nullopt, std::nullopt, sc("bob"));
    REQUIRE(csv);
    CHECK_EQ(std::count(csv->begin(), csv->end(), '\n'), 3);
    CHECK(csv->find(",s4,") != std::string::npos && csv->find(",s5,") != std::string::npos);
    auto js = metrics_json(d, std::nullopt, std::nullopt, std::nullopt, std::nullopt, sc("alice", "key2"), now_unix());
    REQUIRE(js);
    CHECK_EQ((*js)["replies"].size(), 1u);
    CHECK_EQ(std::string((*js)["replies"][0]["session_id"].str()), "s3");
    auto tools = metrics_csv(d, "tool_events", std::nullopt, std::nullopt, std::nullopt, std::nullopt, sc("carol"));
    CHECK_EQ(std::count(tools->begin(), tools->end(), '\n'), 1);
}

TEST(analytics_filter_lists_name_only_the_accounts_own_agents_and_models) {
    auto d = scope_db();
    (void)d.execute("INSERT INTO replies (ts, user_id, agent_id, agent_name, model, session_id, output_tokens) VALUES (?,?,?,?,?,?,?)",
                    {db::Value(now_unix()), db::Value("bob"), db::Value("bobs-agent"), db::Value("Bob's secret project"),
                     db::Value("bobs-private-model"), db::Value("sb"), db::Value(1)});
    for (const auto& s : {sc("alice"), sc("alice", "key1"), sc("carol")}) {
        const Json f = summary_of(d, s)["filters"];
        CHECK(f["models"].dump().find("bobs-private-model") == std::string::npos);
        CHECK(f["agents"].dump().find("bobs-agent") == std::string::npos);
    }
    const Json alice = summary_of(d, sc("alice", "key1"))["filters"];
    CHECK_EQ(alice["models"].dump(), R"(["m"])");
    CHECK_EQ(alice["agents"].size(), 1u);
    CHECK_EQ(std::string(alice["agents"][0]["id"].str()), "ag");
    CHECK_EQ(summary_of(d, sc("carol"))["filters"].dump(), R"({"agents":[],"models":[]})");
    const Json bob = summary_of(d, sc("bob"))["filters"];
    CHECK(bob["models"].dump().find("bobs-private-model") != std::string::npos);
    CHECK(bob["agents"].dump().find("Bob's secret project") != std::string::npos);
    const Json everyone = summary_of(d, std::nullopt)["filters"];
    CHECK_EQ(everyone["models"].dump(), R"(["bobs-private-model","m"])");
}

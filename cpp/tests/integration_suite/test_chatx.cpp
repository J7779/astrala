// Port of tests/integration/test_chatx.py: chatx routes on a real server-mode Astrala (scratch data, fake model
// backends): attachment extraction, chat sharing as HTML, the prompt library (sharing by role), the preview frame's
// headers and the saved compare runs — with isolation between accounts and anonymous callers refused.
#include <regex>

#include "i2_common.hpp"

using namespace i2;

namespace {

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<World>("sm", [] {
               auto w = std::make_shared<World>();
               w->fakes = start_fakes();
               w->sm = std::make_unique<ServerMode>("chatx-int", w->fakes.ports);
               w->sm->start();
               return w;
           }).sm;
}

RequestOptions body_named(std::string name, std::string content) {
    return {.content = std::move(content), .params = {{"name", std::move(name)}}};
}

}   // namespace

TEST(test_anonymous_is_refused) {
    auto& s = sm();
    const std::vector<std::pair<std::string, std::string>> routes{
        {"POST", "/api/attachments/extract?name=a.txt"}, {"GET", "/api/prompts"}, {"POST", "/api/prompts"},
        {"GET", "/api/compare/runs"}, {"GET", "/canvas/frame"}, {"GET", "/api/chats/abc12345/share"}};
    for (const auto& [method, path] : routes)
        ASSERT_MSG(s.anon->r(method, path).status_code == 401, method + " " + path);
}

// ------------------------------------------------------------------ 1. extraction

TEST(test_extract_text_docx_and_refusals) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto r = a.r("POST", "/api/attachments/extract", std::nullopt, body_named("notes.md", "# Hello\nworld"));
    REQUIRE(r.status_code == 200 && r.json()["kind"] == Json("markdown") && r.json()["text"] == Json("# Hello\nworld"));
    const auto docx = zip_stored({{"word/document.xml",
                                   R"(<w:document xmlns:w="w"><w:body><w:p><w:r><w:t>Docx text</w:t></w:r></w:p></w:body></w:document>)"}});
    r = a.r("POST", "/api/attachments/extract", std::nullopt, body_named("a.docx", docx));
    REQUIRE(r.status_code == 200 && r.json()["text"] == Json("Docx text"));
    REQUIRE(a.r("POST", "/api/attachments/extract", std::nullopt, body_named("x.png", PNG_SIG + std::string(100, '\0'))).status_code == 422);   // a picture now: read by text recognition, which cannot decode it
    REQUIRE(a.r("POST", "/api/attachments/extract", std::nullopt, body_named("x.docx", "garbage")).status_code == 422);
    auto big = a.r("POST", "/api/attachments/extract", std::nullopt, body_named("big.txt", std::string(26 * 1024 * 1024, 'x')));
    REQUIRE(big.status_code == 413);
    auto no_csrf = s.without_csrf(a);
    REQUIRE(no_csrf->r("POST", "/api/attachments/extract", std::nullopt, body_named("a.txt", "hi")).status_code == 403);
}

// ------------------------------------------------------------------ 2. share

TEST(test_share_is_owned_and_inert) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    const std::string sid = "chatx-share-0001";
    const std::string hostile = "<script>alert(1)</script> [x](javascript:alert(1)) <img src=x onerror=alert(1)>";
    Json chat = obj({{"title", "Share <b>me</b>"}, {"model", FAKE}});
    chat.set("messages",
             arr({obj({{"role", "user"}, {"content", hostile}}),
                  obj({{"role", "assistant"}, {"content", "**Hi** " + hostile}, {"reasoning_content", "secret thoughts"},
                       {"tool_calls", J(R"([{"id": "t1", "name": "web_search", "arguments": {"q": "x"}}])")}}),
                  obj({{"role", "tool"}, {"tool_call_id", "t1"}, {"content", "<script>tool()</script>"}})}));
    REQUIRE(a.r("PUT", "/api/chats/" + sid, chat).status_code == 200);
    auto r = a.r("GET", "/api/chats/" + sid + "/share");
    REQUIRE(r.status_code == 200 && starts_with(r.headers.value("content-type"), "text/html"));
    const auto cd = r.headers.value("content-disposition");
    REQUIRE(cd.find("attachment") != std::string::npos && cd.find(".html") != std::string::npos);
    const std::string& doc = r.text;
    REQUIRE(doc.find("<strong>Hi</strong>") != std::string::npos && doc.find("secret thoughts") != std::string::npos &&
            doc.find("web_search") != std::string::npos);
    const auto seen = start_tags(doc);
    for (const auto& t : seen)
        ASSERT_MSG(t.tag != "script" && t.tag != "img" && t.tag != "iframe" && t.tag != "svg", t.tag);
    const std::regex safe_href("^(https?:|mailto:)");
    for (const auto& t : seen)
        for (const auto& [k, v] : t.attrs) {
            const bool bad_on = starts_with(k, "on");
            const bool bad_href = k == "href" && !(v && std::regex_search(*v, safe_href));
            ASSERT_MSG(!bad_on && !bad_href, t.tag + " " + k + " " + v.value_or("None"));
        }
    auto r2 = a.r("GET", "/api/chats/" + sid + "/share", std::nullopt, {.params = {{"reasoning", "0"}, {"tools", "0"}}});
    REQUIRE(r2.text.find("secret thoughts") == std::string::npos && r2.text.find("web_search") == std::string::npos);
    REQUIRE(b.r("GET", "/api/chats/" + sid + "/share").status_code == 404);
    REQUIRE(s.admin->r("GET", "/api/chats/" + sid + "/share").status_code == 404);
}

// ------------------------------------------------------------------ 3. prompts

TEST(test_prompts_crud_isolation_and_sharing) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    auto& builder = *s.builder;
    auto pr = a.r("POST", "/api/prompts", J(R"({"title": "Summary", "text": "Summarise {{text}} in {{words|100}} words", "tags": "writing, short"})"));
    ASSERT_MSG(pr.status_code == 200, pr.text);
    const Json p = pr.json();
    const std::string pid = p["id"].str();
    REQUIRE(p["tags"] == J(R"(["writing", "short"])") && p["mine"].truthy() && !p["shared"].truthy());
    REQUIRE(a.r("POST", "/api/prompts", J(R"({"title": "x", "text": "y", "shared": true})")).status_code == 403);   // users cannot share
    REQUIRE(a.r("POST", "/api/prompts", J(R"({"title": "", "text": "y"})")).status_code == 400);
    REQUIRE(has(col(a.get("/api/prompts")["prompts"]), pid));
    REQUIRE(!has(col(b.get("/api/prompts")["prompts"]), pid));
    REQUIRE(b.r("PUT", "/api/prompts/" + pid, J(R"({"title": "pwned"})")).status_code == 404);
    REQUIRE(b.r("DELETE", "/api/prompts/" + pid).status_code == 404);
    REQUIRE(a.r("PUT", "/api/prompts/" + pid, J(R"({"title": "Summary 2"})")).json()["title"] == Json("Summary 2"));
    REQUIRE(col(a.get("/api/prompts", {.params = {{"q", "writing"}}})["prompts"], "title") == std::vector<std::string>{"Summary 2"});

    const Json sp = builder.r("POST", "/api/prompts", J(R"({"title": "Team prompt", "text": "Hello team", "shared": true})")).json();
    REQUIRE(sp["shared"].truthy());
    const std::string spid = sp["id"].str();
    {
        const Json lst = b.get("/api/prompts")["prompts"];
        const Json* found = nullptr;
        for (const auto& x : lst.items())
            if (x["id"].str() == spid) found = &x;
        REQUIRE(found && !(*found)["mine"].truthy());
    }
    REQUIRE(b.r("PUT", "/api/prompts/" + spid, J(R"({"text": "changed"})")).status_code == 403);
    REQUIRE(b.r("DELETE", "/api/prompts/" + spid).status_code == 403);
    REQUIRE(s.admin->r("DELETE", "/api/prompts/" + spid).status_code == 200);   // admins may remove shared prompts

    auto exp = a.r("GET", "/api/prompts/export");
    REQUIRE(exp.status_code == 200 && exp.headers.value("content-disposition").find("attachment") != std::string::npos);
    const Json data = exp.json();
    REQUIRE(col(data["prompts"], "title") == std::vector<std::string>{"Summary 2"});
    const Json imp = b.r("POST", "/api/prompts/import", std::nullopt, {.content = exp.text}).json();
    REQUIRE(imp == J(R"({"imported": 1, "skipped": 0})"));
    std::vector<Json> mine_b;
    const Json all_b = b.get("/api/prompts");
    for (const auto& x : all_b["prompts"].items())
        if (x["mine"].truthy()) mine_b.push_back(x);
    REQUIRE(mine_b.size() == 1 && mine_b[0]["title"] == Json("Summary 2") && mine_b[0]["id"].str() != pid);
    REQUIRE(b.r("POST", "/api/prompts/import", std::nullopt, {.content = "not json"}).status_code == 400);
    REQUIRE(a.r("DELETE", "/api/prompts/" + pid).status_code == 200);
}

// ------------------------------------------------------------------ 4. preview frame

TEST(test_canvas_frame_headers) {
    auto& s = sm();
    auto r = s.user_a->r("GET", "/canvas/frame");
    REQUIRE(r.status_code == 200 && starts_with(r.headers.value("content-type"), "text/html"));
    const auto csp = r.headers.value("content-security-policy");
    for (const char* part : {"default-src 'none'", "connect-src 'none'", "form-action 'none'", "base-uri 'none'",
                             "frame-ancestors 'self'", "sandbox allow-scripts"})
        ASSERT_MSG(csp.find(part) != std::string::npos, part);
    REQUIRE(csp.find("allow-same-origin") == std::string::npos);
    REQUIRE(r.headers.value("x-content-type-options") == "nosniff" && r.headers.value("referrer-policy") == "no-referrer");
    REQUIRE(r.headers.value("cache-control") == "no-store");
    auto css = s.anon->r("GET", "/canvas/katex.css");
    REQUIRE(css.status_code == 200 && css.text.find("data:font/woff2;base64,") != std::string::npos &&
            css.text.find("url(fonts/") == std::string::npos);
}

// ------------------------------------------------------------------ 5. compare runs

TEST(test_compare_runs_isolation_votes_and_validation) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    Json body = J(R"({"prompt": "Which is better?", "system": "Be brief"})");
    body.set("answers", arr({obj({{"model", FAKE}, {"text", "One"}, {"stats", J(R"({"tokens": 5, "tps": 12.5, "time": 0.4, "evil": "x"})")}}),
                             J(R"({"model": "lmstudio::fake-tags", "text": "Two", "stats": {"tokens": 7}})")}));
    auto rr = a.r("POST", "/api/compare/runs", body);
    ASSERT_MSG(rr.status_code == 200, rr.text);
    const Json run = rr.json();
    REQUIRE(run["models"] == arr({FAKE, "lmstudio::fake-tags"}) &&
            run["answers"][0]["stats"] == J(R"({"tokens": 5, "tps": 12.5, "time": 0.4})"));
    const std::string rid = run["id"].str();
    auto upd = a.r("PUT", "/api/compare/runs/" + rid,
                   obj({{"votes", J(R"({"best": 1})")}, {"council", obj({{"chair", FAKE}, {"text", "Synthesis"}, {"labels", arr({"A", "B"})}})}}));
    REQUIRE(upd.status_code == 200 && upd.json()["votes"] == J(R"({"best": 1})") && upd.json()["council"]["text"] == Json("Synthesis"));
    REQUIRE(a.r("PUT", "/api/compare/runs/" + rid, J(R"({"votes": {"best": 5}})")).status_code == 400);
    REQUIRE(a.r("POST", "/api/compare/runs", J(R"({"prompt": "x", "answers": [{}, {}, {}, {}, {}]})")).status_code == 400);
    REQUIRE(a.r("POST", "/api/compare/runs", J(R"({"prompt": " ", "answers": []})")).status_code == 400);
    const Json listed = a.get("/api/compare/runs")["runs"];
    REQUIRE(listed[0]["id"].str() == rid && listed[0]["council"] == Json(true) && !listed[0].contains("answers"));
    REQUIRE(!has(col(b.get("/api/compare/runs")["runs"]), rid));
    const std::vector<std::pair<std::string, std::optional<Json>>> calls{
        {"GET", std::nullopt}, {"PUT", J(R"({"votes": {"best": 0}})")}, {"DELETE", std::nullopt}};
    for (const auto& [method, bd] : calls) {
        REQUIRE(b.r(method, "/api/compare/runs/" + rid, bd).status_code == 404);
        REQUIRE(s.admin->r(method, "/api/compare/runs/" + rid, bd).status_code == 404);
    }
    REQUIRE(a.get("/api/compare/runs/" + rid)["votes"] == J(R"({"best": 1})"));
    REQUIRE(a.r("DELETE", "/api/compare/runs/" + rid).status_code == 200);
    REQUIRE(a.r("GET", "/api/compare/runs/" + rid).status_code == 404);
}

KIT_MAIN

// Port of tests/ui/test_ui_agent_entry.py (Playwright) onto the C++ CDP kit: the docked "Test your agent" panel
// beside the agent settings, a message that searches a knowledge base and calls a file tool, the activity map's nodes,
// a node's details, Map/List, filters, panel toggle and resize (keyboard and drag), the 390 px sheet in dark mode, and
// in server mode an account with role "user" that sees its shared agents with "Talk" only; the stored conversation
// route with live activity. No console errors. Screenshots go to the scratch data folder.
// Deliberate differences: pages open with the "splash seen" session flag (as uikit's other ports); the role-user test
// signs in through the login form instead of an API request in the browser context (same session cookie).
#include <algorithm>
#include <cmath>

#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;

namespace {

struct EntrySite {
    std::uint16_t po = 0, pl = 0;
    std::unique_ptr<FakeBackend> fo, fl;
    std::unique_ptr<Server> srv;
    bool ok = false;
    EntrySite() {
        po = free_port();
        pl = free_port();
        fo = std::make_unique<FakeBackend>("ollama", po);
        fl = std::make_unique<FakeBackend>("lmstudio", pl);
        const auto data = make_data("agententry-ui", Json::object({{"default_model", kFake}, {"preload_on_open", false}}), fake_provider_config(po, pl));
        srv = std::make_unique<Server>(data, std::vector<std::string>{}, engines_env(data));
        ok = srv->start();
    }
};

EntrySite& site() {
    static EntrySite s;
    return s;
}

Json post(std::uint16_t port, std::string_view path, const Json& body) {
    return http(port, "POST", path, body.dump(), "Content-Type: application/json\r\n").json();
}

// tests/ui/test_ui_agent_entry.py kb_agent: an agent with list_directory and a BM25 knowledge base holding one text.
Json kb_agent(std::uint16_t port, std::string_view name) {
    Json a = post(port, "/api/agents", Json::object({{"name", name}, {"model", kFake}, {"instructions", "Be brief."}, {"tools_enabled", true},
                                                     {"tools", Json(Json::Array{Json("list_directory")})},
                                                     {"starters", Json(Json::Array{Json("What are the opening hours?")})}}));
    Json kb = post(port, "/api/kb/new", Json::object({{"name", "Hours KB"}}));
    kb.set("retrieval", "bm25");
    Json full = a;
    full.set("knowledge", Json(Json::Array{kb}));
    const std::string aid = S(a["id"]), kid = S(kb["id"]);
    if (http(port, "PUT", "/api/agents/" + aid, full.dump(), "Content-Type: application/json\r\n").status != 200) note("agent PUT failed");
    (void)post(port, std::format("/api/kb/{}/sources", kid), Json::object({{"agent_id", aid}, {"kind", "text"}, {"title", "Opening hours"},
                                                                         {"ref", "The shop opening hours are nine to five on weekdays."}}));
    (void)post(port, std::format("/api/kb/{}/index", kid), Json::object({{"agent_id", aid}}));
    for (int i = 0; i < 100; ++i) {
        const Json info = http(port, "GET", "/api/kb/" + kid).json();
        if (info["chunks"].truthy() && S(info.at_path({"job", "state"})) != "running") break;
        std::this_thread::sleep_for(200ms);
    }
    return a;
}

std::string hidden_js(std::string_view css) {   // Playwright state "hidden": absent, or no box / visibility hidden
    return std::format("(() => {{ const e = document.querySelector({}); if (!e) return true; const r = e.getBoundingClientRect();"
                       " return r.width === 0 || r.height === 0 || getComputedStyle(e).visibility === 'hidden'; }})()", js(css));
}
bool is_hidden(Browser& b, std::string_view css) { return b.eval(hidden_js(css)).bool_or(false); }

bool wait_has(Browser& b, std::string_view css, std::string_view text, std::chrono::milliseconds timeout = 15s) {
    return b.wait_js(std::format("[...document.querySelectorAll({})].some((e) => e.offsetParent && e.innerText.includes({}))", js(css), js(text)), timeout);
}

std::vector<std::string> strings(const Json& j) {
    std::vector<std::string> out;
    for (const auto& x : j.items()) out.push_back(S(x));
    return out;
}

std::size_t index_of(const std::vector<std::string>& v, std::string_view x) {
    return static_cast<std::size_t>(std::ranges::find(v, x) - v.begin());
}

bool contains(const std::vector<std::string>& v, std::string_view x) { return std::ranges::find(v, x) != v.end(); }

}   // namespace

TEST(ui_agent_entry__docked_panel_map_details_views_and_resize) {
    REQUIRE(site().ok);
    const Server& srv = *site().srv;
    const Json a = kb_agent(srv.port(), "Entry Agent");
    REQUIRE(a["id"].is_string());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 900}));
    REQUIRE(b.goto_url(srv.base() + "/#/agents/" + S(a["id"])));
    REQUIRE(b.wait_role("heading", "Test your agent", false, "#ae-panel", 20s));
    CHECK_EQ(S(b.eval(std::format("{}.getAttribute('aria-pressed')", Browser::role_js("button", "Test", true)))), std::string("true"));
    CHECK(b.eval(std::format("(() => {{ const e = {}; return !!e && !!e.offsetParent; }})()", Browser::role_js("tab", "Overview"))).bool_or(false));   // settings on the left
    // unsaved edits: the panel says what it tests
    CHECK(b.click_role("tab", "Instructions"));
    CHECK(b.fill("textarea.instructions", "Be brief. Edited."));
    CHECK(b.wait_text("Testing the saved draft — save to include your changes.", 5s));
    CHECK(b.click_role("button", "Save", false, "#ae-panel .stp-dirty"));
    CHECK(b.wait_text("Saved: the next message uses your changes", 10s));
    CHECK(is_hidden(b, "#ae-panel .stp-dirty"));
    // a starter sends a message; the map fills in
    CHECK(b.click_role("button", "What are the opening hours?", false, "#ae-panel"));
    REQUIRE(wait_has(b, "#ae-panel .st-msg.bot .st-chip", "test session", 30s));
    CHECK(b.inner_text("#ae-panel .st-msg.bot .st-text").contains("Tool said"));
    CHECK(b.click_role("button", "Activity", false, "#ae-panel .stp-seg"));
    REQUIRE(b.wait_visible("#ae-panel .am-flow", 5s));
    const std::string flow = "document.querySelector('#ae-panel .am-flow')";
    const auto labels = strings(b.eval(std::format("[...{}.querySelectorAll('.am-label')].map((e) => e.innerText.trim())", flow)));
    note("labels: " + b.eval(std::format("[...{}.querySelectorAll('.am-label')].map((e) => e.innerText.trim())", flow)).dump());
    REQUIRE(labels.size() >= 2);
    CHECK_EQ(labels[0], std::string("Message received"));
    CHECK_EQ(labels[1], std::string("No topic: general answer"));
    CHECK(contains(labels, "Searched Hours KB"));
    CHECK(contains(labels, "Knowledge: 1 excerpt"));
    CHECK(contains(labels, "List folder ."));
    CHECK_EQ(labels.back(), std::string("Reply"));
    CHECK(std::ranges::any_of(labels, [](const std::string& x) { return x.starts_with("Model call · "); }));
    CHECK(index_of(labels, "Searched Hours KB") < index_of(labels, "Knowledge: 1 excerpt"));
    CHECK(index_of(labels, "Knowledge: 1 excerpt") < index_of(labels, "List folder ."));
    CHECK_EQ(b.eval(std::format("{}.querySelectorAll('.am-node.s-running').length", flow)).int_or(-1), 0);
    CHECK_EQ(b.eval(std::format("{}.querySelectorAll('.am-node.s-done').length", flow)).int_or(-1), static_cast<std::int64_t>(labels.size()));
    (void)b.screenshot(srv.data() / "agententry-map.png");
    // details drawer
    CHECK(b.click_js(std::format("{}.querySelector('.am-node[data-kind=file] .am-card')", flow)));
    REQUIRE(b.wait_visible("#ae-panel .am-drawer", 5s));
    std::string text = b.inner_text("#ae-panel .am-drawer");
    std::string lower = text;
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(text.contains("list_directory"));
    CHECK(text.contains("not required"));
    CHECK(lower.contains("files"));
    CHECK(b.wait_role("button", "Copy", false, "#ae-panel .am-drawer"));
    b.press("Escape");
    CHECK(b.wait_js(hidden_js("#ae-panel .am-drawer"), 5s));
    CHECK(b.click_js(std::format("{}.querySelector('.am-node[data-kind=knowledge] .am-card')", flow)));
    CHECK(b.wait_visible("#ae-panel .am-drawer", 5s));
    text = b.inner_text("#ae-panel .am-drawer");
    CHECK(text.contains("Opening hours"));
    CHECK(text.contains("base Hours KB"));
    CHECK(text.contains("cited"));
    CHECK(b.click_role("button", "Close details", false, "#ae-panel .am-drawer"));
    CHECK(b.click_js(std::format("[...{}.querySelectorAll('.am-node[data-kind=model] .am-card')].at(-1)", flow)));
    CHECK(b.click_js("[...document.querySelectorAll('#ae-panel .am-drawer details.am-long summary')].at(-1)"));   // long values are collapsed
    CHECK(b.wait_js("document.querySelector('#ae-panel .am-drawer').innerText.includes('Be brief. Edited.')", 3s));   // the exact system prompt
    CHECK(b.click_role("button", "Close details", false, "#ae-panel .am-drawer"));
    // filters and Map / List
    CHECK(b.click("#ae-panel .am-chip[data-filter=files]"));
    b.wait_ms(200);
    const auto kinds = strings(b.eval(std::format("[...{}.querySelectorAll('.am-node')].map((e) => e.dataset.kind)", flow)));
    CHECK(contains(kinds, "file"));
    CHECK(!contains(kinds, "kb_search"));
    CHECK(!contains(kinds, "model"));
    CHECK(b.click("#ae-panel .am-chip[data-filter=files]"));
    CHECK(b.click_role("button", "List", false, "#ae-panel .stp-act .am-views"));
    CHECK(wait_has(b, "#ae-panel .st-sec summary", "Knowledge", 5s));
    CHECK(b.click_role("button", "Map", false, "#ae-panel .stp-act .am-views"));
    // message <-> map selection
    CHECK(b.click_role("button", "Conversation", false, "#ae-panel .stp-seg"));
    CHECK(b.click_role("button", "Activity", false, "#ae-panel .st-msg.bot"));
    CHECK(b.wait_visible("#ae-panel .am-turn.sel", 5s));
    // resize by keyboard and by drag; the width is remembered
    const double w0 = box(b, "document.querySelector('#ae-panel')")["width"].double_or(0);
    const std::string sep = "document.querySelector('[role=separator][aria-label=\"Resize the test panel\"]')";
    (void)b.eval(sep + ".focus()");
    arrow_left(b);
    arrow_left(b);
    const double wk = box(b, "document.querySelector('#ae-panel')")["width"].double_or(0);
    if (std::abs(wk - (w0 + 32)) > 2) note(std::format("keyboard resize {} -> {}", w0, wk));
    CHECK(std::abs(wk - (w0 + 32)) <= 2);
    const Json sb = box(b, sep);
    const double sx = sb["x"].double_or(0), sy = sb["y"].double_or(0);
    drag(b, sx + 4, sy + 200, sx - 340, sy + 200, 5);
    b.wait_ms(200);
    const double w1 = box(b, "document.querySelector('#ae-panel')")["width"].double_or(0);
    CHECK(w1 > 760);
    CHECK_EQ(S(b.eval("localStorage.getItem('astrala.ae.width')")), std::to_string(static_cast<long>(std::lround(w1))));
    // wide enough: conversation and map side by side
    CHECK(b.visible("#ae-panel .stp-conv"));
    CHECK(b.visible("#ae-panel .stp-act"));
    (void)b.screenshot(srv.data() / "agententry-split.png");
    // toggle off and on
    CHECK(b.click_role("button", "Test", true));
    CHECK(b.wait_js(hidden_js("#ae-panel"), 3s));
    CHECK(b.click_role("button", "Test", true));
    CHECK(b.wait_visible("#ae-panel"));
    // new conversation clears both views
    CHECK(b.click_role("button", "New conversation", false, "#ae-panel"));
    CHECK(b.wait_js("document.querySelectorAll('#ae-panel .am-turn').length === 0 && document.querySelectorAll('#ae-panel .st-msg').length === 0", 3s));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_agent_entry__phone_sheet_dark) {
    REQUIRE(site().ok);
    const Server& srv = *site().srv;
    const Json a = kb_agent(srv.port(), "Phone Entry");
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 390, .height = 844, .scheme = "dark"}));
    REQUIRE(b.goto_url(srv.base() + "/#/agents/" + S(a["id"])));
    REQUIRE(b.wait_role("tab", "Overview", false, {}, 20s));
    CHECK(is_hidden(b, "#ae-panel"));
    CHECK(b.click_role("button", "Test", true));
    REQUIRE(b.wait_visible("#ae-panel"));
    b.wait_ms(300);   // the sheet slides in
    const Json pb = box(b, "document.querySelector('#ae-panel')");
    CHECK(std::abs(pb["width"].double_or(0) - 390) <= 1);
    CHECK(std::abs(pb["height"].double_or(0) - 844) <= 1);
    CHECK(b.fill_label("Test message", "hello", false, "#ae-panel"));
    CHECK(b.click_role("button", "Send", false, "#ae-panel"));
    REQUIRE(wait_has(b, "#ae-panel .st-msg.bot .st-chip", "test session", 30s));
    CHECK(b.click_role("button", "Activity", false, "#ae-panel .stp-seg"));
    CHECK(b.wait_visible("#ae-panel .am-node[data-kind=reply]", 5s));
    const Json over = b.eval("[...document.querySelectorAll('#ae-panel *')].filter(e => e.getBoundingClientRect().right > innerWidth + 1 && e.offsetParent).map(e => e.tagName + '.' + e.className)");
    if (over.size()) note(over.dump());
    CHECK(over.is_array() && over.size() == 0);
    (void)b.screenshot(srv.data() / "agententry-390-dark.png");
    CHECK(b.click_role("button", "Close the test panel", false, "#ae-panel"));
    CHECK(b.wait_js(hidden_js("#ae-panel"), 3s));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_agent_entry__role_user_sees_talk_only) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend fo("ollama", po), fl("lmstudio", pl);
    ServerMode sm("agententry-ui-roles", fake_provider_config(po, pl));
    REQUIRE(sm.start());
    const Json shared = sm.builder.r("POST", "/api/agents", Json::object({{"name", "Org Helper"}, {"model", kFake}, {"instructions", "x"}, {"visibility", "org"}})).json();
    REQUIRE(shared["id"].is_string());
    (void)sm.builder.r("POST", "/api/agents", Json::object({{"name", "Builder Private"}, {"model", kFake}, {"instructions", "x"}}));
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 900}));
    REQUIRE(sign_in(b, sm.base(), "user-a@example.com", kUserPw));
    REQUIRE(b.goto_url(sm.base() + "/#/agents"));
    REQUIRE(b.tag(".agent-card", "Org Helper", "org-card", 20s));
    CHECK(b.eval(std::format("(() => {{ const e = {}; return !!e && !!e.offsetParent; }})()", Browser::role_js("button", "Talk", false, "[data-uitest=org-card]"))).bool_or(false));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Edit", false, "[data-uitest=org-card]"); }, 0));
    CHECK(uikit::count_is([&] { return b.count_role("button", "More", false, "[data-uitest=org-card]"); }, 0));
    CHECK_EQ(b.eval("[...document.querySelectorAll('.agent-card')].filter((e) => e.innerText.includes('Builder Private')).length").int_or(-1), 0);
    CHECK(uikit::count_is([&] { return b.count_role("button", "New agent"); }, 0));
    CHECK(uikit::count_is([&] { return b.count_role("tab", "Subagents"); }, 0));
    (void)b.screenshot(sm.data() / "agententry-user-list.png");
    // the editor is not offered: #/agents/<id> goes to the conversation route, never the panel or a trace
    REQUIRE(b.goto_url(sm.base() + "/#/agents/" + S(shared["id"])));
    b.wait_ms(1500);
    CHECK(uikit::count_is([&] { return b.count("#ae-panel"); }, 0));
    CHECK(uikit::count_is([&] { return b.count_role("tab", "Instructions"); }, 0));
    std::vector<std::string> studio;
    for (auto& e : b.errors()) if (e.contains("studiotest")) studio.push_back(e);
    report(studio);
    CHECK(studio.empty());
    sm.stop();
}

TEST(ui_agent_entry__stored_conversation_with_live_activity) {
    // #/agents/<id>/chat hosts the chat UI (chat.js embedAgentChat) and the Activity toggle draws the map from the run
    // events it emits; leaving gives the chat UI back to the Code page.
    REQUIRE(site().ok);
    const Server& srv = *site().srv;
    const Json a = kb_agent(srv.port(), "Talk Agent");
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 900}));
    REQUIRE(b.goto_url(srv.base() + "/#/agents/" + S(a["id"])));
    CHECK(b.click_role("button", "Open conversation", false, {}, 20s));
    REQUIRE(b.wait_visible(".ae-chat-host #composer-input", 20s));
    CHECK(b.url().contains("/chat"));
    CHECK(b.click_role("button", "Activity", false, ".ae-chat-head"));
    CHECK(b.fill(".ae-chat-host #composer-input", "what are the opening hours"));
    b.press("Enter");
    REQUIRE(b.wait_visible(".ae-chat-act .am-node[data-kind=reply].s-done", 30s));
    const auto kinds = strings(b.eval("[...document.querySelectorAll('.ae-chat-act .am-node')].map((e) => e.dataset.kind)"));
    note("kinds: " + b.eval("[...document.querySelectorAll('.ae-chat-act .am-node')].map((e) => e.dataset.kind)").dump());
    REQUIRE(!kinds.empty());
    CHECK_EQ(kinds.front(), std::string("message"));
    CHECK(contains(kinds, "knowledge"));
    CHECK(contains(kinds, "file"));
    CHECK(contains(kinds, "model"));
    CHECK_EQ(kinds.back(), std::string("reply"));
    CHECK(!contains(kinds, "kb_search"));   // per-base searches are recorded by the traced test run only
    (void)b.screenshot(srv.data() / "agententry-conversation.png");
    CHECK(b.click_role("button", "All agents"));
    CHECK(b.tag(".agent-card", "Talk Agent", "talk-card", 10s));
    CHECK(uikit::count_is([&] { return b.count("#page-agents #composer-input"); }, 0));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

// Ports of tests/ui/test_ui_projects.py, test_ui_runs.py, test_ui_lanserve.py and test_ui_knowledgex.py (Playwright)
// onto the C++ CDP kit (uikit.hpp). Same deliberate differences as small_pages_test.cpp; "locator(css, has_text=..)"
// scoping is done with Browser::tag (data-uitest attribute) and get_by_label with Browser::fill_label.
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <format>
#include <functional>
#include <string>

#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

void report(const std::vector<std::string>& errors) {
    for (const auto& e : errors) std::fputs(std::format("  error: {}\n", e).c_str(), stderr);
}

bool wait_for(const std::function<bool()>& f, std::chrono::seconds timeout) {   // harness.wait_for
    const auto until = std::chrono::steady_clock::now() + uikit::patient(timeout);
    do {
        if (f()) return true;
        std::this_thread::sleep_for(200ms);
    } while (std::chrono::steady_clock::now() < until);
    return false;
}

Json post(const Server& s, std::string_view path, const Json& body) { return http(s.port(), "POST", path, body.dump()).json(); }
Json get(const Server& s, std::string_view path) { return http(s.port(), "GET", path).json(); }

Json J(std::string_view text) {
    auto j = Json::parse(text);
    return j ? *j : Json();
}

bool port_closed(std::uint16_t port) {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = ::connect(s, static_cast<const sockaddr*>(static_cast<const void*>(&a)), sizeof a) == 0;
    ::close(s);
    return !ok;
}

}   // namespace

// ---------------------------------------------------------------- tests/ui/test_ui_projects.py

namespace {
Server& workspace_server() {
    static Server srv(make_data("workspace-ui", Json::object({{"preload_on_open", false}})));
    static const bool started = srv.start();
    (void)started;
    return srv;
}

void projects_page(int width) {
    Server& srv = workspace_server();
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 860, .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/projects"));
    REQUIRE(b.wait_visible("#page-projects:not([hidden]) #pj-new"));
    CHECK(b.click("#pj-new"));
    const std::string name = std::format("Garden {}", width);
    CHECK(b.fill("#pj-f-name", name));
    CHECK(b.fill("#pj-f-instr", "Answer in metric units."));
    CHECK(b.click_role("button", "Create", true));
    CHECK(b.wait_js(std::format("(document.querySelector('#pj-title') || {{}}).innerText?.includes({})", js(name))));
    Json p;
    (void)wait_for([&] {   // the title can show before the list call sees the new row (slow ASan build)
        for (const auto& x : get(srv, "/api/workspace/projects")["projects"].items())
            if (x["name"].str() == name) p = x;
        return p.is_object();
    }, 10s);
    REQUIRE(p.is_object());
    CHECK_EQ(p["instructions"].str(), std::string("Answer in metric units."));
    CHECK(b.click("#pj-newchat"));
    const bool chat_url = b.wait_js("/#\\/(chat|code)\\/[A-Za-z0-9_-]+$/.test(location.href)");   // static/js now opens #/code/<id>; the Python test predates it
    if (!chat_url) std::fputs(("  url " + b.url() + "\n").c_str(), stderr);
    CHECK(chat_url);
    // The chat page shows #/code for a moment while it mounts, then the conversation again: read the id once it is there.
    std::string chat_id;
    (void)wait_for([&] { chat_id = b.eval("location.hash.split('/')[2] || ''").string_or(""); return !chat_id.empty(); }, 10s);
    CHECK_EQ(get(srv, "/api/workspace/chat-projects")["map"][chat_id].str(), p["id"].str());
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/projects/" + p["id"].str()));
    CHECK(b.wait_visible(".pj-chat"));
    CHECK(b.click("#pj-edit"));
    CHECK(b.fill("#pj-f-name", name + " renamed"));
    CHECK(b.click_role("button", "Save", true));
    CHECK(b.wait_js(std::format("(document.querySelector('#pj-title') || {{}}).innerText?.includes({})", js(name + " renamed"))));
    CHECK(b.click("#pj-delete"));
    CHECK(b.click_role("button", "Delete", true, "[role=dialog],[role=alertdialog],dialog,.dialog"));
    CHECK(b.wait_visible("#pj-new"));
    bool left = false;
    for (const auto& x : get(srv, "/api/workspace/projects")["projects"].items()) left = left || x["id"] == p["id"];
    CHECK(!left);
    CHECK_EQ(http(srv.port(), "GET", "/api/chats/" + chat_id).status, 200);   // the chat is kept
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

void memory_settings(int width) {
    Server& srv = workspace_server();
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 860, .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('memory'))");
    REQUIRE(b.wait_visible(".ws-sec #ws-mem-new"));
    CHECK(uikit::count_is([&] { return b.count_text(".ws-sec", "not removed by the 28-day retention"); }, 1));
    const std::string fact = std::format("Prefers tea over coffee w{}", width);
    CHECK(b.fill("#ws-mem-new", fact));
    CHECK(b.click_role("button", "Add", false, ".ws-add"));
    CHECK(b.tag("#ws-mem-list .ws-row", fact, "fact-row"));
    auto has_fact = [&] {
        for (const auto& m : get(srv, "/api/workspace/memory")["memories"].items()) if (m["text"].str() == fact) return true;
        return false;
    };
    CHECK(has_fact());
    CHECK(b.fill("#ws-mem-new", "my password: hunter2222"));
    CHECK(b.click_role("button", "Add", false, ".ws-add"));
    CHECK(b.wait_text("Secrets are never stored"));
    CHECK(b.fill("#ws-mem-search", "zzz-nothing"));
    CHECK(b.wait_text("No memories match."));
    CHECK(b.fill("#ws-mem-search", ""));
    CHECK(b.tag("#ws-mem-list .ws-row", fact, "fact-row"));
    if (b.count_role("button", "Delete memory", false, "[data-uitest=fact-row]") != 1)
        std::fputs(("  row: " + std::string(b.eval("(document.querySelector('[data-uitest=fact-row]') || {}).outerHTML").string_or("none")) + "\n").c_str(), stderr);
    CHECK(b.click_role("button", "Delete memory", false, "[data-uitest=fact-row]"));
    CHECK(b.wait_js(std::format("![...document.querySelectorAll('#ws-mem-list .ws-row')].some((r) => r.innerText.includes({}))", js(fact))));
    CHECK(!has_fact());
    // skills and commands tabs
    CHECK(b.click(".ws-top .tab", "Skills"));
    CHECK(b.tag(".ws-row", "code-review", "skill-row"));
    CHECK(b.click(".ws-top .tab", "Commands"));
    CHECK(b.click("#ws-cmd-new"));
    const std::string cmd = std::format("tea{}", width);
    CHECK(b.fill_label("Command name", cmd));
    CHECK(b.fill_label("Template", "Brew $ARGUMENTS"));
    CHECK(b.click_role("button", "Save", true));
    CHECK(b.tag("#ws-cmd-list .ws-row", "/" + cmd, "cmd-row"));
    bool saved = false;
    for (const auto& c : get(srv, "/api/workspace/commands")["commands"].items()) saved = saved || c["name"].str() == cmd;
    CHECK(saved);
    CHECK(b.click(".ws-top .tab", "Hooks"));   // local mode: the owner is the administrator
    CHECK(b.wait_visible("#ws-hook-new"));
    // the refused secret is a deliberate 400; the browser logs that response, nothing else may be logged
    std::vector<std::string> errors;
    for (const auto& e : b.errors()) if (!e.contains("status of 400")) errors.push_back(e);
    report(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(test_projects_page_1280) { projects_page(1280); }
TEST(test_projects_page_390) { projects_page(390); }
TEST(test_memory_settings_1280) { memory_settings(1280); }
TEST(test_memory_settings_390) { memory_settings(390); }

// ---------------------------------------------------------------- tests/ui/test_ui_runs.py

namespace {
struct RunsWorld {
    std::uint16_t po = free_port();
    FakeBackend ollama{"ollama", po};
    Server srv{make_data("runs-ui", J(R"({"default_model": "ollama::fake-native", "disabled_tools": ["read_file"], "preload_on_open": false})"),
                         fake_provider_config(po, 0)),
               {}, {"ASTRALA_RUNS_MIN_INTERVAL=60"}};
    bool started = srv.start();
};
RunsWorld& runs_world() {
    static RunsWorld w;
    return w;
}

void runs_page_flow(int width, std::string_view scheme) {
    RunsWorld& w = runs_world();
    REQUIRE(w.started);
    const Server& s = w.srv;
    const std::string rid = post(s, "/api/runs", Json::object({{"prompt", std::format("Write the file {}", width)}}))["id"].str();
    REQUIRE(!rid.empty());
    CHECK(wait_for([&] { return get(s, "/api/runs/" + rid)["status"].str() == "waiting"; }, 20s));
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 860, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(s.base() + "/?nosplash#/runs"));
    REQUIRE(b.wait_visible("#page-runs:not([hidden]) .run-row"));
    CHECK(b.inner_text(std::format(".run-row[data-id='{}']", rid)).contains("Needs approval"));
    // approvals inbox
    CHECK(b.click(".tab", "Approvals"));
    const std::string card = std::format(".approval[data-run='{}']", rid);
    CHECK(b.wait_visible(card));
    CHECK(b.inner_text(card).contains("write_file"));
    CHECK(b.click_role("button", "Allow once", false, card));
    CHECK(wait_for([&] { return get(s, "/api/runs/" + rid)["status"].str() == "done"; }, 20s));
    // transcript
    REQUIRE(b.goto_url(s.base() + "/?nosplash#/runs/" + rid));
    CHECK(b.wait_visible(".run-head .run-st[data-st='done']", 10s));
    CHECK(b.wait_visible(".run-log details.tool"));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Continue in chat", false, ".run-head"); }, 1));
    // new run from the dialog (tools off)
    REQUIRE(b.goto_url(s.base() + "/?nosplash#/runs"));
    const std::string title = std::format("Hello from the dialog {}", width);
    CHECK(b.click_role("button", "New run"));
    CHECK(b.fill(".dialog textarea[aria-label=Prompt]", title));
    CHECK(b.click(".dialog .tools-switch"));
    CHECK(b.click_role("button", "Start", false, ".dialog"));
    CHECK(b.wait_visible(".run-head .run-st[data-st='done']", 15s));
    CHECK(b.inner_text(".run-prompt").contains(title));
    std::string spec_id;
    for (const auto& r : get(s, "/api/runs")["runs"].items()) if (r["title"].str() == title) spec_id = r["id"].str();
    CHECK(!spec_id.empty() && get(s, "/api/runs/" + spec_id).at_path({"spec", "tools_enabled"}) == Json(false));
    // schedule from the dialog
    REQUIRE(b.goto_url(s.base() + "/?nosplash#/runs"));
    CHECK(b.click_role("button", "Schedule"));
    CHECK(b.fill(".dialog input[aria-label=Name]", std::format("Digest {}", width)));
    CHECK(b.fill(".dialog textarea[aria-label=Prompt]", "Summarise the news"));
    CHECK(b.fill(".dialog input[aria-label=Schedule]", "weekdays 07:45"));
    CHECK(b.tag(".sched-preview", "Weekdays at 07:45", "preview"));
    CHECK(b.click_role("button", "Save", false, ".dialog"));
    if (!b.tag(".sched-row", std::format("Digest {}", width), "sched-row")) {
        std::fputs(std::format("  dialog: {}\n  toasts: {}\n", b.inner_text(".dialog"), b.inner_text(".snackbar")).c_str(), stderr);
        CHECK(false);
    }
    bool listed = false;
    for (const auto& x : get(s, "/api/runs/schedules")["schedules"].items()) listed = listed || x["name"].str() == std::format("Digest {}", width);
    CHECK(listed);
    // batch result table
    const std::string bid = post(s, "/api/runs/batch", J(R"({"template": "Say {{w}}", "tools": false,
                                                            "inputs": {"format": "csv", "text": "w\nfirst\nsecond\n"}})"))["batch_id"].str();
    REQUIRE(b.goto_url(s.base() + "/?nosplash#/runs/batch/" + bid));
    CHECK(b.wait_visible(".run-table tbody tr:nth-child(2)"));
    CHECK(b.wait_js("document.querySelectorAll('.run-table .run-st[data-st=done]').length === 2", 20s));
    // static/locales/*.json belongs to another package (i18n.js fetches it): not ours, as in Python
    std::vector<std::string> errors;
    for (const auto& e : b.errors()) if (!e.contains("/static/locales/") && !e.starts_with("Failed to load resource: the server responded with a status of 404")) errors.push_back(e);
    report(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(test_runs_page_flow_1280_light) { runs_page_flow(1280, "light"); }
TEST(test_runs_page_flow_390_dark) { runs_page_flow(390, "dark"); }

// ---------------------------------------------------------------- tests/ui/test_ui_lanserve.py

namespace {
struct LanWorld {
    std::uint16_t po = free_port();
    FakeBackend ollama{"ollama", po};
    Server srv{make_data("lanserve-ui", Json::object({{"preload_on_open", false}}), fake_provider_config(po, 0))};
    bool started = false;
    LanWorld() {
        if (!srv.start()) return;
        const Json agent = post(srv, "/api/agents", J(R"({"name": "Desk Helper", "model": "ollama::fake-native", "tools_enabled": false})"));
        const std::string id = agent["id"].str();
        started = http(srv.port(), "POST", "/api/publish/" + id + "/publish", "{}").status == 200 &&
                  http(srv.port(), "POST", "/api/publish/" + id + "/keys", R"({"name": "page", "kind": "page"})").status == 201;
    }
    ~LanWorld() { (void)http(srv.port(), "PUT", "/api/lanserve", R"({"enabled": false})"); }
};
LanWorld& lan_world() {
    static LanWorld w;
    return w;
}

void lanserve_section(int width) {
    LanWorld& w = lan_world();
    REQUIRE(w.started);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 860, .nosplash_script = false}));
    REQUIRE(b.goto_url(w.srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('lanserve'))");
    REQUIRE(b.wait_visible(".lan-settings .lan-warn"));
    CHECK(b.inner_text(".lan-settings .lan-warn").contains("Unencrypted"));
    CHECK(b.tag(".lan-settings .lan-agent", "Desk Helper", "lan-agent"));
    const std::uint16_t lport = free_port();
    CHECK(b.fill(".lan-settings input[aria-label=Port]", std::to_string(lport)));
    CHECK(b.select_option(".lan-settings select[aria-label=Interface]", "127.0.0.1"));
    CHECK(b.click(".lan-settings label.list-item", "Serve published agents"));
    const std::string url = std::format("http://127.0.0.1:{}", lport);
    CHECK(b.tag(".lan-settings .lan-urls code", url, "lan-url"));
    CHECK(b.tag(".lan-settings .lan-link code", url + "/a/desk-helper", "lan-link"));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Copy hosted page link", false, ".lan-settings"); }, 1));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Copy OpenAI base URL", false, ".lan-settings"); }, 1));
    {   // the hosted page opens through the LAN listener (another browser, as a device on the network would)
        Browser other;
        REQUIRE(other.ok());
        REQUIRE(other.new_page({.nosplash_script = false}));
        CHECK(other.goto_url(url + "/a/desk-helper"));
        CHECK(other.wait_text("Desk Helper"));
        for (const auto& e : other.errors()) if (!e.starts_with("pageerror: ")) { std::fputs(("  hosted: " + e + "\n").c_str(), stderr); CHECK(false); }
    }
    // off again: the port closes
    CHECK(b.click(".lan-settings label.list-item", "Serve published agents"));
    CHECK(b.wait_detached(".lan-settings .lan-urls", 15s));
    CHECK(wait_for([&] { return port_closed(lport); }, 10s));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(test_lanserve_section_switches_the_listener_1280) { lanserve_section(1280); }
TEST(test_lanserve_section_switches_the_listener_390) { lanserve_section(390); }

// ---------------------------------------------------------------- tests/ui/test_ui_knowledgex.py

namespace {
struct KbxWorld {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    Server srv{make_data("knowledgex-ui", J(R"({"default_model": "ollama::fake-native", "tools_enabled": false, "preload_on_open": false})"),
                         fake_provider_config(po, pl))};
    std::string aid, kb, chunk;
    bool started = false;
    KbxWorld() {
        if (!srv.start()) return;
        const Json a = post(srv, "/api/agents", J(R"({"name": "Librarian", "knowledge": [{"name": "Manual", "retrieval": "bm25", "rerank": "fallback"}]})"));
        aid = a["id"].str();
        kb = a["knowledge"][0]["id"].str();
        bool ok = true;
        for (const auto& [title, text] : {std::pair{"boiler.md", "# Boiler\n\nThe boiler pressure should stay near 1.5 bar. Bleed the radiators in autumn."},
                                          std::pair{"garden.md", "# Garden\n\nWater the tomatoes every morning. The boiler room key hangs by the shed."}})
            ok = ok && http(srv.port(), "POST", "/api/kb/" + kb + "/sources",
                            Json::object({{"agent_id", aid}, {"kind", "text"}, {"title", title}, {"ref", text}}).dump()).status == 200;
        (void)post(srv, "/api/kb/" + kb + "/index", Json::object({{"agent_id", aid}}));
        (void)wait_for([&] { return get(srv, "/api/kb/" + kb).at_path({"job", "state"}).str() == "done"; }, 30s);
        chunk = post(srv, "/api/kbx/" + kb + "/query", Json::object({{"agent_id", aid}, {"q", "boiler pressure"}}))["results"][0]["chunk_id"].dump();
        if (chunk == "null") chunk.clear();
        if (chunk.size() > 1 && chunk.front() == '"') chunk = chunk.substr(1, chunk.size() - 2);
        started = ok && !chunk.empty();
        if (!started) std::fputs(std::format("  knowledgex setup: agent {} kb {} sources {} chunk '{}' kb state {}\n", aid, kb, ok, chunk,
                                             http(srv.port(), "POST", "/api/kbx/" + kb + "/query", Json::object({{"agent_id", aid}, {"q", "boiler pressure"}}).dump()).body.substr(0, 600)).c_str(), stderr);
    }
};
KbxWorld& kbx_world() {
    static KbxWorld w;
    return w;
}

void knowledgex_tab(int width, std::string_view scheme) {
    KbxWorld& w = kbx_world();
    REQUIRE(w.started);
    const std::string base = w.srv.base();
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 900, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(std::format("{}/?nosplash#/agents/{}/knowledgex", base, w.aid)));
    REQUIRE(b.wait_visible(".kbx", 10s));
    for (const auto title : {"Retrieval pipeline", "Test retrieval", "Sources", "Crawl a website", "Retrieval test set"}) {
        const int n = b.count_role("heading", title, true);
        if (n != 1) std::fputs(std::format("  heading {}: {}\n", title, n).c_str(), stderr);
        CHECK(n == 1);
    }
    // test panel: before / after with the built-in reranker
    CHECK(b.fill_label("Test question", "boiler pressure"));
    CHECK(b.click_role("button", "Search"));
    CHECK(b.wait_text("After reranking"));
    CHECK(b.count(".kbx-hit") >= 2 && b.count_text("body", "reranked: fallback") == 1);
    // chunk editor: edit and save (re-embed path), then the change is searchable
    CHECK(b.tag(".kbx-src", "boiler.md", "src-boiler"));
    CHECK(b.click_role("button", "Chunks", false, "[data-uitest=src-boiler]"));
    CHECK(b.fill(".kbx-chunk textarea", "The boiler pressure should stay near 1.2 bar. Edited by the UI test."));
    CHECK(b.click_role("button", "Save & re-embed", false, ".kbx-chunk"));
    CHECK(b.wait_js("[...document.querySelectorAll('.kbx-chunk')].some((e) => e.innerText.includes('edited'))"));
    b.press("Escape");
    b.wait_ms(300);
    // test set: one question, run, a recall row appears
    CHECK(b.fill_label("Question", "boiler pressure bar", true));
    CHECK(b.fill_label("Expected sources", "boiler.md"));
    CHECK(b.click_role("button", "Run with these settings"));
    const bool row = b.wait_js("[...document.querySelectorAll('.kbx-runs td')].some((e) => e.innerText.includes('100%'))", 10s);
    if (!row) std::fputs(("  " + b.inner_text("body").substr(0, 1500) + "\n").c_str(), stderr);
    CHECK(row);
    // citation deep link opens the cited chunk with its context
    REQUIRE(b.goto_url(std::format("{}/?nosplash#/agents/{}/knowledgex/{}/{}", base, w.aid, w.kb, w.chunk)));
    b.reload();
    CHECK(b.wait_visible("mark.kbx-cited", 10s));
    CHECK(b.inner_text("mark.kbx-cited").contains("Edited by the UI test"));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(test_knowledgex_tab_1280_light) { knowledgex_tab(1280, "light"); }
TEST(test_knowledgex_tab_390_dark) { knowledgex_tab(390, "dark"); }

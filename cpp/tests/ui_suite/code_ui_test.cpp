// Port of tests/ui/test_ui_code.py (Playwright) onto the C++ CDP kit (uikit.hpp): the Code page with the fake
// Ollama / LM Studio: #/chat redirects to #/code and no "Chat" item is left; the folder picker sets the task's folder,
// the environment bar shows its git branch and the next run's request carries that cwd; changing the folder mid-task
// asks first and leaves a note; a new task starts in the last folder; tasks are grouped by folder; the side panel
// tabs. embedAgentChat mounts the chat UI into a host element fixed to one agent and releaseAgentChat gives it back.
// In server mode an ordinary user has no Code item, lands on Agents, gets 403 from /api/codeenv/* and talks to an
// agent shared with them through embedAgentChat.
// Deliberate differences: the /api/chat request bodies are recorded by a fetch wrapper installed before the page's
// scripts (Playwright page.on("request")); the server-mode accounts are the admin (--create-admin), one builder and
// one user (helpers.ServerMode also makes users the test never uses), and the browser signs in through the login
// form instead of copying httpx cookies; the work folders live in the suite's scratch folder.
#ifdef UI_HAVE_KIT
#include "ui2_support.hpp"

using namespace ui2;

namespace {

constexpr std::string_view REPLY = "Hello from fake-native on ollama";
constexpr std::string_view kPassword = "correct horse battery staple 9";

constexpr std::string_view RECORD_BODIES =
    "(() => { window.__bodies = []; const f = window.fetch.bind(window);"
    " window.fetch = (u, o) => { try { const url = typeof u === 'string' ? u : (u && u.url) || '';"
    " if (o && o.method === 'POST' && url.split('?')[0].endsWith('/api/chat')) window.__bodies.push(JSON.parse(o.body || '{}')); } catch (e) {}"
    " return f(u, o); }; })();";

struct Work {
    fs::path w;
    bool ok = false;
    Work() {
        w = fs::weakly_canonical(scratch_root() / "codetab-ui-work");
        std::error_code ec;
        fs::remove_all(w, ec);
        for (auto d : {"alpha", "beta", "gamma"}) fs::create_directories(w / d, ec);
        const std::vector<std::string> env{"PATH=/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin", "HOME=" + w.string(), "GIT_CONFIG_NOSYSTEM=1"};
        ok = run({"/usr/bin/git", "-C", (w / "alpha").string(), "init", "-q", "-b", "feature-x"}, nullptr, env) == 0;
        write_text(w / "alpha" / "main.py", "print(1)\n");
    }
};

struct CodeWorld {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    Work work;
    Local l{"codetab-ui", fake_settings(), fake_provider_config(po, pl)};
    bool ok = work.ok && l.start();
};

CodeWorld& world() {
    static CodeWorld w;
    return w;
}

Json last_body(Browser& b) { return b.eval("window.__bodies[window.__bodies.length - 1] || null"); }

void open_page(Browser& b, const std::string& url, int width = 1280, int height = 860, std::string_view scheme = "light") {
    REQUIRE(b.new_page({.width = width, .height = height, .scheme = std::string(scheme)}));
    (void)b.command("Page.addScriptToEvaluateOnNewDocument", Json::object({{"source", RECORD_BODIES}}));
    REQUIRE(b.goto_url(url));
}

void send(Browser& b, std::string_view text, std::string_view scope = "#page-chat", int n_replies = 1) {
    const std::string box = std::string(scope) + " textarea#composer-input";
    CHECK(b.fill(box, text));
    b.press("Enter");
    CHECK(b.wait_js(std::format("[...document.querySelectorAll('body *')].filter((e) => [...e.childNodes].some((n) => n.nodeType === 3"
                                " && n.textContent.includes({}))).length >= {}", js(REPLY), n_replies), 20s));
    CHECK(b.wait_js(std::format("!!document.querySelector({})", js(std::string(scope) + " .chat-root:not(.streaming)")), 20s));
}

std::string crumb_js(std::string_view name) {
    return std::format("[...document.querySelectorAll('.ce-dialog .ce-crumb')].some((e) => e.innerText.trim() === {})", js(name));
}

void pick(Browser& b, const fs::path& folder, std::string_view enter = {}) {
    CHECK(b.fill(".ce-dialog .ce-path", folder.string()));
    b.press("Enter");
    if (!b.wait_js(crumb_js(folder.filename().string()), 8s)) {
        std::fputs(std::format("  picker: {}\n", b.inner_text(".ce-dialog")).c_str(), stderr);
        CHECK(false);
    }
    if (!enter.empty()) {
        CHECK(b.fill(".ce-dialog .ce-filter", enter.substr(0, 3)));
        b.wait_ms(200);
        CHECK(uikit::count_is([&] { return b.count(".ce-dialog .ce-item[data-name]"); }, 1));
        CHECK(b.click(std::format(".ce-dialog .ce-item[data-name='{}']", enter)));
        CHECK(b.wait_js(crumb_js(enter), 8s));
    }
    CHECK(b.click("#ce-use"));
    CHECK(b.wait_detached(".ce-dialog", 8s));
}

void folder_picker_and_cwd(int width, std::string_view scheme) {
    CodeWorld& cw = world();
    REQUIRE(cw.ok);
    const fs::path& work = cw.work.w;
    Browser b;
    REQUIRE(b.ok());
    open_page(b, cw.l.srv.base() + "/?nosplash#/chat", width, 860, scheme);
    REQUIRE(b.wait_visible("#page-chat:not([hidden]) .chat-layout", 15s));
    CHECK(b.url().ends_with("#/code"));   // #/chat redirects
    CHECK(!b.inner_text("#rail").contains("Chat"));
    CHECK_EQ(jstr(b.eval("document.querySelector('.rail-item[data-page=\"chat\"]')?.getAttribute('href')")), std::string("#/code"));
    CHECK_EQ(b.inner_text(".rail-item[data-page=\"chat\"] .lbl"), std::string("Code"));
    if (width > 700) {
        CHECK(!b.visible(".agent-chip"));   // no agent picker on the Code page
        CHECK(b.visible("#code-workbench"));
    }
    // a fresh account has no last folder: the empty state asks for one
    CHECK(b.click("#code-pick-folder, #code-change-folder"));
    REQUIRE(b.wait_visible(".ce-dialog"));
    pick(b, work, "alpha");
    CHECK(b.inner_text("#ce-folder").contains("alpha"));
    CHECK(jstr(b.eval("document.querySelector('#ce-folder')?.getAttribute('title')")).contains((work / "alpha").string()));
    CHECK(wait_has_text(b, ".ce-git:not([hidden])", "feature-x", 8s));
    CHECK(uikit::count_is([&] { return b.count(".ce-bar .mode-seg"); }, 1));   // the permission mode sits in the environment bar
    send(b, "list the files");
    CHECK_EQ(last_body(b)["cwd"].str(), (work / "alpha").string());
    // change the folder mid-task: confirmation, then a visible note, and the next run uses it
    CHECK(b.click("#ce-folder"));
    REQUIRE(b.wait_visible(".ce-dialog"));
    pick(b, work / "beta");
    CHECK(b.click_js(std::format("{}", "[...document.querySelectorAll('button')].filter((e) => e.getClientRects().length && e.innerText.includes('Change folder')).pop()")));
    CHECK(wait_text_ci(b, "Working folder changed", 8s));
    send(b, "and now?", "#page-chat", 2);
    CHECK_EQ(last_body(b)["cwd"].str(), (work / "beta").string());
    // a new task starts in the last folder used
    if (width > 900) CHECK(b.click("#code-new"));
    else b.press("Meta+Shift+O");
    b.wait_ms(300);
    CHECK(b.inner_text("#ce-folder").contains("beta"));
    // tasks are grouped by folder in the list
    b.reload();
    REQUIRE(b.wait_visible("#page-chat:not([hidden]) .chat-layout", 15s));
    CHECK(b.wait_js("!!document.querySelector('.side-group.code-folder')", 8s));
    const Json groups = b.eval("[...document.querySelectorAll('.side-group.code-folder')].map((e) => e.innerText)");
    bool beta = false;
    for (const auto& g : groups.items()) beta = beta || g.str().contains("beta");
    if (!beta) std::fputs(std::format("  groups: {}\n", groups.dump()).c_str(), stderr);
    CHECK(beta);
    // side panel tabs
    if (width > 700) {
        CHECK(b.click("#toggle-insp"));
        b.wait_ms(200);
        const std::string tabs = jstr(b.eval("[...document.querySelectorAll('.insp-tab')].map((e) => e.innerText).join('|')"));
        CHECK(tabs.contains("Changes") && tabs.contains("Todos") && tabs.contains("Context"));
        CHECK(b.click(".insp-tab[data-tab='todos']"));
        CHECK(b.click(".insp-tab[data-tab='changes']"));
    }
    (void)b.screenshot(shot(std::format("code-{}-{}.png", width, scheme)));
    // The picker first browses "" (the home folder). The kit puts HOME inside the data folder, which codeenv protects
    // (403); when the typed path is slower than that request the browser logs it. Not part of what is tested here.
    std::vector<std::string> errors;
    for (const auto& e : b.errors())
        if (!(e.contains("status of 403") && e.contains("/api/codeenv/browse?path=&"))) errors.push_back(e);
    CHECK(report(errors));
}

constexpr std::string_view EMBED =
    "(async () => {{ const host = document.createElement('div'); host.id = 'test-host';"
    " host.style.cssText = {}; document.body.append(host);"
    " const core = await import('/static/js/core.js'); window.__runs = [];"
    " core.on('run-start', (d) => window.__runs.push(['start', d.agentId]));"
    " core.on('run-event', (d) => {{ if (d.ev && d.ev.type === 'text') window.__runs.push(['text', d.agentId]); }});"
    " core.on('run-end', (d) => window.__runs.push(['end', d.agentId]));"
    " const m = await import('/static/js/pages/chat.js'); await m.embedAgentChat(host, {{ agentId: {} }}); return true; }})()";

}   // namespace

TEST(ui_code_test_code_page_folder_picker_and_cwd_1280_light) { folder_picker_and_cwd(1280, "light"); }
TEST(ui_code_test_code_page_folder_picker_and_cwd_390_dark) { folder_picker_and_cwd(390, "dark"); }

TEST(ui_code_test_embed_agent_chat_and_release) {
    CodeWorld& cw = world();
    REQUIRE(cw.ok);
    const Json agent = http(cw.l.srv.port(), "POST", "/api/agents",
                            Json::object({{"name", "Helper Bot"}, {"description", "Says hello"}, {"tools", Json::array()}}).dump()).json();
    const std::string aid = agent["id"].str();
    Browser b;
    REQUIRE(b.ok());
    open_page(b, cw.l.srv.base() + "/?nosplash#/code");
    REQUIRE(b.wait_visible("#page-chat:not([hidden]) .chat-layout", 15s));
    CHECK(b.eval(std::format(EMBED, js("position:fixed;inset:0 0 0 80px;z-index:50;display:flex;background:var(--surface)"), js(aid))).truthy());
    REQUIRE(b.wait_visible("#test-host textarea#composer-input", 8s));
    CHECK(uikit::count_is([&] { return b.count("#page-chat .chat-layout"); }, 0));   // one instance, moved
    CHECK(b.inner_text("#test-host .agent-chip").contains("Helper Bot"));
    CHECK(b.inner_text("#test-host").contains("Conversations with Helper Bot"));
    CHECK(!b.visible("#test-host #ce-folder"));   // no host tools: no folder chip
    send(b, "hi agent", "#test-host");
    const Json runs = b.eval("window.__runs");
    const Json start = Json(Json::Array{Json("start"), Json(aid)}), end = Json(Json::Array{Json("end"), Json(aid)}),
               text = Json(Json::Array{Json("text"), Json(aid)});
    bool has_end = false, has_text = false;
    for (const auto& r : runs.items()) {
        has_end = has_end || r == end;
        has_text = has_text || r == text;
    }
    if (!(runs.size() > 0 && runs[0] == start && has_end && has_text)) std::fputs(std::format("  runs: {}\n", runs.dump()).c_str(), stderr);
    CHECK(runs.size() > 0 && runs[0] == start && has_end && has_text);
    CHECK_EQ(last_body(b)["agent_id"].str(), aid);
    b.wait_ms(500);
    CHECK_EQ(http(cw.l.srv.port(), "GET", "/api/chatlist?agent_id=" + aid).json()["chats"].size(), std::size_t{1});
    // release: the Code page gets the UI back and still works; the agent's conversation is not a Code task
    (void)b.eval("(async () => { (await import('/static/js/pages/chat.js')).releaseAgentChat(); location.hash = '#/code'; return true; })()");
    REQUIRE(b.wait_visible("#page-chat:not([hidden]) .chat-layout", 8s));
    CHECK(uikit::count_is([&] { return b.count("#test-host .chat-layout"); }, 0));
    b.wait_ms(400);
    CHECK(!b.inner_text("#page-chat .side-list").contains("Helper Bot"));
    send(b, "back in code");
    const Json who = last_body(b)["agent_id"];
    CHECK(who.is_null() || who == Json("default"));
    CHECK(report(b.errors()));
}

TEST(ui_code_test_server_mode_user_has_no_code_and_talks_to_shared_agent) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    const fs::path engines = engines_dir("codetab-ui-sm");
    const fs::path data = make_data("codetab-ui-sm", Json::object({{"tools_enabled", false}, {"preload_on_open", false}}), fake_provider_config(po, pl));
    const std::uint16_t port = free_port();
    const fs::path toml = data / "astrala.toml";
    write_text(toml, std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n", port));
    auto env = base_env(data);
    env.push_back(std::format("ASTRALA_ADMIN_PASSWORD={}", kPassword));
    env.push_back("ASTRALA_ENGINES_DIR=" + engines.string());
    std::string out;
    REQUIRE(run_server_once({"--config", toml.string(), "--create-admin", "admin@example.com"}, env, out) == 0);
    Server srv(data, {"--config", toml.string()}, engines_env(engines), port);
    REQUIRE(srv.start());
    Client admin(srv.port());
    REQUIRE(admin.post("/auth/login", Json::object({{"email", "admin@example.com"}, {"password", kPassword}})).status == 200);
    const std::string csrf = admin.get("/api/me").json()["csrf"].str();
    for (const auto& [email, role] : {std::pair{"builder@example.com", "builder"}, std::pair{"user@example.com", "user"}}) {
        const Reply r = admin.post("/api/admin/users", Json::object({{"email", email}, {"password", kPassword}, {"role", role}}), "X-CSRF-Token: " + csrf + "\r\n");
        CHECK(r.status == 200 || r.status == 201);
    }
    Client builder(srv.port()), user_a(srv.port());
    REQUIRE(builder.post("/auth/login", Json::object({{"email", "builder@example.com"}, {"password", kPassword}})).status == 200);
    REQUIRE(user_a.post("/auth/login", Json::object({{"email", "user@example.com"}, {"password", kPassword}})).status == 200);
    const std::string bcsrf = builder.get("/api/me").json()["csrf"].str();
    const Json agent = builder.post("/api/agents", Json::object({{"name", "Shared One"}, {"tools", Json::array()}, {"visibility", "org"}}),
                                    "X-CSRF-Token: " + bcsrf + "\r\n").json();
    const std::string aid = agent["id"].str();
    REQUIRE(!aid.empty());
    bool shared = false;
    for (const auto& a : user_a.get("/api/agents").json()["agents"].items()) shared = shared || a["id"].str() == aid;
    CHECK(shared);

    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 390, .height = 844, .scheme = "dark", .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash"));
    REQUIRE(b.wait_js("location.href.includes('/login')", 15s));
    CHECK(b.fill("input[name=email]", "user@example.com"));
    CHECK(b.fill("input[name=password]", kPassword));
    CHECK(b.click("form button[type=submit], form input[type=submit]"));
    REQUIRE(b.wait_visible("#app", 10s));
    b.wait_ms(500);
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/code"));
    REQUIRE(b.wait_visible("#app", 10s));
    b.wait_ms(1200);
    CHECK(b.url().ends_with("#/agents"));
    CHECK(!b.visible(".rail-item[data-page=\"chat\"]"));
    const std::string rail = b.inner_text("#rail");
    bool code_word = false;
    for (std::size_t p = 0; (p = rail.find("Code", p)) != std::string::npos; p += 4) {
        const bool left = p == 0 || std::isspace(static_cast<unsigned char>(rail[p - 1]));
        const bool right = p + 4 >= rail.size() || std::isspace(static_cast<unsigned char>(rail[p + 4]));
        code_word = code_word || (left && right);
    }
    CHECK(!code_word);
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat/whatever"));
    b.wait_ms(1200);
    CHECK(b.url().contains("#/agents"));
    CHECK_EQ(b.eval("fetch('/api/codeenv/recent').then(r => r.status)").int_or(0), 403);
    b.wait_ms(300);
    b.clear_errors();   // the two deliberate refusals above (unknown chat id: 404, codeenv: 403) log resource errors
    CHECK(b.eval(std::format("(async () => {{ const host = document.createElement('div'); host.id = 'test-host';"
                             " host.style.cssText = 'position:fixed;inset:0;z-index:50;display:flex;background:var(--surface)'; document.body.append(host);"
                             " await (await import('/static/js/pages/chat.js')).embedAgentChat(host, {{ agentId: {} }}); return true; }})()", js(aid))).truthy());
    REQUIRE(b.wait_visible("#test-host textarea#composer-input", 8s));
    CHECK(b.fill("#test-host textarea#composer-input", "hello shared agent"));
    b.press("Enter");
    CHECK(b.wait_js(std::format("(document.querySelector('#test-host')?.innerText || '').includes({})", js(REPLY)), 20s));
    CHECK(!b.visible("#test-host #ce-folder"));
    (void)b.screenshot(shot("code-user-embed-390-dark.png"));
    CHECK(report(b.errors()));
}
#endif

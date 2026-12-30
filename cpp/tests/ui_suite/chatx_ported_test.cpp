// Port of tests/ui/test_ui_chatx.py (Playwright) onto the C++ CDP kit: the compare page with the two fake models incl.
// council, votes and a saved run; the prompt library dialog with variables; the preview canvas on a host page with the
// sandbox checks (a previewed page cannot fetch, read cookies, storage or the parent DOM); SVG, Mermaid and LaTeX
// render; variablesOf / fillVariables of static/js/prompts.js.
//
// Host page: Python served chatx_host.html (now cpp/tests/ui_suite/fixtures/) at /__chatx_host on the Astrala origin through page.route with its
// own CSP. uikit's DevTools client does not deliver Fetch.requestPaused events, so this port opens an Astrala page
// that has no app script (/static/offline.html, served with the server's static CSP: script-src 'self', frames fall
// back to default-src 'self') and replaces its document with chatx_host.html's markup (document.write keeps the origin
// and the CSP); HOST_JS then runs through DevTools evaluation with dynamic imports of the same modules. The previewed
// frame (sandboxed, opaque origin) is read through an isolated world in that frame (Page.createIsolatedWorld).
#include <algorithm>
#include <cstdlib>
#include <optional>
#include <regex>

#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;

namespace {

// tests/ui/test_ui_chatx.py HOST_JS, with its static imports turned into dynamic ones.
constexpr std::string_view kHostJs = R"JS((async () => {
const { md } = await import('/static/js/md.js');
const { enhance } = await import('/static/js/canvas.js');
const { openPromptLibrary } = await import('/static/js/prompts.js');
const msgs = document.getElementById('msgs');
enhance(msgs);
const PROBE = `<!doctype html><html><body><pre id="r">running</pre><script>
const out = [];
const t = (name, fn) => { try { const v = fn(); out.push(name + ': ' + (v === undefined || v === '' ? 'empty' : 'GOT ' + String(v).slice(0, 40))); } catch (e) { out.push(name + ': blocked'); } };
t('cookie', () => document.cookie);
t('parent', () => parent.document.title);
t('storage', () => localStorage.getItem('x'));
t('top', () => top.location.href);
fetch('/api/settings').then((r) => 'GOT ' + r.status, () => 'blocked').then((f) => { out.push('fetch: ' + f); document.getElementById('r').textContent = out.join('\\n'); });
</` + `script></body></html>`;
const blocks = [
  ['html', PROBE],
  ['svg', '<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120"><circle id="c" cx="60" cy="60" r="50" fill="tomato"/></svg>'],
  ['mermaid', 'graph TD\n  A[Start] --> B{Choice}\n  B --> C[Done]'],
  ['latex', '$$\\int_0^1 x^2\\,dx = \\frac{1}{3}$$'],
  ['python', 'print("not previewable")'],
];
let n = 0;
function addBlock() {
  n = Math.min(n + 1, blocks.length);
  msgs.innerHTML = md(blocks.slice(0, n).map(([l, c]) => '```' + l + '\n' + c + '\n```').join('\n\n'));
}
document.getElementById('add').addEventListener('click', addBlock);
document.getElementById('lib').addEventListener('click', () => openPromptLibrary({ onInsert: (t) => { document.getElementById('inserted').textContent = t; } }));
for (let i = 0; i < blocks.length; i++) addBlock();
document.body.dataset.ready = '1';
return 1;
})())JS";

// Chrome isolates sandboxed iframes in a process of their own (feature IsolateSandboxedIframes); the preview frame is
// then a separate DevTools target that uikit's single-session client cannot reach. For the canvas test only, Chrome
// is started through a two-line wrapper that turns that process split off (the sandbox itself is enforced by the
// renderer either way). Restores ASTRALA_BROWSER when done.
struct SameProcessFrames {
    std::string old;
    bool had = false;
    SameProcessFrames() {
        const char* v = std::getenv("ASTRALA_BROWSER");
        had = v != nullptr;
        old = v ? v : "";
        const std::string chrome = had ? old : "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";
        const fs::path w = scratch_root() / "chrome-same-process-frames.sh";
        fs::create_directories(scratch_root());
        std::ofstream(w) << "#!/bin/sh\nexec " << js(chrome) << " --disable-features=IsolateSandboxedIframes \"$@\"\n";
        fs::permissions(w, fs::perms::owner_all);
        ::setenv("ASTRALA_BROWSER", w.c_str(), 1);
    }
    ~SameProcessFrames() {
        if (had) ::setenv("ASTRALA_BROWSER", old.c_str(), 1);
        else ::unsetenv("ASTRALA_BROWSER");
    }
    SameProcessFrames(const SameProcessFrames&) = delete;
    SameProcessFrames& operator=(const SameProcessFrames&) = delete;
};

struct ChatxSite {
    std::unique_ptr<FakeBackend> fo, fl;
    std::unique_ptr<Server> srv;
    bool ok = false;
    ChatxSite() {
        const std::uint16_t po = free_port(), pl = free_port();
        fo = std::make_unique<FakeBackend>("ollama", po);
        fl = std::make_unique<FakeBackend>("lmstudio", pl);
        const auto data = make_data("chatx-ui", Json::object({{"default_model", kFake}, {"tools_enabled", false}, {"preload_on_open", false}}),
                                    fake_provider_config(po, pl));
        srv = std::make_unique<Server>(data, std::vector<std::string>{}, engines_env(data));
        ok = srv->start();
    }
};

ChatxSite& site() {
    static ChatxSite s;
    return s;
}

// The host page (see the file comment); true once HOST_JS has run.
bool open_host(Browser& b, int width = 1280, std::string_view scheme = "light") {
    if (!b.ok() || !b.new_page({.width = width, .height = 900, .scheme = std::string(scheme), .nosplash_script = false})) return false;
    if (!b.goto_url(site().srv->base() + "/static/offline.html")) return false;
    std::string html = slurp(fs::path(UI_REPO) / "cpp/tests/ui_suite/fixtures/chatx_host.html");
    html = std::regex_replace(html, std::regex(R"(<script type="module" src="/__chatx_host.js"></script>)"), "");
    (void)b.eval(std::format("document.open(); document.write({}); document.close(); document.cookie = 'chatx_probe=secret-cookie; path=/'; 1", js(html)));
    if (!b.wait_js("!!document.getElementById('msgs') && document.readyState === 'complete'", 10s)) return false;
    const Json r = b.eval(kHostJs);
    if (r.int_or(0) != 1) note("HOST_JS: " + r.dump());
    return r.int_or(0) == 1;
}

// Evaluate in the (sandboxed) preview frame: an isolated world of the child frame whose URL ends in /canvas/frame.
Json frame_eval(Browser& b, std::string_view expression) {
    const Json tree = b.command("Page.getFrameTree");
    std::string fid;
    std::function<void(const Json&)> walk = [&](const Json& node) {
        if (S(node.at_path({"frame", "url"})).contains("/canvas/frame")) fid = S(node.at_path({"frame", "id"}));
        for (const auto& c : node["childFrames"].items()) walk(c);
    };
    walk(tree["frameTree"]);
    if (fid.empty()) return Json();   // not committed yet: callers poll
    const Json w = b.command("Page.createIsolatedWorld", Json::object({{"frameId", fid}, {"worldName", "ui1"}}));
    if (!w["executionContextId"].is_number()) { note("world: " + w.dump()); return Json(); }
    const Json r = b.command("Runtime.evaluate", Json::object({{"expression", expression}, {"contextId", w["executionContextId"]},
                                                              {"returnByValue", true}, {"awaitPromise", true}}));
    return r.at_path({"result", "value"});
}

bool frame_wait(Browser& b, std::string_view expression, std::chrono::milliseconds timeout) {
    return wait_for([&] { return frame_eval(b, expression).truthy(); }, timeout);
}

void report_other(Browser& b) {
    // The previewed page's blocked fetch is reported by the browser as a CSP refusal; nothing else may fail.
    std::vector<std::string> other;
    for (auto& e : b.errors())
        if (!e.contains("Content Security Policy") && !e.contains("Failed to fetch") && !e.contains("net::ERR")) other.push_back(e);
    report(other);
    CHECK(other.empty());
}

void canvas_sandbox_and_renderers(int width, std::string_view scheme) {
    REQUIRE(site().ok);
    std::optional<SameProcessFrames> frames;
    frames.emplace();
    Browser b;
    frames.reset();
    REQUIRE(open_host(b, width, scheme));
    (void)b.eval("localStorage.setItem('x', 'parent-secret'); 1");
    REQUIRE(b.wait_js("!!document.querySelector(\"body[data-ready='1']\")", 10s));
    REQUIRE(b.wait_visible("[data-cx-preview]"));
    CHECK(uikit::count_is([&] { return b.count("[data-cx-preview]"); }, 4));   // html, svg, mermaid, latex; not python
    CHECK(b.click("#add"));                       // a re-render: buttons come back, never doubled
    b.wait_ms(200);
    CHECK(uikit::count_is([&] { return b.count("[data-cx-preview]"); }, 4));
    CHECK(uikit::count_is([&] { return b.count("pre.code .cx-preview-btn"); }, 4));

    auto nth = [](int i) { return std::format("document.querySelectorAll('[data-cx-preview]')[{}]", i); };
    CHECK(b.click_js(nth(0)));
    REQUIRE(b.wait_visible("iframe.cx-frame"));
    CHECK_EQ(S(b.eval("document.querySelector('iframe.cx-frame').getAttribute('sandbox')")), std::string("allow-scripts"));
    CHECK_EQ(S(b.eval("document.querySelector('iframe.cx-frame').getAttribute('src')")), std::string("/canvas/frame"));
    const bool probed = frame_wait(b, "(document.querySelector('#r') || {}).textContent?.includes('fetch:')", 10s);
    if (!probed) note("frame: " + frame_eval(b, "document.documentElement.outerHTML.slice(0, 400)").dump());
    REQUIRE(probed);
    const std::string result = S(frame_eval(b, "document.querySelector('#r').innerText"));
    for (const char* probe : {"cookie", "parent", "storage", "top", "fetch"}) {
        std::string line;
        for (std::size_t p = 0; p < result.size();) {
            const auto e = result.find('\n', p);
            const std::string l = result.substr(p, e == std::string::npos ? std::string::npos : e - p);
            if (l.starts_with(std::string(probe) + ":")) line = l;
            p = e == std::string::npos ? result.size() : e + 1;
        }
        CHECK(!line.empty());
        CHECK(!line.contains("GOT"));
        CHECK(!line.contains("secret"));
    }
    if (!result.contains("fetch: blocked")) note(result);
    CHECK(result.contains("fetch: blocked"));
    CHECK(result.contains("storage: blocked"));
    CHECK(result.contains("parent: blocked"));
    (void)b.screenshot(site().srv->data() / std::format("chatx-canvas-html-{}-{}.png", width, scheme));

    CHECK(b.click(".cx-canvas [aria-label='Close preview']"));
    CHECK(b.wait_detached(".cx-canvas", 3s));
    CHECK(b.click_js(nth(1)));
    CHECK(frame_wait(b, "!!document.querySelector('svg circle#c')", 10s));
    CHECK(b.click(".cx-canvas .seg button[data-v='code']"));
    CHECK(b.inner_text(".cx-canvas-code").contains("<circle"));
    CHECK(b.click(".cx-canvas .seg button[data-v='preview']"));

    b.press("Escape");
    CHECK(b.wait_detached(".cx-canvas", 3s));
    CHECK(b.click_js(nth(2)));
    CHECK(frame_wait(b, "!!document.querySelector(\"body[data-rendered='mermaid'] #out svg\")", 20s));
    CHECK(S(frame_eval(b, "document.querySelector('#out').innerText")).contains("Start"));
    (void)b.screenshot(site().srv->data() / std::format("chatx-canvas-mermaid-{}-{}.png", width, scheme));

    b.press("Escape");
    CHECK(b.wait_detached(".cx-canvas", 3s));
    CHECK(b.click_js(nth(3)));
    CHECK(frame_wait(b, "!!document.querySelector(\"body[data-rendered='latex'] .katex\")", 10s));
    CHECK_EQ(frame_eval(b, "document.querySelectorAll('.katex-error').length").int_or(-1), 0);
    (void)b.screenshot(site().srv->data() / std::format("chatx-canvas-latex-{}-{}.png", width, scheme));
    b.press("Escape");
    CHECK(b.wait_detached(".cx-canvas", 3s));
    report_other(b);
}

void compare_and_council(int width, std::string_view scheme) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = width, .height = 900, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(site().srv->base() + "/?nosplash#/compare"));
    REQUIRE(b.wait_visible("#page-compare:not([hidden])"));
    CHECK(b.click(std::format("#page-compare [data-model='{}']", kFake)));
    CHECK(b.click(std::format("#page-compare [data-model='{}']", kFakeTags)));
    if (!b.eval("document.querySelector('#page-compare .cx-council input').checked").bool_or(false)) CHECK(b.click("#page-compare .cx-council input"));
    CHECK(b.eval("document.querySelector('#page-compare .cx-council input').checked").bool_or(false));
    CHECK(b.wait_visible("#page-compare .cx-chair select", 5s));
    CHECK(b.select_option("#page-compare .cx-chair select", kFakeTags));
    const std::string prompt = std::format("Say hello ({} {})", width, scheme);
    CHECK(b.fill("#page-compare textarea[aria-label='Prompt']", prompt));

    // The prompt library is reachable from this page too.
    CHECK(b.click_role("button", "Prompts", false, "#page-compare"));
    CHECK(b.wait_visible(".dialog.cx-prompts"));
    CHECK(b.click_js("[...document.querySelectorAll('.dialog.cx-prompts button')].filter((e) => (e.getAttribute('aria-label') || e.innerText || '').toLowerCase().includes('close')).at(-1)"));
    CHECK(b.wait_detached(".dialog.cx-prompts", 3s));

    CHECK(b.click_role("button", "Run", true, "#page-compare"));
    CHECK(b.wait_visible("#page-compare .cx-council-card", 60s));
    CHECK(b.wait_visible("#page-compare .cx-actions .btn.filled", 60s));   // Run is back: finished
    CHECK(uikit::count_is([&] { return b.count("#page-compare .cx-answer"); }, 2));
    const std::string a0 = S(b.eval("document.querySelectorAll('#page-compare .cx-answer')[0].innerText"));
    std::string a1 = S(b.eval("document.querySelectorAll('#page-compare .cx-answer')[1].innerText"));
    std::ranges::transform(a1, a1.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(a0.contains("Hello from fake-native"));
    CHECK(a1.contains("fake-tags"));
    CHECK(a0.contains("tok/s") || a0.contains("tokens"));
    const std::string council_body = S(b.eval("(document.querySelector('#page-compare .cx-council-card .cx-answer-body') || {}).innerText || ''"));
    CHECK(council_body.find_first_not_of(" \t\r\n") != std::string::npos);
    CHECK(!b.inner_text("#page-compare .cx-council-card").contains("Weighing"));
    (void)b.eval("document.querySelectorAll('#page-compare .cx-answer')[1].setAttribute('data-uitest', 'card-b'); 1");
    CHECK(b.click_role("button", "Best?", false, "[data-uitest=card-b]"));
    CHECK(b.wait_role("button", "Best", false, "[data-uitest=card-b]"));
    (void)b.screenshot(site().srv->data() / std::format("chatx-compare-{}-{}.png", width, scheme));

    CHECK(b.click_role("button", "Saved runs", false, "#page-compare"));
    REQUIRE(b.tag(".cx-run-main", prompt, "run"));
    const std::string run = b.inner_text("[data-uitest=run]");
    CHECK(run.contains("best: B"));
    CHECK(run.contains("council"));
    CHECK(b.click("[data-uitest=run]"));
    CHECK(b.wait_visible("#page-compare .cx-answer.best"));
    CHECK(uikit::count_is([&] { return b.count("#page-compare .cx-council-card"); }, 1));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

}   // namespace

TEST(ui_chatx__canvas_sandbox_and_renderers_1280_light) { canvas_sandbox_and_renderers(1280, "light"); }
TEST(ui_chatx__canvas_sandbox_and_renderers_390_dark) { canvas_sandbox_and_renderers(390, "dark"); }

TEST(ui_chatx__prompt_library_from_host) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_host(b));
    REQUIRE(b.wait_js("!!document.querySelector(\"body[data-ready='1']\")", 10s));
    CHECK(b.click("#lib"));
    REQUIRE(b.wait_visible(".dialog.cx-prompts"));
    b.wait_ms(300);   // the dialog fades in
    CHECK(b.click_role("button", "New", false, ".dialog.cx-prompts"));
    REQUIRE(b.wait_visible(".dialog.cx-prompt-edit"));
    CHECK(b.fill(".dialog.cx-prompt-edit input[aria-label='Title']", "Translate"));
    CHECK(b.fill(".dialog.cx-prompt-edit textarea", "Translate {{text}} into {{language|French}}."));
    CHECK(b.fill(".dialog.cx-prompt-edit input[aria-label='Tags']", "language"));
    CHECK(b.click_role("button", "Save", false, ".dialog.cx-prompt-edit"));
    REQUIRE(b.tag(".dialog.cx-prompts .cx-prompt-main", "Translate", "item"));
    CHECK(b.inner_text("[data-uitest=item]").contains("2 variables"));
    CHECK(b.click("[data-uitest=item]"));
    CHECK(b.fill(".dialog.cx-prompt-fill input[data-var='text']", "good morning"));
    CHECK(b.click_role("button", "Insert", false, ".dialog.cx-prompt-fill"));
    CHECK(b.wait_js("document.querySelector('#inserted').innerText.includes('good morning')", 5s));
    CHECK_EQ(b.inner_text("#inserted"), std::string("Translate good morning into French."));
    CHECK(uikit::count_is([&] { return b.count(".dialog.cx-prompts"); }, 0));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_chatx__compare_and_council_1280_light) { compare_and_council(1280, "light"); }
TEST(ui_chatx__compare_and_council_390_dark) { compare_and_council(390, "dark"); }

TEST(ui_chatx__prompt_variable_parsing) {
    // variablesOf / fillVariables (pure functions of static/js/prompts.js), run in the browser.
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_host(b));
    REQUIRE(b.wait_js("!!document.querySelector(\"body[data-ready='1']\")", 10s));
    const Json r = b.eval(R"JS((async () => {
      const m = await import('/static/js/prompts.js');
      const t = 'Hi {{name}}, write {{ words | 100 }} words on {{topic|}} for {{name|ignored}}. {{ bad-}} {{1x}} {{a}}{{a|late}}';
      return {
        vars: m.variablesOf(t),
        filled: m.fillVariables(t, { name: 'Ann', words: '', a: 'A' }),
        none: m.variablesOf('no {placeholders} here {{}}'),
        missing: m.fillVariables('x {{y}} z', {}),
      };
    })())JS");
    // a default given at a later occurrence counts
    const std::vector<std::pair<std::string, Json>> want{{"name", Json("ignored")}, {"words", Json("100")}, {"topic", Json("")},
                                                         {"bad-", Json()}, {"a", Json("late")}};
    const auto& vars = r["vars"].items();
    CHECK_EQ(vars.size(), want.size());
    for (std::size_t i = 0; i < std::min(vars.size(), want.size()); ++i) {
        CHECK_EQ(S(vars[i]["name"]), want[i].first);
        CHECK_EQ(vars[i]["default"].dump(), want[i].second.dump());
        CHECK_EQ(vars[i].size(), std::size_t{2});
    }
    // empty value -> default; no default -> ''; {{1x}} is not a variable
    CHECK_EQ(S(r["filled"]), std::string("Hi Ann, write 100 words on  for Ann.  {{1x}} AA"));
    CHECK(r["none"].is_array() && r["none"].size() == 0);
    CHECK_EQ(S(r["missing"]), std::string("x  z"));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

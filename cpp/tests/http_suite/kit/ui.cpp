#include "kit/ui.hpp"

#include <format>
#include <stdexcept>
#include <thread>

#include "kit/env.hpp"
#include "kit/runner.hpp"

#if defined(ASTRALA_KIT_HAVE_CDP)
#include "astrala/cdp/browser.hpp"
#endif

namespace astrala::kit::ui {

namespace {

std::string js_str(std::string_view s) { return python_json_dumps(Json(std::string(s))); }

// The selector engine, evaluated in the page: returns an array of elements for a Playwright-subset selector.
constexpr std::string_view kEngine = R"JS(((sel) => {
  const vis = (el) => { const r = el.getBoundingClientRect(); const s = getComputedStyle(el);
    return r.width > 0 && r.height > 0 && s.visibility !== 'hidden' && s.display !== 'none'; };
  const one = (roots, part) => {
    part = part.trim();
    if (part === 'visible=true') return roots.filter(vis);
    if (part === 'visible=false') return roots.filter((e) => !vis(e));
    let m = part.match(/^nth=(-?\d+)$/);
    if (m) { const i = +m[1]; const e = i < 0 ? roots[roots.length + i] : roots[i]; return e ? [e] : []; }
    if (part.startsWith('text=')) {
      let t = part.slice(5).replace(/^["']|["']$/g, '').toLowerCase();
      const out = [];
      for (const r of roots) for (const e of r.querySelectorAll('*'))
        if (e.textContent.toLowerCase().includes(t) && ![...e.children].some((c) => c.textContent.toLowerCase().includes(t))) out.push(e);
      return out;
    }
    if (part.startsWith('css=')) part = part.slice(4);
    // :has-text("x") (substring, any case) and :text-is("x") (own text, exact) filter the css before them
    const filters = [];
    const exact = [];
    part = part.replace(/:text-is\((["'])(.*?)\1\)/g, (_, q, t) => { exact.push(t); return ''; });
    part = part.replace(/:has-text\((["'])(.*?)\1\)/g, (_, q, t) => { filters.push(t.toLowerCase()); return ''; });
    const out = [];
    for (const r of roots) for (const e of r.querySelectorAll(part || '*'))
      if (filters.every((t) => (e.innerText || e.textContent || '').toLowerCase().includes(t)) &&
          exact.every((t) => [...e.childNodes].filter((n) => n.nodeType === 3).map((n) => n.textContent).join('').trim() === t) &&
          !out.includes(e)) out.push(e);
    return out;
  };
  let cur = [document];
  for (const p of sel.split('>>')) cur = one(cur, p);
  return cur;
}))JS";

}   // namespace

std::string selector_js(std::string_view selector) { return std::format("{}({})", kEngine, js_str(selector)); }

std::filesystem::path shots_dir() {
    const std::string s = getenv_str("ASTRALA_SHOTS").value_or("");
    return s.empty() ? repo_root() / ".scratch" / "shots" : std::filesystem::path(s);
}

#if defined(ASTRALA_KIT_HAVE_CDP)

struct Page::Impl {
    cdp::Browser browser;
    cdp::Session session;
    Impl(cdp::Browser b, cdp::Session s) : browser(std::move(b)), session(std::move(s)) {}
    ~Impl() {
        session.close();
        browser.close();
    }
};

namespace {
[[noreturn]] void fail_with(std::string_view what, const Error& e) { throw std::runtime_error(std::format("{}: {} {}", what, e.code, e.message)); }

Json run(cdp::Session& s, std::string_view js, std::chrono::milliseconds t = cdp::kCommandTimeout) {
    auto r = s.evaluate(js, t);
    if (!r) fail_with("page.evaluate", r.error());
    return *r;
}

// The centre of the first match, after scrolling it into view; null when there is none (or not visible).
Json centre(cdp::Session& s, std::string_view selector, bool need_visible) {
    return run(s, std::format(R"JS((() => {{ const all = {}; const el = all.find((e) => {} ); if (!el) return null;
        el.scrollIntoView({{block: 'center', inline: 'center'}}); const r = el.getBoundingClientRect();
        const x = r.left + r.width / 2, y = r.top + r.height / 2; const t = document.elementFromPoint(x, y);
        return {{x, y, w: r.width, h: r.height, hit: !!t && (t === el || el.contains(t))}}; }})())JS",
                              selector_js(selector),
                              need_visible ? "{ const r = e.getBoundingClientRect(); const st = getComputedStyle(e); return r.width > 0 && r.height > 0 && st.visibility !== 'hidden'; }" : "true"));
}
}   // namespace

Page::Page(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Page::Page(Page&&) noexcept = default;
Page& Page::operator=(Page&&) noexcept = default;
Page::~Page() = default;

Json Page::command(std::string_view method, Json params) {
    auto r = impl_->session.command(method, std::move(params));
    if (!r) fail_with(method, r.error());
    return *r;
}

void Page::go(std::string_view url, int timeout_ms) {
    auto r = impl_->session.navigate(url, cdp::WaitUntil::load, std::chrono::milliseconds(timeout_ms));
    if (!r) fail_with("page.goto", r.error());
}

void Page::wait_for(std::string_view selector, int timeout_ms, bool visible) {
    const double end = now_s() + timeout_ms / 1000.0;
    while (true) {
        if (!centre(impl_->session, selector, visible).is_null() || (!visible && count(selector) > 0)) return;
        if (now_s() > end) throw std::runtime_error(std::format("page.wait_for_selector: Timeout {}ms exceeded waiting for {}", timeout_ms, selector));
        pause(100);
    }
}

void Page::wait_hidden(std::string_view selector, int timeout_ms) {
    const double end = now_s() + timeout_ms / 1000.0;
    while (visible(selector)) {
        if (now_s() > end) throw std::runtime_error(std::format("wait_hidden: Timeout {}ms exceeded for {}", timeout_ms, selector));
        pause(100);
    }
}

void Page::click(std::string_view selector, int timeout_ms) {
    // Playwright's actionability: visible, stable (same box twice 100 ms apart) and receiving the click (the hit
    // test at its centre lands on it, not on an overlay or a dialog still animating in).
    const double end = now_s() + timeout_ms / 1000.0;
    Json c, last;
    while (true) {
        c = centre(impl_->session, selector, true);
        if (!c.is_null() && c == last && c["hit"] == Json(true)) break;
        if (now_s() > end)
            throw std::runtime_error(std::format("page.click: Timeout {}ms exceeded: {} is {}", timeout_ms, selector,
                                                 c.is_null() ? "not visible" : c["hit"] == Json(true) ? "not stable" : "covered by another element"));
        last = c;
        pause(100);
    }
    const double x = c["x"].double_or(0), y = c["y"].double_or(0);
    for (const char* type : {"mouseMoved", "mousePressed", "mouseReleased"})
        command("Input.dispatchMouseEvent", Json::object({{"type", type}, {"x", x}, {"y", y}, {"button", std::string(type) == "mouseMoved" ? "none" : "left"},
                                                          {"clickCount", std::string(type) == "mouseMoved" ? 0 : 1}}));
}

void Page::fill(std::string_view selector, std::string_view value, int timeout_ms) {
    wait_for(selector, timeout_ms, true);
    run(impl_->session, std::format(R"JS((() => {{ const el = {}[0]; el.focus();
        if ('value' in el) {{ const p = Object.getPrototypeOf(el); const d = Object.getOwnPropertyDescriptor(p, 'value');
          d && d.set ? d.set.call(el, {}) : (el.value = {}); }} else el.textContent = {};
        el.dispatchEvent(new Event('input', {{bubbles: true}})); el.dispatchEvent(new Event('change', {{bubbles: true}})); return true; }})())JS",
                                    selector_js(selector), js_str(value), js_str(value), js_str(value)));
}

void Page::press(std::string_view key) {
    auto r = impl_->session.press(key);
    if (!r) fail_with("keyboard.press", r.error());
}

void Page::type(std::string_view text) { command("Input.insertText", Json::object({{"text", std::string(text)}})); }

int Page::count(std::string_view selector) { return static_cast<int>(run(impl_->session, selector_js(selector) + ".length").int_or(0)); }

bool Page::visible(std::string_view selector) {
    return run(impl_->session, std::format("{}.some((e) => {{ const r = e.getBoundingClientRect(); const s = getComputedStyle(e); return r.width > 0 && r.height > 0 && s.visibility !== 'hidden'; }})",
                                           selector_js(selector))) == Json(true);
}

std::string Page::inner_text(std::string_view selector, int timeout_ms) {
    wait_for(selector, timeout_ms, false);
    return run(impl_->session, selector_js(selector) + "[0].innerText").str();
}

std::string Page::attr(std::string_view selector, std::string_view name, int timeout_ms) {
    wait_for(selector, timeout_ms, false);
    const Json v = run(impl_->session, std::format("{}[0].getAttribute({})", selector_js(selector), js_str(name)));
    return v.is_string() ? v.str() : std::string();
}

Json Page::eval(std::string_view js) {
    const std::string_view t = js.substr(js.find_first_not_of(" \n\t") == std::string_view::npos ? 0 : js.find_first_not_of(" \n\t"));
    if (t.starts_with("()") || t.starts_with("async ()")) return run(impl_->session, std::format("({})()", js));
    return run(impl_->session, js);
}

Json Page::eval_on(std::string_view selector, std::string_view fn, int timeout_ms) {
    wait_for(selector, timeout_ms, false);
    return run(impl_->session, std::format("({})({}[0])", fn, selector_js(selector)));
}

void Page::set_input_files(std::string_view css, const std::vector<std::filesystem::path>& files) {
    auto r = impl_->session.set_input_files(css, files);
    if (!r) fail_with("set_input_files", r.error());
}

void Page::pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string Page::url() {
    auto r = impl_->session.url();
    if (!r) fail_with("page.url", r.error());
    return *r;
}

std::string Page::content_text() {
    auto r = impl_->session.text();
    if (!r) fail_with("page.text", r.error());
    return *r;
}

std::string Page::screenshot_png(bool full) {
    auto r = impl_->session.screenshot(full);
    if (!r) fail_with("page.screenshot", r.error());
    return *r;
}

std::vector<std::string> Page::errors() const {
    std::vector<std::string> out;
    for (const auto& m : impl_->session.console_messages()) {
        if (m.level == "error" || m.level == "warning") out.push_back(std::format("console.{}: {}", m.level, m.text));
        else if (m.level == "exception") out.push_back(std::format("pageerror: {}", m.text));
    }
    for (const auto& n : impl_->session.network_requests()) {
        if (n.failed && n.url.find("/api/chat") == std::string::npos && n.url.find("/api/compact") == std::string::npos)
            out.push_back(std::format("requestfailed: {} {}", n.url, n.error));
        if (n.status >= 400 && n.url.find("/api/chats/") == std::string::npos) out.push_back(std::format("http {}: {}", n.status, n.url));
    }
    return out;
}

std::vector<std::string> Page::console_errors() const {
    std::vector<std::string> out;
    for (const auto& m : impl_->session.console_messages())
        if (m.level == "error" || m.level == "exception") out.push_back(m.text);
    return out;
}

Page browser(const BrowserOptions& o) {
    std::error_code ec;
    std::filesystem::create_directories(shots_dir(), ec);
    const bool phone = o.size == "phone";
    if (!phone && o.size != "desktop") throw std::runtime_error("ui::browser: size is desktop or phone");
    const int w = phone ? 390 : 1440, h = phone ? 844 : 900;
    cdp::LaunchOptions lo;
    lo.width = w;
    lo.height = h;
    lo.temp_root = tmp_path();
    lo.log_path = tmp_path() / "browser.log";
    auto b = cdp::Browser::launch(std::move(lo));
    if (!b) skip(std::format("no browser: {}", b.error().message));
    auto s = b->new_page();
    if (!s) fail_with("new_page", s.error());
    auto impl = std::make_unique<Page::Impl>(std::move(*b), std::move(*s));
    Page page(std::move(impl));
    page.command("Emulation.setDeviceMetricsOverride", Json::object({{"width", w}, {"height", h}, {"deviceScaleFactor", phone ? 2 : 1}, {"mobile", phone}}));
    if (phone) page.command("Emulation.setTouchEmulationEnabled", Json::object({{"enabled", true}, {"maxTouchPoints", 5}}));
    page.command("Emulation.setEmulatedMedia",
                 Json::object({{"features", Json(Json::Array{Json::object({{"name", "prefers-color-scheme"}, {"value", o.scheme}}),
                                                             Json::object({{"name", "prefers-reduced-motion"}, {"value", o.reduced_motion ? "reduce" : "no-preference"}})})}}));
    if (!o.splash)
        page.command("Page.addScriptToEvaluateOnNewDocument",
                     Json::object({{"source", "try { sessionStorage.setItem('astrala.splash', '1'); } catch (e) {}"}}));
    return page;
}

#else   // built without astrala_cdp

struct Page::Impl {};
Page::Page(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Page::Page(Page&&) noexcept = default;
Page& Page::operator=(Page&&) noexcept = default;
Page::~Page() = default;
namespace {
[[noreturn]] void none() { throw std::runtime_error("the kit was built without astrala_cdp"); }
}   // namespace
void Page::go(std::string_view, int) { none(); }
void Page::wait_for(std::string_view, int, bool) { none(); }
void Page::wait_hidden(std::string_view, int) { none(); }
void Page::click(std::string_view, int) { none(); }
void Page::fill(std::string_view, std::string_view, int) { none(); }
void Page::press(std::string_view) { none(); }
void Page::type(std::string_view) { none(); }
int Page::count(std::string_view) { none(); }
bool Page::visible(std::string_view) { none(); }
std::string Page::inner_text(std::string_view, int) { none(); }
std::string Page::attr(std::string_view, std::string_view, int) { none(); }
Json Page::eval(std::string_view) { none(); }
Json Page::eval_on(std::string_view, std::string_view, int) { none(); }
void Page::set_input_files(std::string_view, const std::vector<std::filesystem::path>&) { none(); }
void Page::pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
std::string Page::url() { none(); }
std::string Page::content_text() { none(); }
std::string Page::screenshot_png(bool) { none(); }
std::vector<std::string> Page::errors() const { return {}; }
std::vector<std::string> Page::console_errors() const { return {}; }
Json Page::command(std::string_view, Json) { none(); }
Page browser(const BrowserOptions&) { skip("the kit was built without astrala_cdp (UI tests need it)"); }

#endif

std::string shot(Page& page, std::string_view name, bool full) {
    const auto p = shots_dir() / std::format("{}.png", name);
    write_file(p, page.screenshot_png(full));
    return p.string();
}

void goto_(Page& page, std::string_view base, std::string_view hash) {
    page.go(std::format("{}/{}", base, hash));
    std::string h(hash);
    while (!h.empty() && (h.front() == '#' || h.front() == '/')) h.erase(0, 1);
    std::string name = h.substr(0, h.find('/'));
    if (name.empty() || name == "code") name = "chat";   // #/code is the Code page, internally still page-chat
    page.wait_for(std::format("#page-{}:not([hidden]):not(.page-loading) >> css=.page-inner, .chat-layout", name), 15000, false);
    page.pause(350);
}

void wait_idle(Page& page, int timeout_ms) {
    page.wait_for("#page-chat:not(.streaming)", timeout_ms, false);
    page.pause(350);
}

int wait_count(Page& page, std::string_view selector, int n, double timeout_s) {
    const double end = now_s() + timeout_s;
    while (now_s() < end) {
        const int c = page.count(selector);
        if (c >= n) return c;
        page.pause(150);
    }
    throw std::runtime_error(std::format("{}: wanted {}, have {}", selector, n, page.count(selector)));
}

}   // namespace astrala::kit::ui

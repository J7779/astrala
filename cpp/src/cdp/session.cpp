// astrala::cdp — one page: navigation, waiting, input, evaluation, reading, screenshots, emulation, uploads.
// Python reference: astrala/browser_tool.py render (page.goto wait_until domcontentloaded, wait_for_load_state
// networkidle, page.title, page.evaluate innerText, page.screenshot png viewport) and the UI tests' use of Playwright
// (tests/ui: click, fill, press, wait_for_selector, console, request lists, viewport, color scheme, set_input_files).
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#endif

#include <algorithm>
#include <cmath>
#include <format>
#include <unordered_map>

#include "astrala/base/encoding.hpp"
#include "core.hpp"

namespace astrala::cdp {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::chrono::milliseconds kPoll{100};
constexpr std::chrono::milliseconds kSetupTimeout{10'000};

std::string js_string(std::string_view s) { return Json(std::string(s)).dump(); }

std::chrono::milliseconds left(clock::time_point deadline) {
    return std::max(std::chrono::milliseconds(1),
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()));
}

const char* lifecycle_name(WaitUntil u) {
    switch (u) {
        case WaitUntil::domcontentloaded: return "DOMContentLoaded";
        case WaitUntil::load: return "load";
        case WaitUntil::networkidle: return "networkIdle";
        case WaitUntil::commit: return "commit";
    }
    return "load";
}

}   // namespace

struct Session::Impl {
    std::shared_ptr<Core> core;
    std::shared_ptr<PageState> page;
    std::string sid, target;

    Result<Json> cmd(std::string_view method, Json params, std::chrono::milliseconds timeout) {
        {
            std::lock_guard lk(core->m);
            if (page->crashed) return fail("crashed", "The page crashed.", 503);
            if (page->closed && !core->dead) return fail("closed", "The page is closed.", 503);
        }
        auto r = core->send(method, std::move(params), sid, timeout);
        if (!r) {
            std::lock_guard lk(core->m);
            if (page->crashed) return fail("crashed", "The page crashed.", 503);
        }
        return r;
    }

    // Waits until `name` was reached for `loader` (or the page/browser ended or the deadline passed).
    Status wait_lifecycle(const std::string& loader, const char* name, clock::time_point deadline,
                          std::chrono::milliseconds total, std::string_view what) {
        std::unique_lock lk(core->m);
        for (;;) {
            if (page->crashed) return fail("crashed", "The page crashed.", 503);
            if (core->dead) return fail("closed", core->reason, 503);
            if (page->closed) return fail("closed", "The page is closed.", 503);
            if (loader.empty()) return {};
            if (auto it = page->lifecycle.find(loader); it != page->lifecycle.end() && it->second.contains(name)) {
                return {};
            }
            if (clock::now() >= deadline) {
                return fail("timeout", std::format("{}: Timeout {}ms exceeded.", what, total.count()), 504);
            }
            core->cv.wait_until(lk, std::min(deadline, clock::now() + kPoll));
        }
    }

    // Polls a JavaScript predicate until it returns true.
    Status poll_js(const std::string& expr, std::chrono::milliseconds timeout, std::string_view what) {
        const auto deadline = clock::now() + timeout;
        for (;;) {
            auto r = evaluate(expr, left(deadline));
            if (!r && r.error().code != "evaluation" && r.error().code != "timeout") return std::unexpected(r.error());
            if (r && r->truthy()) return {};
            if (clock::now() >= deadline) {
                return fail("timeout", std::format("{}: Timeout {}ms exceeded.", what, timeout.count()), 504);
            }
            std::unique_lock lk(core->m);
            core->cv.wait_until(lk, std::min(deadline, clock::now() + kPoll),
                                [&] { return core->dead || page->crashed || page->closed; });
        }
    }

    Result<Json> evaluate(std::string_view expr, std::chrono::milliseconds timeout) {
        auto r = cmd("Runtime.evaluate",
                     Json::object({{"expression", std::string(expr)}, {"returnByValue", true}, {"awaitPromise", true},
                                   {"userGesture", true}}),
                     timeout);
        if (!r) {
            if (r.error().code == "timeout") core->post("Runtime.terminateExecution", Json::object(), sid);
            if (r.error().code == "cdp") return fail("evaluation", r.error().message);
            return std::unexpected(r.error());
        }
        if (const Json* ex = r->find("exceptionDetails")) {
            std::string text((*ex)["exception"]["description"].string_or((*ex)["text"].string_or("error")));
            return fail("evaluation", clip_text(text, 2000));
        }
        const Json& res = (*r)["result"];
        if (const Json* v = res.find("value")) return *v;
        return Json();
    }
};

Session::Session(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&& o) noexcept {
    if (this != &o) {
        close();
        impl_ = std::move(o.impl_);
    }
    return *this;
}
Session::~Session() { close(); }

void Session::close() noexcept {
    if (!impl_) return;
    bool was_open = false;
    {
        std::lock_guard lk(impl_->core->m);
        was_open = !impl_->page->closed;
        impl_->page->closed = true;
    }
    if (was_open) impl_->core->post("Target.closeTarget", Json::object({{"targetId", impl_->target}}), "");
    impl_.reset();
}

Result<Json> Session::command(std::string_view method, Json params, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    return impl_->cmd(method, std::move(params), timeout);
}

Status Session::navigate(std::string_view url, WaitUntil until, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    if (!navigable_url(url)) return fail("invalid", "Only http, https, data: and about:blank pages can be opened.");
    const auto deadline = clock::now() + timeout;
    auto r = impl_->cmd("Page.navigate", Json::object({{"url", std::string(url)}}), timeout);
    if (!r) {
        if (r.error().code == "timeout") {
            return fail("timeout", std::format("page.goto: Timeout {}ms exceeded.", timeout.count()), 504);
        }
        if (r.error().code == "cdp") {
            return fail("navigation", std::format("page.goto: {} at {}", r.error().message, clip_text(url, 300)));
        }
        return std::unexpected(r.error());
    }
    if (const std::string err((*r)["errorText"].string_or("")); !err.empty()) {
        return fail("navigation", std::format("page.goto: {} at {}", clip_text(err, 200), clip_text(url, 300)));
    }
    const std::string loader((*r)["loaderId"].string_or(""));
    if (until == WaitUntil::commit) return {};
    return impl_->wait_lifecycle(loader, lifecycle_name(until), deadline, timeout, "page.goto");
}

Status Session::wait_for_load_state(WaitUntil until, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    if (until == WaitUntil::commit) return {};
    std::string loader;
    {
        std::lock_guard lk(impl_->core->m);
        loader = impl_->page->current_loader;
    }
    return impl_->wait_lifecycle(loader, lifecycle_name(until), clock::now() + timeout, timeout,
                                 "page.wait_for_load_state");
}

Status Session::wait_for_selector(std::string_view css, std::chrono::milliseconds timeout, bool visible) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    const std::string expr = std::format(
        "(() => {{ const e = document.querySelector({}); if (!e) return false; if (!{}) return true; "
        "const r = e.getBoundingClientRect(); const s = getComputedStyle(e); "
        "return r.width > 0 && r.height > 0 && s.visibility !== 'hidden' && s.display !== 'none'; }})()",
        js_string(css), visible ? "true" : "false");
    return impl_->poll_js(expr, timeout, "page.wait_for_selector");
}

Status Session::wait_for_text(std::string_view text, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    const std::string expr = std::format("(() => !!document.body && document.body.innerText.includes({}))()",
                                         js_string(text));
    return impl_->poll_js(expr, timeout, "page.wait_for_text");
}

Status Session::click(std::string_view css, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    if (auto w = wait_for_selector(css, timeout, true); !w) {
        if (w.error().code != "timeout") return w;
        auto exists = impl_->evaluate(std::format("!!document.querySelector({})", js_string(css)), kCommandTimeout);
        if (exists && exists->truthy()) return fail("not_visible", std::format("The element {} is not visible.", css));
        return fail("not_found", std::format("No element matches {}.", css));
    }
    auto box = impl_->evaluate(
        std::format("(() => {{ const e = document.querySelector({}); if (!e) return null; "
                    "e.scrollIntoView({{block: 'center', inline: 'center'}}); const r = e.getBoundingClientRect(); "
                    "return {{x: r.left + r.width / 2, y: r.top + r.height / 2}}; }})()",
                    js_string(css)),
        kCommandTimeout);
    if (!box) return std::unexpected(box.error());
    if (!box->is_object()) return fail("not_found", std::format("No element matches {}.", css));
    const double x = (*box)["x"].double_or(-1), y = (*box)["y"].double_or(-1);
    if (!std::isfinite(x) || !std::isfinite(y) || x < 0 || y < 0) {
        return fail("not_visible", std::format("The element {} is not visible.", css));
    }
    for (const char* type : {"mouseMoved", "mousePressed", "mouseReleased"}) {
        Json p = Json::object({{"type", type}, {"x", x}, {"y", y}});
        if (std::string_view(type) != "mouseMoved") {
            p.set("button", "left");
            p.set("clickCount", 1);
        }
        if (auto r = impl_->cmd("Input.dispatchMouseEvent", std::move(p), kCommandTimeout); !r) {
            return std::unexpected(r.error());
        }
    }
    return {};
}

Status Session::fill(std::string_view css, std::string_view value, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    if (auto w = wait_for_selector(css, timeout, false); !w) {
        if (w.error().code == "timeout") return fail("not_found", std::format("No element matches {}.", css));
        return w;
    }
    auto prep = impl_->evaluate(
        std::format("(() => {{ const e = document.querySelector({}); const v = {}; if (!e) return 'not_found'; "
                    "if (e.tagName === 'SELECT') {{ e.value = v; e.dispatchEvent(new Event('input', {{bubbles: true}})); "
                    "e.dispatchEvent(new Event('change', {{bubbles: true}})); return 'done'; }} e.focus(); "
                    "if (e.isContentEditable) {{ document.execCommand('selectAll'); return v ? 'type' : 'clear'; }} "
                    "if (!('value' in e)) return 'invalid'; if (typeof e.select === 'function') e.select(); "
                    "if (!v) {{ e.value = ''; e.dispatchEvent(new Event('input', {{bubbles: true}})); "
                    "e.dispatchEvent(new Event('change', {{bubbles: true}})); return 'done'; }} return 'type'; }})()",
                    js_string(css), js_string(value)),
        kCommandTimeout);
    if (!prep) return std::unexpected(prep.error());
    const std::string what = prep->str();
    if (what == "done") return {};
    if (what == "not_found") return fail("not_found", std::format("No element matches {}.", css));
    if (what == "invalid") return fail("invalid", std::format("The element {} cannot be filled.", css));
    if (what == "clear") {
        auto r = impl_->cmd("Input.dispatchKeyEvent",
                            Json::object({{"type", "rawKeyDown"}, {"key", "Delete"}, {"code", "Delete"},
                                          {"windowsVirtualKeyCode", 46}}),
                            kCommandTimeout);
        if (!r) return std::unexpected(r.error());
        return {};
    }
    auto r = impl_->cmd("Input.insertText", Json::object({{"text", std::string(value)}}), kCommandTimeout);
    if (!r) return std::unexpected(r.error());
    (void)impl_->evaluate("document.activeElement && document.activeElement.dispatchEvent("
                          "new Event('change', {bubbles: true}))",
                          kCommandTimeout);
    return {};
}

Status Session::press(std::string_view key) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    auto k = parse_key(key);
    if (!k) return fail("invalid", std::format("Unknown key {}.", clip_text(key, 40)));
    Json down = Json::object({{"type", k->text.empty() ? "rawKeyDown" : "keyDown"}, {"key", k->key}, {"code", k->code},
                              {"windowsVirtualKeyCode", k->key_code}, {"modifiers", k->modifiers}});
    if (!k->text.empty()) {
        down.set("text", k->text);
        down.set("unmodifiedText", k->text);
    }
    if (auto r = impl_->cmd("Input.dispatchKeyEvent", std::move(down), kCommandTimeout); !r) {
        return std::unexpected(r.error());
    }
    auto r = impl_->cmd("Input.dispatchKeyEvent",
                        Json::object({{"type", "keyUp"}, {"key", k->key}, {"code", k->code},
                                      {"windowsVirtualKeyCode", k->key_code}, {"modifiers", k->modifiers}}),
                        kCommandTimeout);
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<Json> Session::evaluate(std::string_view expression, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    return impl_->evaluate(expression, timeout);
}

Result<std::string> Session::title() {
    auto r = evaluate("document.title");
    if (!r) return std::unexpected(r.error());
    return r->str();
}

Result<std::string> Session::url() {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    std::lock_guard lk(impl_->core->m);
    return impl_->page->url.empty() ? std::string("about:blank") : impl_->page->url;
}

Result<std::string> Session::text() {
    auto r = evaluate("document.body ? document.body.innerText : ''");
    if (!r) return std::unexpected(r.error());
    return r->str();
}

Result<std::vector<AxNode>> Session::accessibility_tree() {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    auto r = impl_->cmd("Accessibility.getFullAXTree", Json::object(), kCommandTimeout);
    if (!r) return std::unexpected(r.error());
    const auto& nodes = (*r)["nodes"].items();
    std::unordered_map<std::string, std::size_t> index;
    for (std::size_t i = 0; i < nodes.size(); ++i) index.emplace(nodes[i]["nodeId"].str(), i);
    // depth = number of non-ignored ancestors, memoised; parent chains are bounded by the node count.
    std::vector<int> depth(nodes.size(), -1);
    auto depth_of = [&](std::size_t i) {
        std::vector<std::size_t> chain;
        std::size_t cur = i;
        while (depth[cur] < 0 && chain.size() <= nodes.size()) {
            chain.push_back(cur);
            const auto it = index.find(nodes[cur]["parentId"].str());
            if (it == index.end() || std::ranges::find(chain, it->second) != chain.end()) break;
            cur = it->second;
        }
        int base = depth[cur] >= 0 ? depth[cur] + (nodes[cur]["ignored"].bool_or(false) ? 0 : 1) : 0;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            if (depth[*it] >= 0) continue;
            depth[*it] = base;
            if (!nodes[*it]["ignored"].bool_or(false)) ++base;
        }
        return depth[i];
    };
    std::vector<AxNode> out;
    for (std::size_t i = 0; i < nodes.size() && out.size() < kMaxAxNodes; ++i) {
        const Json& n = nodes[i];
        const int d = depth_of(i);
        if (n["ignored"].bool_or(false)) continue;
        AxNode a;
        a.role = clip_text(n["role"]["value"].str(), 64);
        a.name = clip_text(n["name"]["value"].is_string() ? n["name"]["value"].str() : "", 1000);
        const Json& v = n["value"]["value"];
        a.value = clip_text(v.is_string() ? v.str() : v.is_null() ? "" : v.dump(), 1000);
        a.depth = d;
        out.push_back(std::move(a));
    }
    return out;
}

Result<std::string> Session::screenshot(bool full_page, std::chrono::milliseconds timeout) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    Json p = Json::object({{"format", "png"}});
    if (full_page) {
        auto m = impl_->cmd("Page.getLayoutMetrics", Json::object(), timeout);
        if (!m) return std::unexpected(m.error());
        const Json& size = (*m)["cssContentSize"];
        const double w = std::clamp(size["width"].double_or(1), 1.0, static_cast<double>(kMaxViewport));
        const double h = std::clamp(size["height"].double_or(1), 1.0, static_cast<double>(kMaxFullPageHeight));
        p.set("clip", Json::object({{"x", 0}, {"y", 0}, {"width", w}, {"height", h}, {"scale", 1}}));
        p.set("captureBeyondViewport", true);
    }
    auto r = impl_->cmd("Page.captureScreenshot", std::move(p), timeout);
    if (!r) return std::unexpected(r.error());
    const std::string& b64 = (*r)["data"].str();
    if (b64.size() / 4 * 3 > kMaxScreenshotBytes) return fail("too_large", "The screenshot is too large.");
    auto png = encoding::base64_decode(b64);
    if (!png) return fail("cdp", "The browser sent an invalid screenshot.");
    return std::move(*png);
}

std::vector<ConsoleMessage> Session::console_messages() const {
    if (!impl_) return {};
    std::lock_guard lk(impl_->core->m);
    return {impl_->page->console.begin(), impl_->page->console.end()};
}

std::vector<NetworkEntry> Session::network_requests() const {
    if (!impl_) return {};
    std::lock_guard lk(impl_->core->m);
    return {impl_->page->network.begin(), impl_->page->network.end()};
}

PageEvents Session::events() const {
    if (!impl_) return {};
    std::lock_guard lk(impl_->core->m);
    return impl_->core->events;
}

Status Session::set_viewport(int width, int height) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    if (width < 1 || width > kMaxViewport || height < 1 || height > kMaxViewport) {
        return fail("invalid", "The viewport size is out of range.");
    }
    auto r = impl_->cmd("Emulation.setDeviceMetricsOverride",
                        Json::object({{"width", width}, {"height", height}, {"deviceScaleFactor", 1}, {"mobile", false}}),
                        kCommandTimeout);
    if (!r) return std::unexpected(r.error());
    return {};
}

Status Session::set_color_scheme(ColorScheme scheme) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    const char* v = scheme == ColorScheme::dark ? "dark" : scheme == ColorScheme::light ? "light" : "no-preference";
    auto r = impl_->cmd("Emulation.setEmulatedMedia",
                        Json::object({{"features", array_of(
                                                       Json::object({{"name", "prefers-color-scheme"}, {"value", v}}))}}),
                        kCommandTimeout);
    if (!r) return std::unexpected(r.error());
    return {};
}

Status Session::set_input_files(std::string_view css, const std::vector<std::filesystem::path>& files) {
    if (!impl_) return fail("closed", "The page is closed.", 503);
    if (files.size() > kMaxUploadFiles) return fail("invalid", "Too many files.");
    Json list = Json::array();
    for (const auto& f : files) {
#if ASTRALA_WINDOWS
        std::error_code ec;
        if (!f.is_absolute() || !std::filesystem::is_regular_file(std::filesystem::symlink_status(f, ec))) {
#else
        struct stat st {};
        if (!f.is_absolute() || ::lstat(f.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
#endif
            return fail("invalid", std::format("{} is not a regular file.", f.string()));
        }
        list.push_back(f.string());
    }
    auto doc = impl_->cmd("DOM.getDocument", Json::object({{"depth", 0}}), kCommandTimeout);
    if (!doc) return std::unexpected(doc.error());
    auto q = impl_->cmd("DOM.querySelector",
                        Json::object({{"nodeId", (*doc)["root"]["nodeId"].int_or(0)}, {"selector", std::string(css)}}),
                        kCommandTimeout);
    if (!q) return std::unexpected(q.error());
    const auto node = (*q)["nodeId"].int_or(0);
    if (node <= 0) return fail("not_found", std::format("No element matches {}.", css));
    auto r = impl_->cmd("DOM.setFileInputFiles", Json::object({{"files", std::move(list)}, {"nodeId", node}}),
                        kCommandTimeout);
    if (!r) return fail("invalid", r.error().message);
    return {};
}

// ------------------------------------------------------------------------------------------------ new_page
Result<Session> Browser::new_page(std::chrono::milliseconds timeout) {
    Core& c = *core_;
    const auto deadline = clock::now() + timeout;
    {
        std::lock_guard lk(c.m);
        if (c.dead) return fail("closed", c.reason, 503);
        ++c.creating;
    }
    auto created = c.send("Target.createTarget", Json::object({{"url", "about:blank"}}), "", timeout);
    std::string target, sid;
    std::vector<std::pair<std::string, std::string>> close_now;   // (target, session)
    {
        std::unique_lock lk(c.m);
        if (created) {
            target = (*created)["targetId"].str();
            if (auto o = c.orphans.find(target); o != c.orphans.end()) {
                sid = o->second;
                c.orphans.erase(o);
            } else {
                c.expected[target] = "";
                c.cv.wait_until(lk, deadline, [&] { return c.dead || !c.expected[target].empty(); });
                sid = c.expected[target];
                c.expected.erase(target);
            }
        }
        if (--c.creating == 0) {
            for (auto& [t, s] : c.orphans) {   // tabs nobody created through us: closed
                close_now.emplace_back(t, s);
                c.pages.erase(s);
                ++c.events.popups_closed;
            }
            c.orphans.clear();
        }
    }
    for (const auto& [t, s] : close_now) {
        auto core = core_;
        if (!c.enqueue([core, t, s](std::stop_token st) { core->refuse_popup(s, t, true, st); })) {
            c.post("Target.closeTarget", Json::object({{"targetId", t}}), "");
        }
    }
    if (!created) return std::unexpected(created.error());
    if (sid.empty()) {
        c.post("Target.closeTarget", Json::object({{"targetId", target}}), "");
        return fail("timeout", "The new tab did not attach in time.", 504);
    }
    auto impl = std::make_unique<Session::Impl>();
    impl->core = core_;
    impl->sid = sid;
    impl->target = target;
    {
        std::lock_guard lk(c.m);
        auto it = c.pages.find(sid);
        if (it == c.pages.end()) return fail("closed", "The new tab closed.", 503);
        impl->page = it->second;
        impl->page->claimed = true;
    }
    Session session(std::move(impl));
    auto step = [&](std::string_view method, Json params) -> Status {
        auto r = c.send(method, std::move(params), sid, std::min(left(deadline), kSetupTimeout));
        if (!r) return fail(r.error().code, std::format("{}: {}", method, r.error().message), r.error().status);
        return {};
    };
    const LaunchOptions& o = c.opts;
    Status s = step("Page.enable", Json::object());
    if (s) s = step("Page.setLifecycleEventsEnabled", Json::object({{"enabled", true}}));
    if (s) s = step("Runtime.enable", Json::object());
    if (s) s = step("Log.enable", Json::object());
    if (s) s = step("Network.enable", Json::object());
    if (s) s = step("Network.setBypassServiceWorker", Json::object({{"bypass", true}}));
    if (s && o.interceptor) {
        s = step("Fetch.enable",
                 Json::object({{"patterns", array_of(Json::object({{"urlPattern", "*"}}))}}));
    }
    if (s) {
        s = step("Target.setAutoAttach",
                 Json::object({{"autoAttach", true}, {"waitForDebuggerOnStart", true}, {"flatten", true}}));
    }
    if (s) s = step("Page.setInterceptFileChooserDialog", Json::object({{"enabled", true}}));
    if (s) {
        s = step("Emulation.setDeviceMetricsOverride", Json::object({{"width", o.width}, {"height", o.height},
                                                                     {"deviceScaleFactor", 1}, {"mobile", false}}));
    }
    if (s && !o.user_agent.empty()) {
        s = step("Emulation.setUserAgentOverride", Json::object({{"userAgent", o.user_agent}}));
    }
    if (s) {
        auto tree = c.send("Page.getFrameTree", Json::object(), sid, kSetupTimeout);
        if (!tree) {
            s = std::unexpected(tree.error());
        } else {
            std::lock_guard lk(c.m);
            session.impl_->page->main_frame_id = (*tree)["frameTree"]["frame"]["id"].str();
            session.impl_->page->url = (*tree)["frameTree"]["frame"]["url"].str();
        }
    }
    if (s) s = step("Runtime.runIfWaitingForDebugger", Json::object());
    if (!s) return std::unexpected(s.error());   // the Session destructor closes the tab
    return session;
}

}   // namespace astrala::cdp

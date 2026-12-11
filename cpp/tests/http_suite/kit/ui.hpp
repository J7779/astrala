// The UI driver: tests/ui_common.py (Playwright) on NP-03's CDP client (astrala/cdp/browser.hpp).
//
//   Python (ui_common / Playwright)                    C++ (kit/ui.hpp)
//   with browser("phone", "dark") as page:             auto page = ui::browser({.size = "phone", .scheme = "dark"});
//   page.goto(url) / goto(page, "#/agents")            page.go(url) / ui::goto_(page, base, "#/agents")
//   page.wait_for_selector(sel, timeout=ms)            page.wait_for(sel, ms)          (Playwright selector subset)
//   page.click(sel) / page.fill(sel, v)                page.click(sel) / page.fill(sel, v)
//   page.locator(sel).count() / .first / .nth(i)       page.count(sel) / page.click(sel + " >> nth=0")
//   page.locator(sel).inner_text()                     page.inner_text(sel)
//   page.keyboard.press("Meta+k")                      page.press("Meta+k")
//   page.evaluate(js)                                  page.eval(js)            (js: an expression or "() => ...")
//   page.wait_for_timeout(ms)                          page.pause(ms)
//   page.errors                                        page.errors()            (same filters as ui_common)
//   shot(page, name, full)                             ui::shot(page, name, full) -> $ASTRALA_SHOTS/<name>.png
//   wait_idle(page) / wait_count(page, sel, n)         ui::wait_idle(page) / ui::wait_count(page, sel, n)
//   ICON_CHECK                                         ui::ICON_CHECK
//
// Selectors: CSS, plus the Playwright pieces the UI tests use: `:text-is("x")` (own text equal), `:has-text("x")` (case-insensitive substring of the
// element's text), `text=x`, and the chained `>> visible=true`, `>> nth=N`, `>> css=...` (a descendant query).
// Every helper throws std::runtime_error with a Playwright-like message on failure, so a test fails with the reason.
// Requires the astrala_cdp library (ASTRALA_KIT_HAVE_CDP); without it ui::browser() skips the test.
#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"

namespace astrala::kit::ui {

inline constexpr std::string_view ICON_CHECK = R"JS(() => {
  const c = document.createElement('canvas').getContext('2d');
  c.font = "24px 'Material Symbols Rounded'";
  const bad = new Set();
  for (const el of document.querySelectorAll('.ms')) { const t = el.textContent.trim(); if (t && c.measureText(t).width > 30) bad.add(t); }
  return [...bad];
})JS";

struct BrowserOptions {
    std::string size = "desktop";     // desktop 1440x900, phone 390x844 (scale 2, mobile, touch)
    std::string scheme = "light";     // light | dark
    bool reduced_motion = false;
    bool splash = false;              // false: sessionStorage astrala.splash=1 before every document (no splash)
};

class Page {
public:
    Page(Page&&) noexcept;
    Page& operator=(Page&&) noexcept;
    ~Page();

    void go(std::string_view url, int timeout_ms = 30000);
    void wait_for(std::string_view selector, int timeout_ms = 30000, bool visible = true);
    void wait_hidden(std::string_view selector, int timeout_ms = 30000);
    void click(std::string_view selector, int timeout_ms = 30000);
    void fill(std::string_view selector, std::string_view value, int timeout_ms = 30000);
    void press(std::string_view key);
    void type(std::string_view text);
    [[nodiscard]] int count(std::string_view selector);
    [[nodiscard]] bool visible(std::string_view selector);
    [[nodiscard]] std::string inner_text(std::string_view selector, int timeout_ms = 30000);
    [[nodiscard]] std::string attr(std::string_view selector, std::string_view name, int timeout_ms = 30000);
    [[nodiscard]] Json eval(std::string_view js);
    // Runs `fn` (a JS function source "el => ...") on the first match.
    Json eval_on(std::string_view selector, std::string_view fn, int timeout_ms = 30000);
    void set_input_files(std::string_view css, const std::vector<std::filesystem::path>& files);
    void pause(int ms);
    [[nodiscard]] std::string url();
    [[nodiscard]] std::string content_text();
    [[nodiscard]] std::string screenshot_png(bool full = false);
    // ui_common's page.errors: console error/warning, uncaught exceptions, failed requests (but /api/chat and
    // /api/compact), HTTP >= 400 (but /api/chats/).
    [[nodiscard]] std::vector<std::string> errors() const;
    // Only console errors and uncaught exceptions (a UI test's own page.on("console") / page.on("pageerror")).
    [[nodiscard]] std::vector<std::string> console_errors() const;
    // Raw protocol command on the page.
    Json command(std::string_view method, Json params);

    struct Impl;
    explicit Page(std::unique_ptr<Impl> impl);

private:
    std::unique_ptr<Impl> impl_;
};

// Launches the installed Chrome headless with a private profile (closed with the Page). Skips the test when no
// browser is installed or the kit was built without astrala_cdp.
[[nodiscard]] Page browser(const BrowserOptions& options = {});

[[nodiscard]] std::filesystem::path shots_dir();     // $ASTRALA_SHOTS, default <repo>/.scratch/shots
std::string shot(Page& page, std::string_view name, bool full = false);
// ui_common.goto: <base>/<hash>, then waits for the page section to be shown and loaded.
void goto_(Page& page, std::string_view base, std::string_view hash = "");
void wait_idle(Page& page, int timeout_ms = 90000);
int wait_count(Page& page, std::string_view selector, int n, double timeout_s = 60.0);

// The JS selector engine (exposed for the kit's own tests): returns the matches of a Playwright-subset selector.
[[nodiscard]] std::string selector_js(std::string_view selector);

}   // namespace astrala::kit::ui

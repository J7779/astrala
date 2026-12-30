// UI test kit for the C++ ports of tests/ui/*.py (Playwright) -- see cpp/tests/PORTED_UNIT_UI.md.
//
// Python reference: tests/harness.py (make_data, Server, free_port), tests/ui_common.py (browser, goto),
// tests/fake_openai_server.py (the fake Ollama / LM Studio backends; only the parts the ported UI tests use).
//
// Everything runs on 127.0.0.1 with a fresh scratch folder under .test-data/tests-unit/<build>/: the server gets
// ASTRALA_DATA, ASTRALA_MODELS and HOME inside it, so the owner's data folder and model caches are never touched.
// The browser is the installed Google Chrome (or $ASTRALA_BROWSER) driven over the Chrome DevTools Protocol on
// --remote-debugging-pipe (no TCP debugging port). The tree has no astrala_cdp library yet, so this file carries a
// small CDP client of its own (test code only).
#pragma once
#include <cstdio>

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"

namespace uikit {

// Every wait of this suite allows four times what a quick computer needs: a virtual Mac with three cores that draws
// pages without a graphics card stops for many seconds now and then. A wait ends as soon as what it waits for is there.
constexpr std::chrono::milliseconds patient(std::chrono::milliseconds t) { return t * 4; }

// A count that is `want` now or soon (Playwright's to_have_count); prints the last one when it never is.
template <class F>
bool count_is(F&& count, int want, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto until = std::chrono::steady_clock::now() + patient(timeout);
    int n = count();
    while (n != want && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        n = count();
    }
    if (n != want) std::fputs(("  count: " + std::to_string(n) + ", not " + std::to_string(want) + "\n").c_str(), stderr);
    return n == want;
}

using astrala::Json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Skip (exit 77 via ctest SKIP_RETURN_CODE) when no browser or no server binary is available.
[[nodiscard]] bool environment_ready(std::string& why);

// ---- scratch data folders (tests/harness.py make_data) ---------------------------------------------------------
[[nodiscard]] fs::path scratch_root();   // .test-data/tests-unit/<build>
// A fresh data folder: config.json {settings: {idle_unload_seconds: 5, ...settings}, llama_app_imported, providers}
// and models.ini "[*]\nfit-target = 1024\n" (no real model: lfm=False in every ported test).
[[nodiscard]] fs::path make_data(std::string_view name, const Json& settings, const Json& providers = Json());
[[nodiscard]] Json fake_provider_config(std::uint16_t ollama_port, std::uint16_t lmstudio_port);
[[nodiscard]] std::uint16_t free_port();

// ---- HTTP client (httpx stand-in) -------------------------------------------------------------------------------
struct Reply {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;   // names lower-cased
    std::string body;
    [[nodiscard]] Json json() const;
    [[nodiscard]] std::vector<std::string> headers_named(std::string_view name) const;
};
[[nodiscard]] Reply http(std::uint16_t port, std::string_view method, std::string_view target, std::string_view body = {},
                         std::string_view extra_headers = {}, std::chrono::milliseconds timeout = 30s);

// A cookie-keeping client (httpx.Client(base_url=...)).
class Client {
public:
    explicit Client(std::uint16_t port) : port_(port) {}
    Reply get(std::string_view target, std::string_view extra = {});
    Reply post(std::string_view target, const Json& body, std::string_view extra = {});
    Reply put(std::string_view target, const Json& body, std::string_view extra = {});
    Reply send(std::string_view method, std::string_view target, std::string_view body, std::string_view extra);
private:
    std::uint16_t port_;
    std::map<std::string, std::string> cookies_;
};

// ---- child processes --------------------------------------------------------------------------------------------
class Child {
public:
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() { stop(); }
    // argv[0] is the program path; env replaces the environment; stdout+stderr go to `log`; extra_fds are dup'ed
    // onto 3, 4, ... in the child.
    bool start(const std::vector<std::string>& argv, const std::vector<std::string>& env, const fs::path& log,
               const std::vector<int>& extra_fds = {});
    int wait_exit(std::chrono::milliseconds timeout);   // exit status, -1 on timeout
    void stop();
    [[nodiscard]] bool running() const noexcept { return pid_ > 0; }
private:
    pid_t pid_ = -1;
};

[[nodiscard]] std::vector<std::string> base_env(const fs::path& data);   // environ minus ASTRALA_* / ORRERY_*, + scratch

// The interface mode every account on a test server starts with. A new account of the product starts in Simple mode;
// almost every test here drives a control that only Advanced mode shows, so the kit's servers give each account (the
// local owner, the administrator, and every account made later, by any route) the stored preference `advanced` = true.
// It is the product's own preference row, so pages, reloads and the API behave as for a user who turned it on. A test
// of Simple mode, or of the switch itself, asks for AccountMode::fresh and gets the product's default.
enum class AccountMode { advanced, fresh };

// tests/harness.py Server: astrala-server --no-load --port P [args] with ASTRALA_DATA=data.
class Server {
public:
    explicit Server(fs::path data, std::vector<std::string> args = {}, std::vector<std::string> env = {},
                    std::uint16_t port = 0);
    void set_accounts(AccountMode mode) noexcept { accounts_ = mode; }   // before start(); default AccountMode::advanced
    [[nodiscard]] bool start(std::chrono::seconds wait = 40s);
    [[nodiscard]] std::string base() const { return "http://127.0.0.1:" + std::to_string(port_); }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] const fs::path& data() const noexcept { return data_; }
    void stop() { child_.stop(); }
private:
    fs::path data_;
    std::vector<std::string> args_, env_;
    std::uint16_t port_;
    AccountMode accounts_ = AccountMode::advanced;
    Child child_;
};
[[nodiscard]] std::string server_binary();
// One-shot run of the server binary (e.g. --create-admin); returns exit status, output in `out`.
int run_server_once(const std::vector<std::string>& args, const std::vector<std::string>& env, std::string& out);

// ---- fake Ollama / LM Studio (tests/fake_openai_server.py) -------------------------------------------------------
class FakeBackend {
public:
    // effort_model adds "fake-effort" (Ollama kind): a model whose template takes a reasoning level, not only on / off.
    FakeBackend(std::string kind, std::uint16_t port, bool effort_model = false);
    ~FakeBackend();
    FakeBackend(const FakeBackend&) = delete;
    FakeBackend& operator=(const FakeBackend&) = delete;
    [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }
    // "think" of every /api/chat request so far, oldest first (true / false / a level; null when it was not sent).
    [[nodiscard]] std::vector<Json> thinks();
private:
    void serve(std::stop_token st);
    void handle(int fd);
    std::string kind_;
    std::vector<std::string> models_{"fake-native", "fake-tags", "fake-embed"};
    int fd_ = -1;
    std::mutex think_mu_;   // guards thinks_
    std::vector<Json> thinks_;
    std::mutex mu_;   // guards workers_
    std::vector<std::jthread> workers_;
    std::jthread loop_;
};

// ---- browser (Chrome DevTools Protocol over a pipe) ---------------------------------------------------------------
struct PageOptions {
    int width = 1280, height = 800;
    std::string scheme = "light";
    bool nosplash_script = true;   // ui_common.browser(splash=False): sessionStorage astrala.splash = 1
};

class Browser {
public:
    Browser();
    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }

    // A new tab (new_context + new_page): viewport, color scheme; console errors and page errors recorded.
    [[nodiscard]] bool new_page(const PageOptions& o = {});
    void close_page();

    // Raw command on the current page session (or the browser when browser_level). {} on timeout / error.
    Json command(std::string_view method, Json params = Json::object(), bool browser_level = false,
                 std::chrono::milliseconds timeout = 30s);

    bool goto_url(std::string_view url, std::chrono::milliseconds timeout = 30s);
    void reload();
    // Runtime.evaluate (DevTools evaluation is not subject to the page's CSP); promises awaited; value returned.
    Json eval(std::string_view expression, std::chrono::milliseconds timeout = 30s);
    // Poll until the JavaScript expression is truthy.
    bool wait_js(std::string_view expression, std::chrono::milliseconds timeout = 15s);
    // Playwright wait_for_selector default state "visible" / state "attached" / state "detached".
    bool wait_visible(std::string_view css, std::chrono::milliseconds timeout = 15s);
    bool wait_detached(std::string_view css, std::chrono::milliseconds timeout = 15s);
    bool wait_text(std::string_view text, std::chrono::milliseconds timeout = 15s);   // get_by_text(..).first.wait_for
    void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

    [[nodiscard]] bool visible(std::string_view css);
    [[nodiscard]] int count(std::string_view css);
    [[nodiscard]] std::string inner_text(std::string_view css);
    [[nodiscard]] std::string title();
    [[nodiscard]] std::string url();
    // Real mouse click at the centre of the first visible match of css (optionally whose text contains has_text).
    bool click(std::string_view css, std::string_view has_text = {}, std::chrono::milliseconds timeout = 10s);
    bool fill(std::string_view css, std::string_view text, std::chrono::milliseconds timeout = 10s);
    void press(std::string_view key);   // "Enter", "Escape", "Meta+,"
    bool screenshot(const fs::path& file);

    // Playwright get_by_role(role, name=..., exact=...) inside the first match of scope (whole page when empty):
    // role button / tab / radio / dialog / link / checkbox / textbox; name is the accessible name (aria-label,
    // aria-labelledby, associated label, else trimmed text), compared case-insensitively as a substring unless exact.
    [[nodiscard]] static std::string role_js(std::string_view role, std::string_view name, bool exact = false,
                                             std::string_view scope = {}, bool all = false);
    bool click_role(std::string_view role, std::string_view name, bool exact = false, std::string_view scope = {},
                    std::chrono::milliseconds timeout = 10s);
    bool wait_role(std::string_view role, std::string_view name, bool exact = false, std::string_view scope = {},
                   std::chrono::milliseconds timeout = 15s);
    [[nodiscard]] int count_role(std::string_view role, std::string_view name, bool exact = false, std::string_view scope = {});
    // get_by_text(text).count() inside scope: elements with an own text node containing text (case-insensitive).
    [[nodiscard]] int count_text(std::string_view scope, std::string_view text);
    // Click the first visible element the JavaScript expression returns.
    bool click_js(std::string_view element_expression, std::chrono::milliseconds timeout = 10s);
    // Fill the first visible element the JavaScript expression returns (focus, select, Input.insertText).
    bool fill_js(std::string_view element_expression, std::string_view text, std::chrono::milliseconds timeout = 10s);
    // get_by_label(name).fill(text) / get_by_role("textbox", name=...).fill inside scope.
    bool fill_label(std::string_view name, std::string_view text, bool exact = false, std::string_view scope = {});
    // Mark the first element matching css whose text contains has_text with data-uitest=name (for scoping later
    // lookups as "[data-uitest=name]"), waiting for it. locator(css, has_text=...) in Playwright.
    bool tag(std::string_view css, std::string_view has_text, std::string_view name, std::chrono::milliseconds timeout = 15s);
    bool select_option(std::string_view css, std::string_view value);
    void enable_network();   // record every request (url + headers), Playwright page.on("request")
    [[nodiscard]] std::vector<std::pair<std::string, Json>> requests();

    [[nodiscard]] std::vector<std::string> errors();   // console.error + uncaught exceptions + Log errors
    void clear_errors();

private:
    void reader();
    bool send_raw(const std::string& frame);
    int to_chrome_ = -1, from_chrome_ = -1;
    Child child_;
    fs::path home_;
    bool ok_ = false;
    std::string error_;
    std::string session_, target_;
    PageOptions opts_;
    std::atomic<std::int64_t> next_id_{1};
    std::mutex mu_;   // guards replies_, errors_, closed_
    std::condition_variable cv_;
    std::map<std::int64_t, Json> replies_;
    std::vector<std::string> errors_;
    std::vector<std::pair<std::string, Json>> requests_;
    bool closed_ = false;
    std::jthread reader_;
};

// JSON string literal for embedding a value into JavaScript.
[[nodiscard]] std::string js(std::string_view s);

}   // namespace uikit

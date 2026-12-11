// astrala::cdp — headless Chromium driven through the Chrome DevTools Protocol, no third-party code.
//
// Python reference: cpp/helpers/browser.py and astrala/browser_tool.py (Playwright). This library replaces
// Playwright: it starts Chromium with `--remote-debugging-pipe` (protocol on descriptors 3 and 4, one JSON message
// per NUL-terminated frame; NO TCP debugging port), a fresh profile in a private 0700 temp folder per Browser,
// Chromium's own sandbox ON (`--no-sandbox` is never passed and is refused in extra arguments), headless.
//
// Users: the `browser` helper (cpp/src/cdp/helper, the port of browser.py) and the UI test driver (NP-08).
//
// Threads: one reader thread per Browser parses the pipe; a small worker pool answers paused requests and sets up
// new targets. Browser and Session member functions may be called from any thread; one Session should be driven by
// one thread at a time (two concurrent navigations of the same page race like they would in a real browser).
#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::cdp {

// ------------------------------------------------------------------------------------------------------ limits
inline constexpr std::size_t kMaxMessageBytes = 96u * 1024 * 1024;     // one frame from the browser; more = broken
inline constexpr std::size_t kMaxOutgoingBytes = 48u * 1024 * 1024;    // one command (fulfilled bodies are base64)
inline constexpr std::chrono::milliseconds kLaunchTimeout{30'000};
inline constexpr std::chrono::milliseconds kCommandTimeout{30'000};   // default for one protocol command
inline constexpr std::chrono::milliseconds kCloseGrace{3'000};        // Browser.close, then the group is killed
inline constexpr std::size_t kMaxConsoleEntries = 1000;
inline constexpr std::size_t kMaxConsoleText = 4000;
inline constexpr std::size_t kMaxNetworkEntries = 2000;
inline constexpr std::size_t kMaxUrlInRecords = 2048;
inline constexpr std::size_t kMaxPausedQueue = 1024;                  // paused requests waiting for a worker
inline constexpr std::size_t kWorkers = 6;
inline constexpr std::size_t kMaxTargets = 64;                         // attached frames/workers per Browser
inline constexpr std::size_t kMaxScreenshotBytes = 32u * 1024 * 1024;
inline constexpr int kMaxViewport = 8192;
inline constexpr int kMaxFullPageHeight = 16384;
inline constexpr std::size_t kMaxAxNodes = 20'000;
inline constexpr std::size_t kMaxUploadFiles = 64;

// ------------------------------------------------------------------------------------------------------ finding
struct FoundBrowser {
    std::filesystem::path executable;
    std::string source;   // "option", "env", "bundle", "playwright", "installed"
};

struct FindOptions {
    std::filesystem::path explicit_path;   // used alone when set (must be an executable regular file)
    bool use_env = true;                   // ASTRALA_BROWSER: absolute path of a Chromium-family executable
    std::filesystem::path bundle_dir;      // e.g. <App>/Contents/Resources/chromium: searched for a Chromium app
    bool use_playwright_cache = true;      // read-only: ~/Library/Caches/ms-playwright (or PLAYWRIGHT_BROWSERS_PATH)
    bool use_installed = true;             // /Applications and ~/Applications: Chrome, Chromium, Edge, Brave
    std::filesystem::path home;            // empty: $HOME
};

// Finds a Chromium-family executable without downloading or writing anything, in the order of FindOptions.
// Error "unavailable" naming the places searched.
[[nodiscard]] Result<FoundBrowser> find_browser(const FindOptions& options = {});

// ------------------------------------------------------------------------------------------------------ requests
// One request the browser paused (Fetch.requestPaused) because an Interceptor is set.
struct PausedRequest {
    std::string url;
    std::string method;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string post_data;            // decoded bytes, possibly empty
    std::string resource_type;        // Document, Script, XHR, Fetch, Image, ... (CDP's names)
    std::string target_type;          // page, iframe, worker, service_worker, ...
    bool navigation = false;          // a top-level document of one of our pages (browser.py: main-frame navigation)
};

struct Decision {
    enum class Kind { fail, fulfill, proceed } kind = Kind::fail;   // proceed: data:, blob:, about: only
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string reason = "BlockedByClient";   // CDP Network.ErrorReason for fail
    [[nodiscard]] static Decision refuse(std::string reason = "BlockedByClient") {
        Decision d;
        d.reason = std::move(reason);
        return d;
    }
    [[nodiscard]] static Decision proceed_local() {
        Decision d;
        d.kind = Kind::proceed;
        return d;
    }
    [[nodiscard]] static Decision fulfill(int status, std::vector<std::pair<std::string, std::string>> headers,
                                          std::string body) {
        Decision d;
        d.kind = Kind::fulfill;
        d.status = status;
        d.headers = std::move(headers);
        d.body = std::move(body);
        return d;
    }
};

// Decides one paused request, on a worker thread. It may block (the helper asks the core); `stop` fires when the
// browser goes away. Whatever it returns, the request never reaches the network on its own.
using Interceptor = std::function<Decision(const PausedRequest&, std::stop_token stop)>;

// ------------------------------------------------------------------------------------------------------ launch
struct LaunchOptions {
    std::filesystem::path executable;     // empty: find_browser(find)
    FindOptions find;
    std::filesystem::path temp_root;      // the private session folder is made here (default: $TMPDIR, else /tmp)
    bool headless = true;
    int width = 1280, height = 800;
    std::string user_agent;               // empty: the browser's own
    // Every request the Interceptor does not fulfil (and WebSockets, which CDP cannot pause) goes to this proxy,
    // loopback included (`--proxy-bypass-list=<-loopback>`). browser.py's unreachable "http://127.0.0.1:9".
    std::string proxy_server;
    // When set, every request of every target (pages, frames, workers, service workers) is paused and decided by it.
    // A target whose requests cannot be paused is closed before it runs.
    Interceptor interceptor;
    std::vector<std::string> extra_args;  // must start with "--"; sandbox / debugging-port switches are refused
    std::chrono::milliseconds launch_timeout = kLaunchTimeout;
    std::filesystem::path log_path;       // the browser's stderr (0600, appended); empty: discarded
};

enum class WaitUntil { commit, domcontentloaded, load, networkidle };
enum class ColorScheme { light, dark, no_preference };

struct ConsoleMessage {
    std::string level;   // log, info, warning, error, debug, exception, ...
    std::string text;
    std::string url;
};

struct NetworkEntry {
    std::string url;
    std::string method;
    std::string resource_type;
    int status = 0;          // 0 until a response arrived
    bool finished = false;
    bool failed = false;
    std::string error;       // e.g. net::ERR_BLOCKED_BY_CLIENT
};

struct AxNode {
    std::string role, name, value;
    int depth = 0;
};

struct PageEvents {          // what the browser did on its own (popups closed, downloads refused, dialogs dismissed)
    std::size_t popups_closed = 0;
    std::size_t downloads_refused = 0;
    std::size_t dialogs_dismissed = 0;
    std::size_t targets_refused = 0;     // frames/workers closed because their requests could not be paused
};

class Browser;
struct Core;

// One page (tab). Every call fails with "closed" once the page or the browser is gone, "crashed" when the
// renderer died, "timeout" when its deadline passed.
class Session {
public:
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) noexcept;
    Session& operator=(Session&&) noexcept;
    ~Session();

    // Navigates the main frame and waits for `until`. Only http, https, data: and about:blank are accepted.
    // Errors: "invalid" (scheme), "navigation" ("page.goto: net::ERR_... at <url>"), "timeout"
    // ("page.goto: Timeout <ms>ms exceeded.").
    [[nodiscard]] Status navigate(std::string_view url, WaitUntil until, std::chrono::milliseconds timeout);
    // Waits for a load state of the current document (Playwright's wait_for_load_state). "timeout" when it passes.
    [[nodiscard]] Status wait_for_load_state(WaitUntil until, std::chrono::milliseconds timeout);
    // Waits until `css` matches an element (visible = has a box and is not hidden). "timeout" otherwise.
    [[nodiscard]] Status wait_for_selector(std::string_view css, std::chrono::milliseconds timeout, bool visible = true);
    // Waits until the body text contains `text`.
    [[nodiscard]] Status wait_for_text(std::string_view text, std::chrono::milliseconds timeout);
    // Scrolls the first match into view and clicks its centre with real mouse events. "not_found" / "not_visible".
    [[nodiscard]] Status click(std::string_view css, std::chrono::milliseconds timeout = kCommandTimeout);
    // Focuses the first match, clears it and types `value` (input events fire). "not_found" / "invalid".
    [[nodiscard]] Status fill(std::string_view css, std::string_view value,
                              std::chrono::milliseconds timeout = kCommandTimeout);
    // Presses a key on the focused element: one character, or a name (Enter, Tab, Escape, Backspace, Delete,
    // ArrowUp/Down/Left/Right, Home, End, PageUp, PageDown, Space), optionally with "Shift+", "Control+", "Alt+",
    // "Meta+" prefixes. "invalid" for an unknown key.
    [[nodiscard]] Status press(std::string_view key);
    // Runs a JavaScript expression in the main frame (promises awaited) and returns its JSON value (undefined ->
    // null). "evaluation" with the exception text; "timeout" (execution is then terminated).
    [[nodiscard]] Result<Json> evaluate(std::string_view expression, std::chrono::milliseconds timeout = kCommandTimeout);
    // document.title, location.href of the main frame, document.body.innerText.
    [[nodiscard]] Result<std::string> title();
    [[nodiscard]] Result<std::string> url();
    [[nodiscard]] Result<std::string> text();
    // The accessibility tree, ignored nodes left out, at most kMaxAxNodes nodes in document order.
    [[nodiscard]] Result<std::vector<AxNode>> accessibility_tree();
    // PNG of the viewport (or the whole page, at most kMaxFullPageHeight high). At most kMaxScreenshotBytes.
    [[nodiscard]] Result<std::string> screenshot(bool full_page = false,
                                                 std::chrono::milliseconds timeout = kCommandTimeout);
    // Console messages and uncaught exceptions since the page opened (the last kMaxConsoleEntries).
    [[nodiscard]] std::vector<ConsoleMessage> console_messages() const;
    // Requests the page made (the last kMaxNetworkEntries), in order.
    [[nodiscard]] std::vector<NetworkEntry> network_requests() const;
    [[nodiscard]] PageEvents events() const;
    // Viewport size (1..kMaxViewport) and prefers-color-scheme.
    [[nodiscard]] Status set_viewport(int width, int height);
    [[nodiscard]] Status set_color_scheme(ColorScheme scheme);
    // Puts files on an <input type=file> (absolute paths of existing regular files, at most kMaxUploadFiles).
    [[nodiscard]] Status set_input_files(std::string_view css, const std::vector<std::filesystem::path>& files);
    // Closes the tab.
    void close() noexcept;

    // Raw protocol command on this page's session (tests and the UI driver). Errors: "cdp" with the browser's text.
    [[nodiscard]] Result<Json> command(std::string_view method, Json params,
                                       std::chrono::milliseconds timeout = kCommandTimeout);

private:
    friend class Browser;
    struct Impl;
    explicit Session(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// One headless browser process (and its children) with its own profile. The destructor always leaves nothing:
// Browser.close, then SIGKILL to the process group and every descendant, the child reaped, the folder removed.
class Browser {
public:
    // Errors: "unavailable" (no browser found, it would not start or never answered), "invalid" (options).
    [[nodiscard]] static Result<Browser> launch(LaunchOptions options);

    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    Browser(Browser&&) noexcept;
    Browser& operator=(Browser&&) noexcept;
    ~Browser();

    // Opens a new tab (about:blank) with every domain this library needs enabled and the interceptor in place
    // before the tab runs anything.
    [[nodiscard]] Result<Session> new_page(std::chrono::milliseconds timeout = kCommandTimeout);
    // Product/version string from Browser.getVersion (asked at launch).
    [[nodiscard]] const std::string& version() const noexcept;
    [[nodiscard]] const std::filesystem::path& executable() const noexcept;
    [[nodiscard]] pid_t pid() const noexcept;
    [[nodiscard]] pid_t pgid() const noexcept;
    // The private folder holding profile, HOME and TMPDIR of the browser (removed by close()).
    [[nodiscard]] const std::filesystem::path& folder() const noexcept;
    // False once the pipe closed (the browser exited or crashed).
    [[nodiscard]] bool alive() const noexcept;
    // Why the connection ended ("" while alive).
    [[nodiscard]] std::string end_reason() const;
    // Raw command on the browser session.
    [[nodiscard]] Result<Json> command(std::string_view method, Json params,
                                       std::chrono::milliseconds timeout = kCommandTimeout);
    // Ends everything (idempotent). Returns true if the folder was removed and no process of the group remains.
    bool close() noexcept;

private:
    explicit Browser(std::shared_ptr<Core> core) noexcept;
    std::shared_ptr<Core> core_;
};

// ------------------------------------------------------------------------------------------------------ pieces
// Exposed for tests (hostile-input and mutation loops).

// Splits NUL-terminated frames out of a byte stream. A frame over `max` bytes is an error (the connection is then
// treated as broken); bytes after the last NUL stay buffered.
class FrameSplitter {
public:
    explicit FrameSplitter(std::size_t max = kMaxMessageBytes) : max_(max) {}
    // Appends bytes; returns the complete frames. Error "too_large" once a frame exceeds the limit.
    [[nodiscard]] Result<std::vector<std::string>> feed(std::string_view bytes);
    [[nodiscard]] std::size_t buffered() const noexcept { return buf_.size(); }

private:
    std::size_t max_;
    std::string buf_;
};

// Classifies one frame from the browser: a reply ({"id",...}), an event ({"method",...}) or invalid.
struct Incoming {
    enum class Kind { reply, event, invalid } kind = Kind::invalid;
    std::int64_t id = 0;
    std::string method;
    std::string session_id;
    Json params;                     // event params, or the reply's result
    std::optional<Error> error;      // reply with "error": code "cdp", message = the browser's message
};
[[nodiscard]] Incoming parse_incoming(std::string_view frame);

// Key description for Input.dispatchKeyEvent ("Enter", "a", "Shift+Tab", ...). nullopt for unknown keys.
struct KeySpec {
    std::string key, code, text;
    int key_code = 0;
    int modifiers = 0;               // Alt=1, Control=2, Meta=4, Shift=8
};
[[nodiscard]] std::optional<KeySpec> parse_key(std::string_view key);

// http, https, data:, about:blank (the schemes Session::navigate accepts).
[[nodiscard]] bool navigable_url(std::string_view url) noexcept;

// Arguments Browser::launch passes (without the executable), for tests and diagnostics.
[[nodiscard]] std::vector<std::string> launch_arguments(const LaunchOptions& options,
                                                        const std::filesystem::path& profile);
// Is this extra argument refused (sandbox off, a TCP debugging port, a second profile, ...)?
[[nodiscard]] bool refused_argument(std::string_view arg) noexcept;

}   // namespace astrala::cdp

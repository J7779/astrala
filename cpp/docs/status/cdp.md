# NP-03 cdp: status

## Header published (2026-12-09)
`cpp/include/astrala/cdp/browser.hpp`, library `astrala_cdp` (`DEPS base`), namespace `astrala::cdp`. It compiled and
the first real-browser navigation test passed. NP-08: link `astrala_cdp`; `Browser::launch(LaunchOptions)`, then
`new_page()`; with no interceptor the page reaches the loopback test server directly.

## What is implemented

### `astrala/cdp/browser.hpp` (library `astrala_cdp`, src/cdp/{find,pieces,core,session}.cpp)
- `find_browser(FindOptions)`: explicit path, `ASTRALA_BROWSER`, a bundled Chromium (`bundle_dir`: Chromium.app,
  Google Chrome for Testing.app or chrome-headless-shell layouts), Playwright's cache read-only
  (`PLAYWRIGHT_BROWSERS_PATH` or `~/Library/Caches/ms-playwright`, newest first), then `/Applications` and
  `~/Applications` (Google Chrome, Chromium, Microsoft Edge, Brave). Nothing is downloaded or written.
  Python's order was Playwright's Chromium, then channel "chrome" (/Applications/Google Chrome.app). Playwright is
  DEV_ONLY in tools/build_macapp.py, so no browser was ever bundled. On this machine: no Playwright cache; Google
  Chrome 158.0.8127.108 in /Applications is used.
- `Browser::launch`: private folder `astrala-cdp-XXXXXX` (0700) under `temp_root` with `profile/`, `home/`, `tmp/`;
  the browser's HOME and TMPDIR point there. posix_spawn with an argument vector, CLOEXEC_DEFAULT (only 0-4
  inherited), own process group, default signals. `--remote-debugging-pipe` on fds 3/4, NUL-framed JSON; no TCP
  port. `--headless`, `--use-mock-keychain`, `--password-store=basic`, background networking, sync, extensions,
  component update, crash reporter off; WebRTC `disable_non_proxied_udp`. The sandbox switches are never passed;
  `extra_args` containing sandbox, remote-debugging, user-data-dir, proxy, web-security, extension, single-process,
  zygote, insecure, certificate, file-access, automation, site isolation, launcher/cmd-prefix, logging or download
  are refused. Optional `proxy_server` adds `--proxy-bypass-list=<-loopback>`.
  After launch: `Browser.getVersion`, `Browser.setDownloadBehavior deny` (events on), browser-level
  `Target.setAutoAttach {waitForDebuggerOnStart, flatten}`.
- Targets: tabs we did not create (popups, `target=_blank`, the initial tab) are refused: Fetch on, every request
  failed, resumed, closed. Frames and workers are auto-attached recursively and paused; with an Interceptor,
  `Fetch.enable` runs before they are resumed, and a target where that fails is closed. At most 64 child targets.
- `Session`: `navigate` (http, https, data:, about:blank only; lifecycle events per loader id; Playwright error texts
  `page.goto: net::ERR_... at <url>` / `page.goto: Timeout <ms>ms exceeded.`), `wait_for_load_state`,
  `wait_for_selector` (visible or attached), `wait_for_text`, `click` (real mouse events at the box centre;
  `not_found` / `not_visible`), `fill` (inputs, textareas, contenteditable, select), `press` (names, one character,
  modifier prefixes), `evaluate` (promises awaited; timeout terminates execution), `title`, `url`, `text`,
  `accessibility_tree`, `screenshot` (viewport or full page up to 16384 px), `console_messages`, `network_requests`,
  `events` (popups closed, downloads refused, dialogs dismissed, targets refused), `set_viewport`,
  `set_color_scheme`, `set_input_files`, `close`, raw `command`. JavaScript dialogs are dismissed automatically; the
  file chooser is intercepted (never blocks).
- Ending: `Browser.close` (1.5 s), then up to 3 s for the process, then SIGKILL to every descendant and the process
  group, reap, wait until no process of the group is listed, remove the folder. `close()` returns true only if the
  folder is gone and no group member remains. The destructor does the same.
- A browser that dies mid-call: every waiting call returns `closed` ("The browser closed unexpectedly.") at once.
  A renderer crash makes that page's calls return `crashed`.
- Exposed pieces for tests: `FrameSplitter`, `parse_incoming`, `parse_key`, `navigable_url`, `launch_arguments`,
  `refused_argument`.

### `astrala/cdp/render.hpp` (src/cdp/render.cpp): port of cpp/helpers/browser.py
- `available(find)` -> `{available, detail, sandbox: {sandbox: true, note: ""}}`; `{available: false, detail}` when
  no browser is found or the process runs as root.
- `render(host, params)`: same params, same result keys as browser.py; `bad_request` "expected a URL"; timeout
  default 25 s clamped to 1..120 s; per-fetch timeout min(15, timeout); ask timeout 20 s; 300 requests, 25 MB total,
  8 MB per response, text 40000 code points (Python's `text[:40000]` after `strip()`), title 300 code points,
  blocked list 50 entries of `url[:200]` or `url[:200] (reason[:200])`; viewport 1280x800; user agent
  `Mozilla/5.0 (Macintosh) AstralaBrowser/1`; unreachable proxy `http://127.0.0.1:9`.
- Every request the page makes is paused (Fetch domain on the page and on every frame/worker target) and asked of
  the core with `ask("fetch", {method, url, headers (lower-case names), body_path, navigation, timeout})`; any error
  is a refusal (`BlockedByClient`). data:, blob:, about: continue locally (Python `route.continue_()`); other
  non-http(s) schemes, service-worker scripts and requests over the limits are refused without asking.
- The core's `body_path` must be a regular file inside the helper's temp folder (canonical parent inside it, opened
  with O_NOFOLLOW); at most 8 MB is read, then the file is removed. Hop-by-hop headers (`_NO_RETURN`) and headers
  with CR/LF/NUL are dropped.

### The `browser` helper program (src/cdp/browser_main.cpp)
`<build>/helpers/browser`, protocol v1 through NP-02's helperkit, `max_workers = 2`, methods `available`, `render`.
feat_helpers' `ProcessHelperHost::program("browser")` already prefers this file over cpp/helpers/browser.py. The
host does not wrap it in sandbox-exec (kSelfSandboxedHelpers): Chromium's own sandbox is on.
Bundle location it looks at: `<dir of the program>/chromium` or `<dir>/../Resources/chromium` (for
`Astrala.app/Contents/Helpers/browser`: `Contents/Resources/chromium`), then the places above.

## Deliberate differences from Python
- Never runs without Chromium's sandbox: as root the tool is unavailable (Python fell back to `--no-sandbox` as root).
- Popups are refused (Python/Playwright let them load through the same route). Service workers are refused by the
  helper (Playwright: `service_workers="block"`).
- The 25 MB total is also checked when a response arrives (concurrent requests), so a render's bytes stay at most
  25 MB + one 8 MB body.
- `available` checks for a browser binary, not for Playwright.
- Blocked entries for a bad core answer say `(HelperError)` (bad body path) or `(ValueError)` (bad status), where
  Python printed the exception type name.

## Files
Created: cpp/include/astrala/cdp/{browser,render}.hpp; cpp/src/cdp/{CMakeLists.txt,core.hpp,core.cpp,find.cpp,
pieces.cpp,session.cpp,render.cpp,browser_main.cpp}; cpp/tests/cdp/{main,pieces_test,session_test,intercept_test,
helper_test,testserver}.cpp, {common,testserver}.hpp; cpp/tests/cdp_broker/{main,broker_test}.cpp; this file.

## Tests (real Chrome 158 headless, loopback test server on 19700-19721; no fake browser needed)
Build lines: `-DASTRALA_ONLY="base;proc;helperkit;cdp"`, `--target test_cdp browser`, folders `cpp/build-np03`
(debug) and `cpp/build-np03-asan` (ASan+UBSan). Release and TSan were not run (lead runs them at assembly).
- `test_cdp`: 24 tests. Debug 24/24, 0 failed checks (about 2.5 min). ASan+UBSan 24/24, 0 sanitizer reports. Zero
  compiler warnings in my files.
  - pieces (6): framing across reads and over the limit, strict message classification, a mutation loop (6000
    fixed-seed byte mutations + truncation at every offset, seed 0x5eed0003cd9), keys, URL schemes, refused
    arguments, Python `text[:n]` / `strip()`.
  - session (8): every operation (waits, click, fill, press, evaluate with exception and endless loop, title, text,
    accessibility tree, console, network list, screenshot viewport/full, viewport, colour scheme, upload, scheme
    refusals, connection-refused error text, alert auto-dismissed). Also: a page that never finishes (Playwright
    timeout text, partial text readable, DOMContentLoaded without load); a page opening 200 tabs (none loads, our
    page still answers); a browser SIGKILLed mid-navigate (returns `closed` within 5 s, folder removed, 0 group
    members); a renderer crash; a 500 MB download refused (less than 200 MB read, nothing large written); unsafe
    launch arguments refused, find_browser fails honestly.
  - intercept (3): with Interceptor + dead proxy, iframes (127.0.0.1, localhost), redirect-to-own iframe, main-frame
    redirect, fetch, XHR, EventSource, beacon, img (also [::1]), CSS @import, prefetch/preconnect, WebSockets (page
    and workers), a dedicated worker, a blob worker, a service worker, a popup and a form post: 0 connections to the
    refused port and 0 to the pages port. Controls: the same page with no guards does connect (WS included), and
    with the interceptor but no proxy, preconnect sockets reach the port.
  - helper (7, the real `browser` program through proc::Helper and a fake core): available/render result shape
    and texts, bad params, every request asked and the own port never connected, limits (40000 code points,
    8 MB of a 500 MB sparse answer, 25 MB total, 300 requests / 50 blocked), body paths outside the folder,
    symlinked, relative or `..` refused and never unlinked, never-answering core (1 s timeout text), Chromium killed
    mid-call (helper answers, group empty, next render works), cancel + shutdown (group empty, temp folder gone).
- `test_cdp_broker` (debug only, `cpp/build-np03-e2e`, adds app, feat_agent, feat_devtools): the helper with the
  REAL `feat_devtools::browser::FetchBroker` and an OwnListeners registry: local mode renders the page while iframe,
  localhost iframe, [::1] image, fetch, WebSocket, worker fetch and redirects to the registered port never connect;
  guarded mode refuses the loopback page itself. 1/1 passed.
- Mutation checks (script `/private/tmp/claude-501/s/597798690409/scratchpad/np03/np03_mutate*.sh`; restore
  proven with cmp, rebuilt, suite rerun): KILLED 15 of 16: dead proxy, page Fetch.enable, child-target
  Fetch.enable (after adding the service-worker assertion), popup closing, body-path containment, O_NOFOLLOW,
  request cap, response cap, total-bytes recheck, service-worker refusal, download deny, sandbox argument refusal,
  navigate scheme check, dialog dismissal, frame size limit. SURVIVED: the per-session refusal of a popup's
  requests (the popup is closed before its first request; closing is the check that holds, killed by M04).
- `~/Library`: no write by the headless browser observed (a run checked with find -newer; the owner's own Chrome,
  running since 08:52, writes there on its own).

## NOT verified / not done
- Release and TSan configurations (lead's assembly). Concurrency was exercised by the tests, not by TSan.
- Through the real server: the server binary was not built; `test_cdp_broker` uses the broker class directly.
- Only Google Chrome 158 was tried; Chromium, Edge, Brave and Playwright layouts are found by path only, untested.
- No external network at all (by rule): https pages, certificate errors and DNS were not exercised.
- `cpp/helpers/browser.py` is NOT deleted: the deletion was refused by the permission classifier in this session.
  The host already prefers `<build>/helpers/browser`.

## Requests
1. Lead: delete `cpp/helpers/browser.py`, and its references in `cpp/tests/feat_helpers/programs_tests/test_programs.py`
   (`test_browser_available_and_bad_requests`, the program list) and `macapp/test_macapp_cpp.py`.
2. NP-07: ship `<build>/helpers/browser` as `Contents/Helpers/browser`; a bundled Chromium, if ever shipped, goes in
   `Contents/Resources/chromium`. No Chromium is bundled today (Python never bundled one).
3. feat_devtools / host: to pin a specific browser, pass `ASTRALA_BROWSER` in the helper's spec env (the host passes
   only PATH, HOME, TMPDIR, LANG, LC_ALL today).
4. Lead: the top-level `scratchpad/mutate.sh` (NP-07 had overwritten my never-run script of that name) was deleted
   by me when I moved to `scratchpad/np03/`. NP-07 may need to recreate it.

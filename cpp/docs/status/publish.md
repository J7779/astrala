# WP-09 publish (feat_publish): status

Library `astrala_feat_publish` (`cpp/src/feat_publish/`, headers `cpp/include/astrala/feat_publish/`). It registers two
features: **publish** (order 50: `astrala/publish.py`, its SCHEMA verbatim, Services::set_publisher) and **lanserve**
(order 109: `astrala/features/lanserve.py`, POLICY `^/api/lanserve(/|$)` admin verbatim). Python references:
`astrala/publish.py`, `astrala/icons.py`, `astrala/lanserve.py`, `astrala/features/lanserve.py`.

## Routes served
- Public (main listener): `OPTIONS /api/pub/{rest:path}`, `OPTIONS /v1/{rest:path}` (registration skipped if WP-10
  owns it), `POST /api/pub/session`, `GET /api/pub/agent`, `POST /api/pub/chat` (SSE or JSON),
  `GET /api/pub/conversations/{cid}`, `POST /api/pub/feedback`, `GET /a/{slug}`, `GET /embed/{slug}`, `GET /icons/{name}`.
- Builder: `GET /api/publish/{agent_id}`, `POST .../publish|rollback|unpublish`, `PUT .../settings|host-tools`,
  `GET|POST .../keys`, `PUT|DELETE .../keys/{key_id}`, `POST .../keys/{key_id}/rotate`, `POST|DELETE .../icon`,
  `GET .../overview`, `GET .../sessions/{sid}`, `DELETE .../sessions`.
- Admin (local mode only, as Python): `GET|PUT /api/lanserve`.
- The LAN listener is its own `http::Server` (tag "lan") with its own router. Only the allow-listed routes exist
  there: hosted page, embed, icons, `/healthz`, `/favicon.ico`, the `/api/pub/*` routes, `POST /v1/chat/completions`
  with a web key, and the 11 static files. Anything else is answered 404 by the gate before any handler. The Host
  header is checked exactly as `HostPolicy`. Cookies, `x-api-key`, forwarded headers and non-web-key Authorization are
  hidden from handlers. The handlers see no principal.
- For other packages: `svc.find<PublishApi>()` exposes `v1_chat(ctx, body)` / `v1_models(ctx)` (publish.py
  hook_chat / hook_models; nullopt when the request has no web key). `svc.find<PublishStore>()` is the store.
  `Services::publisher().authenticate(wk_/ws_)` gives a `Via::web_key` principal.

## Verified against Python
- `tests/feat_publish/fixtures/python.json` (written by `gen_fixtures.py` from the Python modules) covers:
  norm_origin (35 cases), slugify, check_slug, clean_branding, clean_origins, clean_host_tools, fingerprint, run_policy,
  public_sources, utc_day, seconds_to_utc_midnight, icons.sniff, lanserve split_host / clean_name / route_allowed /
  allow_list, and **33 SVG sanitiser cases compared byte-for-byte with ElementTree's output** (including errors).
  All of them are equal.
- Data both ways (`tests/feat_publish/compat.py` + `compat_test.cpp`), all checks pass:
  - Python writes publish, settings, an API key, a page key, a `ws_` and a `wb_` token. C++ authenticates the key and
    the session token, unsigns the boot token, refuses the boot token as a credential, reads slug and branding, and
    gets the same fingerprint and "not dirty".
  - C++ then publishes version 2, creates a key and signs `ws_`/`wb_` tokens. Python authenticates all of them and
    reads version 2.

  Commands:

  ```
  ASTRALA_DATA=$D/data .venv/bin/python -I cpp/tests/feat_publish/compat.py py $D/folder
  ASTRALA_PUB_COMPAT=$D/folder cpp/build-wp09/src/feat_publish/test_feat_publish
  ASTRALA_DATA=$D/data .venv/bin/python -I cpp/tests/feat_publish/compat.py check $D/folder
  ```

  Here `D=.test-data/cpp-wp09/compat`.

## Tests (`test_feat_publish`, 40 tests: conformance, refusals, icons/SVG, LAN, compat, /v1 streaming)
- Debug (`cpp/build-wp09`): 40 tests, 0 failed checks.
- ASan+UBSan (`cpp/build-wp09-asan`, includes the 4000-case fixed-seed SVG mutation loop): 40 tests, 0 failed.
- Release (`cpp/build-wp09-rel`): 40 tests, 0 failed.
- TSan (`cpp/build-wp09-tsan`): 40 tests, 0 failed, no reports.
- Zero warnings (`-Werror`) in all four.

Configured with:

```
-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;docs;media;app;server;feat_auth;feat_publish"
```

The raster path runs through the sandboxed probe with `ASTRALA_MEDIA_PROBE=<build>/src/media/astrala-media-probe`.

### Refusal tests that fail when their check is removed
Checked with a source-mutation script. All of these mutations were detected:
- **Kinds:** the API-only kind check (a page or widget key with a known secret is still 401).
- **Binding:** the end-user binding of conversations, and a session without an end user.
- **Throttles:** the per-address failure block, the per-key rate limit, and quotas.
- **Origins:** the session-creation Origin check, and the key's origin list.
- **Ownership:** the `editable()` check, across a 16-route table with two builders.
- **Going offline:** "not published / disabled" in `usable()`, for reading and feedback after unpublish.
- **LAN:** the Host check and the allow-list.
- **One model per key:** the one-model-name check on `/v1`.
- **Hidden output:** the dropped system role on `/v1`, hidden thinking, and the generic error text.
- **Framing:** widget `frame-ancestors`.
- **SVG:** the element and attribute allow-lists.

- **Token lifetime:** the 12-hour cap inside `sign()` (`sign_caps_every_lifetime_at_twelve_hours`, added 2026-12-09).
- **lanserve:** `main_port` from `listen_info()` (a forged Host naming another port changes nothing).
- **/v1 streaming:** the final `data: [DONE]` (whole byte stream pinned).

Not detected by itself: removing `inner_->request_stop()` in the /v1 stream wrapper. Destroying the inner turn stream
stops it too, so the agent run is still stopped; the client-gone test checks that the run is stopped.

The other covered refusals:
- keys shown once and stored as sha256;
- rotation voids the old secret at once;
- the boot token is not a session;
- a session cannot mint sessions;
- a forged session is refused;
- injected `system`, `tools`, `settings`, `_policy` and `_agent` are ignored;
- host tools are admin-only (403);
- disable, unpublish, owner-disabled and agent-delete take effect for live sessions;
- the page CSP has a fresh nonce per response that matches the script nonce, with `frame-ancestors 'none'` and DENY;
- the embed frame lists exactly the key's origins;
- no reflected markup, and branding is escaped;
- icons are checked by content, and the serving headers are set (CSP `default-src 'none'`, nosniff).

## Python HTTP tests against the binary
Binary: `cpp/build-wp09-sub/src/server/astrala-server`, Release, built with:

```
ASTRALA_ONLY=...;feat_auth;feat_publish;feat_agent;feat_chats;feat_providers
```

Command:

```
PYTHONPATH=<scratch>/plug ASTRALA_SERVER_BIN=<binary> .venv/bin/python -m pytest <file> -q -p no:cacheprovider -p wp09ports
```

`wp09ports` is a 20-line scratch pytest plugin. It makes `harness.free_port` hand out 18960–18999 only, so this run
kept to the WP-09 port range.

| File | Result | What fails and why |
|---|---|---|
| `tests/integration/test_publish.py` | 13 passed, 3 failed (2026-12-09) | The 3 are waiting for feat_apicompat: `/v1/models` and `/v1/chat/completions` on the main port answer 405 (no route yet). `test_host_tools_need_an_admin` now passes. |
| `tests/integration/test_publish_smoke.py` | 6 passed, 1 failed | Waiting for feat_apicompat (`/v1` on the main port). |
| `tests/integration/test_lanserve.py` | 6 passed, 1 failed (2026-12-09) | Failed: `test_loopback_owner_works_without_a_key_on_the_main_listener`, waiting for feat_apicompat (`/v1` on the main port). `test_real_lan_address` passes (1.6 s); see Changes. |
| `tests/security/test_pentest.py -k "pt2 or pt4"` (the web-key parts) | 17 passed | — |
| `tests/ui/test_ui_publish.py` | 1 passed, 1 failed | Console 404s from the app shell (`/sw.js` and other packages' `/api` routes) in a subset build. Waiting for feat_appmgmt and the other packages. |
| `tests/ui/test_ui_lanserve.py` | 2 failed | Same app-shell 404s. |

A full build of every package currently fails in feat_appmgmt and feat_dataops (other builders' work in progress).

## Deliberate differences from Python
- **The SVG reader is our own strict XML parser, not expat.** It produces identical output and errors on all 33
  fixtures. Unknown entities, DOCTYPE and processing instructions are refused before parsing, as Python does. Python
  caps nesting at 48 after parsing; the C++ parser also refuses depth above 256 while parsing (no recursion blow-up).
- **Regex `$`.** Python's `$` lets one trailing `\n` through SLUG, END_USER and TOOL_NAME; C++ refuses it (stricter).
- **Unicode `lower()`.** Exotic cases such as the Kelvin sign are not folded as Python folds them.
- **lanserve: an explicit `--token` with a loopback `--host` is detected through `request_flags(ctx).token_ok`.**
  `ListenInfo` carries mode, host and port but, by design, nothing about the token. In token mode every request
  presents it, so the answer is the same as Python's `ARGS.token`.
- **The core's `LanGate` is provided but has no policy.** The core never binds a "lan" listener, so it answers false.
  The LAN listener applies its own gate.
- **Webhook token guessing (`/api/pub/hooks`) is not here.** It belongs to feat_actions.

## Stubs
- None in feat_publish. Without feat_agent in the build, every published turn answers 503 "The agent loop is not available in this build."

## Requests for the lead
Requests 1–3 of the first report are done (core `listen_info()`, the raw SSE writer, and feat_agent
`policy_as_given` / kind "pub"). What remains is the WP-10 hand-off below.

## What feat_apicompat (WP-10) must call
Both calls are on `PublishApi`. Get it with `svc.find<feat_publish::PublishApi>()`. It is null when feat_publish is
not in the build; then behave as if there is no web key. This mirrors Python's `services.v1_hooks["chat"/"models"]`
(`hook_chat`, `hook_models`).

- **`std::optional<app::HandlerResult> v1_chat(app::Context& ctx, const Json& body)`**
  - Call it first in `POST /v1/chat/completions` with the parsed JSON object body. Register the route with
    `RouteOptions{.stream = true}`, so the streamed answer can be returned.
  - `std::nullopt`: the request presents no `wk_`/`ws_` bearer token (`PublishApi::has_web_token(ctx)` is false).
    Carry on with the normal `/v1` path.
  - Otherwise, return the value **unchanged**. Every web-key limit, counter, CORS header and error shape is already in
    it.
  - **Errors:** an `HttpError` in OpenAI shape, `{"error": {"message", "type", "code"}}`, with the publish status
    (401/403/404/409/413/429/502) and the CORS headers.
  - **`stream` false or absent:** a `JsonReply` `chat.completion`
    `{id: "chatcmpl-<24 hex>", object, created, model: <slug>, choices: [{index 0, message {role assistant, content}, finish_reason "stop"}], usage}`,
    with headers `X-Conversation-Id` plus CORS.
  - **`stream: true`:** a `StreamReply` with `raw = true` and `idle_ping = true`. It carries the headers
    `Cache-Control: no-cache`, `X-Accel-Buffering: no`, `X-Conversation-Id` and CORS. Its frames, in order:
    - `data: {chunk with delta {"role":"assistant","content":""}}`;
    - one `data: {chunk with delta {"content": text}}` per text event;
    - `data: {"error": {"message": <generic>, "type": "server_error", "code": "agent_error"}}` if the run fails;
    - `data: {chunk with delta {} and finish_reason "stop", plus "usage"}`;
    - `data: [DONE]`;
    - `: ping` while idle (15 s).

    Chunks are `{"id", "object": "chat.completion.chunk", "created", "model", "choices": [{"index": 0, "delta", "finish_reason"}]}`,
    written with Python's `json.dumps(ensure_ascii=False)` spacing. The byte stream is identical to Python's.
    Stopping the stream, because the client went away, stops the turn and the agent run. The request is counted
    before the stream starts, as in Python.
- **`std::optional<app::HandlerResult> v1_models(app::Context& ctx)`**
  - Call it first in `GET /v1/models`. `std::nullopt` means there is no web token.
  - Otherwise it returns `{"object": "list", "data": [{"id": <slug>, "object": "model", "owned_by": "astrala", "created": <updated>}]}`
    with CORS headers, or the OpenAI-shaped error.
- **CORS preflight:** for `OPTIONS /v1/*`, feat_publish has no hook. In Python the preflight is answered by the
  server's CORS layer, not by publish.py. Whoever owns `/v1` should keep that behaviour; I have not verified it in C++.
- **Test seam:** `cpp/tests/feat_publish/fakes.hpp` registers exactly this hand-off on `/v1/chat/completions`, as an
  example.

## Changes since the first report (2026-12-09)
1. **Web-key `/v1` streaming**
   - Implemented in `routes.cpp` (`OpenAiStream`, wrapping the public turn stream) with `StreamReply::raw` and
     `sse_raw_event`. The LAN listener's writer honours `raw` and pings only after 15 s idle.
   - Same limits and counters as the JSON path: everything runs before the stream starts, then `charge()`.
   - Tests (`v1stream_test.cpp`):
     - the whole byte stream;
     - quota, rate, origin, model, message cap, last-role check and end-user binding, all while streaming;
     - client gone mid-stream: the run is stopped, the request stays counted, and nothing is left busy.
   - Compared with Python: the same streamed request through the LAN listener against the Python server and the C++
     binary, both with the fake ollama backend. Status, content type, `Cache-Control` and `X-Accel-Buffering` are
     equal. The body is byte-identical after normalising the random id and `created`: 7 frames, then `[DONE]`.
2. **lanserve uses `Services::listen_info()`**
   - `main_port` is the bound port, or the configured one before listening.
   - Server mode and host now also come from `listen_info()`.
   - The Host check on the LAN listener is unchanged (Python's).
   - Test `lanserve_reports_listen_info_not_the_host_header`:
     - a Host header naming another port changes neither `main_port` nor the "Astrala's own port" refusal;
     - on the LAN listener a forged Host is refused with "Unexpected Host header.";
     - a valid Host with a foreign Origin is refused, so a forged Host cannot make an origin "same origin".
3. **The `sign()` 12-hour cap is pinned** by `sign_caps_every_lifetime_at_twelve_hours` (30 days and 1e12 s are both
   cut to 12 h). The mutation check now detects its removal.
4. **Host tools:** no change on this side. feat_agent's `start_run` now treats kind "pub" as `policy_as_given`, and
   `tests/integration/test_publish.py::test_host_tools_need_an_admin` passes against the subset binary.
5. **`test_real_lan_address`:** one targeted check, with the LAN listener enabled on 192.168.1.126 (en0) port 18963.
   - `lsof` shows `astrala-s ... TCP 192.168.1.126:18963 (LISTEN)`.
   - A TCP connect from this machine to that address took 0.002 s, and `GET /healthz` answered `HTTP/1.1 200 OK`.
   - The test itself then passed (1.6 s).
   - No system or firewall setting was touched, and no dialog was answered.
   - The earlier timeout did not reproduce, so its cause is not proven. Most likely it was a one-time macOS
     incoming-connection prompt for a newly built unsigned binary, or load on the machine at the time.
6. **The WP-10 hand-off** is listed above under "What feat_apicompat (WP-10) must call".
7. **2026-12-09, core item 35 (made by WP-01, the only change in this package): the LAN listener is declared to the
   guarded clients' own-listener registry while it runs.** `LanServer::start` calls `app::register_own_listener`
   (cpp/include/astrala/app/pipeline.hpp) before the socket can serve, with the port the system picked when the port
   is 0. `stop_locked` removes the registration once the socket is closed. If the port cannot be declared, the
   listener does not start, with the existing text "The network listener did not start.". `bound()` now reports
   the bound port, which differs from before only for port 0. Python: netguard reads `LanServer.bound`. Tests:
   tests/feat_publish/lan_registry_test.cpp, `lan_listener_is_an_own_listener_while_it_runs` and
   `lanserve_switch_declares_and_removes`.

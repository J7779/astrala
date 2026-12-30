# Astrala architecture

Astrala is one native C++ process, `astrala-server`, that serves the web UI (`static/`, plain ES modules, no build
step) and owns everything else: accounts and sessions, the request pipeline and its security checks, the model list,
the agent loop, tools, knowledge bases, generation jobs and the database. Models run in a second program,
`astrala-engine`, started as sandboxed child processes. Nothing is written in Python. The detailed design (request
pipeline order, Services, feature modules, TLS, data-folder compatibility, test strategy) is in
[cpp/docs/ARCHITECTURE.md](../cpp/docs/ARCHITECTURE.md); it names the Python modules each part was ported from, which
were the specification during the port and are no longer in the repository.

```
browser (static/, ES modules)
   │  JSON + server-sent events (+ WebSocket for the terminal)
astrala-server ── http (own HTTP/1.1 server) · tls (Network.framework) · app (pipeline, policy table, Services)
   ├─ feature libraries (feat_*): each registers its policy rows, schema steps, routes and lifecycle hooks
   │     feat_agent ─ agent loop, tools, subagents, topics      feat_providers ─ scheduler, OpenAI / Ollama / pools
   │     feat_localmodels ─ llama.cpp children, models.ini      feat_knowledge ─ chunking, BM25 / dense / hybrid
   │     feat_imagegen ─ images and video (sd-cli children)     feat_audio3d ─ music (acestep) and speech to text
   │     feat_auth / feat_authx ─ accounts, SSO, keys           feat_apicompat ─ /v1, /v1/messages, /ollama
   │     feat_chats, feat_publish, feat_mcp, feat_actions, feat_flows, feat_runs, feat_workspace, feat_devtools, ...
   ├─ helper programs (Contents/Helpers): interpreter, custom_tool (JavaScript), template, browser (headless Chromium)
   │     one sandboxed process per job, helper protocol v1 (cpp/docs/HELPER_PROTOCOL.md)
   └─ astrala-engine <tool> ...: llama-server, whisper-server/-cli, sd-cli/-server, ace-* (engines/MANIFEST.md)
         started on demand, loopback only with a per-launch key, Seatbelt profile, a guardian that stops it if the
         server dies, stopped when idle
```

## Libraries

Every folder `cpp/src/<lib>/` is one static library `astrala_<lib>` (namespace `astrala::<lib>`), with its public
headers in `cpp/include/astrala/<lib>/` and its tests in `cpp/tests/<lib>/`.

| Layer | Libraries |
| --- | --- |
| Foundation | `base` (JSON, TOML, text, files, logging), `crypto`, `db` (SQLite), `textlib` (regex, page templates, diff, glob), `jinja` (model chat templates), `docs` (zip, XML/HTML, document text), `media` (image, audio, WebM, GLB), `platform` (paths, engine lookup), `proc` (child processes, guardian, sandbox, helper protocol), `netclient` (outbound HTTP with the SSRF guard), `http`, `tls`, `ws`, `cdp`, `license` |
| Application | `app` (configuration, `Services`, request pipeline, policy table, run registry and SSE), `server` (main, command line) |
| Features | `feat_*` (see the diagram), each a feature module with policy, schema, routes and lifecycle (`cpp/include/astrala/app/feature.hpp`) |
| Programs | `engine` (astrala-engine), `helperkit` (the helper programs), `clitools` (`astrala`, `astrala-mcp-stdio`), `buildtools` (`astrala-pack`, licence and update-feed tools), `tools` |
| Tests only | `http_suite` (the harness that drives the real server; security, integration and deployment suites) and `cpp/tests/ui_suite` (browser tests over the DevTools protocol) |

## Where things live

- **Program files**: the folder given by `--root` / `ASTRALA_ROOT` (the checkout in development,
  `Astrala.app/Contents/Resources/app` in the app): `static/` and `resources/` (`templates/` for the server-rendered
  pages, `agent_templates/`, `update_feed.json`, `license_keys.json`).
- **Data**: `ASTRALA_DATA`, default `~/Library/Application Support/Astrala`: the SQLite database, settings, models
  (`models/hub`, Hugging Face layout), agents, uploads, generated media, logs, backups (README, "The data folder").
- **Engines**: `astrala-engine` is looked up in `$ASTRALA_ENGINES_DIR`, then `<data>/engines`, then the app bundle,
  then `engines/build/bin` in a checkout; only regular, non-symlinked executables owned by the user or root.

## Web interface

`static/` is plain ES modules loaded as they are: no framework, no build step, no inline scripts (strict CSP).

| Module | Holds |
| --- | --- |
| `js/core.js`, `js/ui.js` | DOM helpers, `api()`, the event bus and shared state; Material 3 controls (dialog, menu, switch, field, ...) |
| `js/app.js` | The shell: router, navigation, theme, shortcuts, start-up |
| `js/prefs.js` | The account's preferences (`P`, `savePrefs()`): state only, so any module may import it. Stored by `/api/appx/prefs`; `appx-boot.js` applies a copy cached in the browser before first paint |
| `js/mode.js` | Simple and Advanced mode |
| `js/pages/<page>.js` | One module per page, loaded when first opened (`mount`, `show`, `hide`). A page that does several things keeps its parts in `js/pages/<page>/`, and `<page>.js` stays the entry |
| `js/settings.js`, `js/settings/*.js` | The Settings dialog and one module per section |

**Simple and Advanced mode.** Simple is the default; Settings → Advanced mode shows every control. The choice is the
preference `advanced`, kept per account, and is shown on `<html data-mode>`. The rules:

1. The mode decides what is shown, never what is stored or sent. A hidden control whose value differs from its default
   and affects behaviour stays visible, or is summed up in a line that opens it.
2. Permission modes, approvals, errors, confirmations and security, cost or data-loss notices are never hidden.
3. Links, slash commands, palette entries and shortcuts to advanced things work in both modes.
4. An open view redraws on the `mode` event and keeps unsaved input.

To add an advanced-only control, build it with `advancedOnly(() => node, force)`, where `force` is true while its value
is not the default, inside a function the view calls again from `on('mode', ...)`; drop that listener with the view if the
view is temporary. For static markup use the classes `adv-only` and `simple-only`. Prefer one "More options" per view.

The browser tests (`cpp/tests/ui_suite`) run with accounts in Advanced mode, so a new advanced control needs nothing
special there; `mode_ui_test.cpp` covers Simple mode and the switch, on servers started with `AccountMode::fresh`.

## Principles

- C++26 (Apple clang 21), macOS system libraries only; the four engines are the only third-party code and run as
  separate processes, never linked into the server.
- Hardened compile and link flags for every target (`cpp/cmake/Hardening.cmake`); RAII, `Result<T>` errors, no
  exceptions for control flow, every input length checked against a named limit before allocation.
- Only data-only model formats are loaded (GGUF, safetensors after a header check); no remote code.
- Every child process (engines, helpers, git, MCP stdio servers) gets an argument vector (never a shell string), a
  scrubbed environment and, where it runs untrusted input, a Seatbelt profile.

# Package `engines` — Settings → About & open source (component updates: maintainer tools only)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## Product behaviour (since the `appupdate` package)
Astrala is sold as one app: its components ship inside it and are updated by shipping a new Astrala build; the one
user-facing update check is Settings → Updates (`docs/status/appupdate.md`).
- **Default (every build, incl. the Mac app):** Settings → **About & open source** (section id still `engines`) shows the
  read-only attribution list — name, purpose, licence, repository link, installed version — with search. No per-component
  check, no version picker, no install/update, no "update available", no requests to PyPI/GitHub for versions.
  `GET /api/engines` returns only those fields (+ `maintainer: false`, `llama` first-run state).
- **Maintainer switch:** `engines.maintainer()` is true only with `ASTRALA_MAINTAINER=1` in a source checkout (`.git`
  present) and never with `ASTRALA_BUNDLED=1`. Then the old tools come back under a "Maintainer tools" disclosure
  (check, preview, install, runtime picker, history, restart) — for bumping components before a release. Without it
  `/api/engines/check`, `/preview`, `/install`, `/runtime`, `/job`, `/job/events`, `/history` answer **404** with
  "Component updates are not part of this build: … updated together with it (Settings > Updates)."
- **Kept for everyone:** `GET /api/engines`, `GET /api/engines/boot`, `POST /api/engines/restart` (admin, and
  `policy()`: server mode needs `[updates] allow = true`, never in a container — unchanged).
- **First-run llama.cpp:** how engines reach a fresh machine today —
  - source checkout: `bin/llama` is in the repository (build 12970); nothing to install.
  - Mac app built with `--with-engines`: `bin/` and `engines/` are copied into the bundle; nothing to install.
  - Mac app built **without** it: no llama.cpp at all (runtimes go to `ASTRALA_ENGINES_RUNTIMES`, set by the app to
    the support folder). Until now the only way in was the Engines page's runtime install, which is now a maintainer
    tool. Kept path: `POST /api/engines/setup-llama` (admin + `policy()`, same gate as the image engine's setup)
    installs the **pinned** release `engines.LLAMA_PIN = "b13093"` from `ggml-org/llama.cpp` (asked by tag; the
    archive's SHA-256 must equal GitHub's published digest, as before; safe extraction; `--version` must answer) and
    selects it. `GET /api/engines/setup-llama` reports `available` (any llama.cpp program `presets.llama_binary()`
    would use), the pin, and the job. The About section shows an "Install llama.cpp b13093" card only when
    nothing is available.
  - stable-diffusion.cpp and the 3D engine are installed from the Create page setup cards (`/api/imagegen/setup`,
    `/api/threed/setup`: pinned release + checksum, gated by `engines.policy()`); those routes do not depend on the
    routes turned off here and are unchanged.

## What exists (maintainer tools)
- `astrala/engines.py` — registry, version checks, pip jobs with snapshot + automatic rollback, llama.cpp runtime
  download/verify/select, safe archive extraction, self-restart.
- `astrala/features/engines.py` — routes (all admin-only), `engine_history` table, audit rows.
- `static/js/settings/engines.js`, `static/css/engines.css` — the Settings section.
- Tests: `tests/unit/test_engines.py`, `tests/integration/test_engines_server.py`, `tests/ui/test_ui_engines.py`,
  fake index `tests/engines_fake_index.py`.

### Registry (`engines.REGISTRY`)
33 components, each with name, one-line purpose, kind, license, repo URL, how the installed version is read and where
newer versions are listed: MLX, mlx-lm, mlx-vlm, mlx-audio, llama.cpp runtime (`bin/llama --version`),
huggingface_hub, transformers, tokenizers, safetensors, numpy, FastAPI, Starlette, Uvicorn, HTTPX, Jinja, cryptography,
PyJWT, MCP SDK, ddgs, pypdf, Pillow, regex (every pin in `requirements.txt` is covered — a unit test enforces it),
all-MiniLM-L6-v2, Mermaid and KaTeX (versions from `static/vendor/*/VERSION`), the four vendored fonts (no version
recorded), Python, Ollama (`/api/version`) and LM Studio ("running" via `/v1/models`; link only).
Python packages are listed from the PyPI JSON API (stable, not yanked, matching this Python); llama.cpp, Mermaid,
KaTeX and Ollama from the GitHub Releases API. Only pip packages and the llama.cpp runtime can be changed.

**Extension point** — other packages add a component at import time:
```python
from astrala import engines
engines.register(engines.Component("sdcpp", "stable-diffusion.cpp", "…", "Model runtimes", "MIT",
    "https://github.com/leejet/stable-diffusion.cpp", source="pip:<dist>" | "llama" | "vendor:<dir>" | "app:<provider>" | ...,
    index="pypi:<dist>" | "github:<owner>/<repo>" | "", updatable=False, import_name="..."))
```
`register` validates the id, kind, distribution name and repository. (The imagegen package already uses it.)

### Safety
- Admin-only (`POLICY` `^/api/engines(/|$)` → admin). Changing anything (preview, install, runtime, restart) is also
  gated by `engines.policy()`: off in server mode unless `[updates] allow = true` in astrala.toml (read from
  `cfg.updates` when config.py has it, else straight from the TOML file); always off in a container (`/.dockerenv`,
  `ASTRALA_CONTAINER`, `container`, `KUBERNETES_SERVICE_HOST`) — the page then shows versions and links only.
- A request names only a registry id and a version; the version must be in the list the index returned. No package
  name, URL or path is accepted from the body.
- Outbound: https only to pypi.org, files.pythonhosted.org, api.github.com, github.com, objects/release-assets.githubusercontent.com;
  every redirect hop re-checked and resolved through `netguard.resolve_public`; 20 s timeouts; 12 MB JSON / 400 MB asset caps;
  proxies from the environment ignored; GitHub rate limit and offline turned into readable messages; results cached 10 min.
- pip runs as `[python, "-m", "pip", ...]` (no shell), `--only-binary=:all:` (no setup.py runs), `--index-url` pinned,
  `PIP_*`/`PYTHON*` environment dropped. Flow: preview (`pip install --dry-run --report`, core packages flagged and
  must be confirmed) → `pip freeze` snapshot (kept in `data/runtime/engines/`) → install `name==version` → import
  self-test in a fresh `python -I` → on failure uninstall what was added and reinstall the frozen versions
  (`--no-deps`), self-test again, report `rolled_back` (or `failed` if the snapshot could not be fully restored).
  One job at a time; progress streamed over SSE; history in `engine_history` (who, when, from → to, result).
- llama.cpp: releases of `ggml-org/llama.cpp` (all published as "pre-release"; drafts skipped) with a
  `-bin-macos-arm64.(zip|tar.gz)` asset; SHA-256 checked against GitHub's `digest`; extraction refuses absolute paths,
  `..`, links leaving the folder, devices, > 2 GB; `--version` must answer; installed to `bin/runtimes/<tag>/`.
  The selection is written to `data/runtime/llama-runtime.json`; `engines.selected_llama_command()` returns
  `[bin/runtimes/<tag>/llama, "serve"]` (upstream ships the same unified `llama` program) or `None` for bundled.
  The UI says upstream may not accept every bundled-build flag (draft-mtp).
- Restart: `POST /api/engines/restart` sets the running `uvicorn.Server.should_exit` (found via `gc`), so the normal
  lifespan shutdown stops models and child processes; an `atexit` hook then `os.execv`s the same interpreter with
  `sys.orig_argv` (same pid — works under start.command's `exec` and under a supervisor). `BOOT_ID`/`STARTED`
  are exposed at `GET /api/engines/boot`; the UI polls it and reconnects.
- Every action writes an `audit_log` row (`tool = engines.<action>`, `source = engines`).

Test seams (environment only, documented in the module): `ASTRALA_ENGINES_FAKE_INDEX` (only `http://127.0.0.1:<port>`
is honoured), `ASTRALA_ENGINES_PYTHON` (throwaway venv), `ASTRALA_ENGINES_RUNTIMES`.

## How it was tested
After the change (2026-12-09):
- `tests/unit/test_engines.py` — 52 passed (the 48 below + maintainer switch incl. bundled/".git"/value; all 7
  update routes 404 by default and the list carries only attribution fields; routes reachable with the switch;
  pinned llama.cpp setup: only the pinned tag is requested, digest mismatch refused and nothing selected, missing
  asset refused, success selects it, second call answers `already`).
- `tests/integration/test_engines_server.py` — 9 passed: the 8 below run with `ASTRALA_MAINTAINER=1`, plus the pinned
  setup on a server without the switch (fake index, pin b7000 through the test seam): check → 404, setup → done,
  runtime unpacked, second call `already`. Default-off routes and roles also in `test_appupdate_server.py`.
- `tests/ui/test_ui_engines.py` — 5 passed: read-only section at 1280/390 × light/dark (heading "About & open
  source", no Check/Install/Restart button, no picker/chip/disclosure, licence shown, link noopener, search, no
  overflow at 390); with the switch: the list stays read-only until "Maintainer tools" is opened, then the old flow
  (check, preview, install with progress, update-available chip, restart) passes as before.

Before the change:
- `tests/unit/test_engines.py` — 48 passed: PyPI/GitHub parsing (yanked, pre-release, requires-python, asset + digest,
  tag prefixes), version validation (injection strings), `newer`, `register` validation, registry ⊇ requirements.txt,
  allow-list (8 refusals incl. http, foreign host, port, credentials, look-alike host, loopback, metadata IP), redirect to a
  foreign host refused, size cap, rate-limit message, fake-index loopback-only, policy (local / container / server
  ± `[updates] allow`), routes admin-only, fake-pip preview with core flag, unlisted version / link-only / unknown id,
  core confirmation, install + downgrade, failed self-test → rollback (uninstall added, reinstall frozen pins), one job
  at a time, zip traversal ×5, zip symlink escapes, good zip with internal dylib symlink, tar symlink/device/`..`,
  runtime job (digest mismatch refused and cleaned up; success; select; bad tags).
- `tests/integration/test_engines_server.py` — 8 passed (harness servers, fake index, throwaway venv
  `.test-data/engines-venv`): list; check; real installs 1.0.0 → 2.0.0 (SSE stream followed to `done`) → downgrade 1.0.0;
  broken 3.0.0 → `rolled_back`, venv still 1.0.0, history; llama.cpp runtime from the fake GitHub release (SHA-256
  verified, unpacked, selected, bad tag refused); audit rows; **real restart** (boot id and start time change, same pid,
  serves again); server mode: user/builder/anonymous refused, admin sees `can_change=false` and gets 403 on
  install/restart/runtime; with `[updates] allow = true` admin may, user may not.
- `tests/ui/test_ui_engines.py` — 5 passed: section at 1280/390 × light/dark (groups, GitHub link with noopener,
  search, no sideways overflow at 390), Check → "3.0.0" listed, preview dialog, install with live progress → done,
  "Update available" chip, Restart now → "Astrala restarted." and the section reloads; no console errors (network errors
  during the restart window excluded).
- Manually, once: real PyPI check + `pip install --dry-run` against the project `.venv` (ddgs 9.16.1 → 9.16.0 preview;
  nothing installed); real GitHub check of llama.cpp and a real download of b13093 (17 MB) into a scratch folder under
  `.test-data/` — SHA-256 verified, unpacked, `--version` answered `1.1.1-dev (build 13093)`; folder deleted afterwards.

## Not done / not verified
- The pinned llama.cpp install was tested against the fake index only (no download now); b13093 was downloaded and
  verified once earlier (below). The first-run card was not shown in a browser test (the checkout has `bin/llama`).
- The attribution list is admin-only like before (route policy); ordinary accounts in server mode do not see it.
- The selected runtime is not used by the llama.cpp provider until `presets.llama_binary()` honours it (request below).
- Restart verified with `python server.py` under the harness; not run under `start.command` or launchd/systemd.
- Container switch tested in unit tests only. No cancel button for a running job.
- Pre-release Python versions are not offered. Fonts have no recorded version. LM Studio reports only "running".
- Rollback reinstalls from the index (pip's cache usually has the files); offline it can end `failed` — the snapshot file
  stays in `data/runtime/engines/` for a manual `pip install -r`.
- Allow-listed hosts are resolved and checked by netguard but the connection is made by name (no IP pinning).

## Routes (all minimum role admin)
Always: `GET /api/engines` (read-only list), `GET /api/engines/boot`, `POST /api/engines/restart` (+ policy),
`GET|POST /api/engines/setup-llama` (POST + policy).
Maintainer switch only (else 404): `POST /api/engines/check`, `POST /api/engines/preview`, `POST /api/engines/install`,
`GET /api/engines/job`, `GET /api/engines/job/events` (SSE), `GET /api/engines/history`, `POST /api/engines/runtime`.

## Dependencies
None new. Uses `packaging` (already installed as a dependency of huggingface_hub/transformers; not pinned in requirements.txt).

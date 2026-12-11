# Status: macapp (menu bar app and .dmg)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Date: 2026-12-09. Built and run on this Mac (Apple silicon, macOS 27.2, Swift 6.4.2, Python 3.14.10 from python.org).

## What works, and how it was verified

| Item | Verified by | Result |
|---|---|---|
| Build: `.venv/bin/python tools/build_macapp.py` | run 6 times, re-runnable (cleans `dist/.build`, replaces old outputs) | ~63 s; `dist/Astrala.app` **1.1 GB**, `dist/Astrala-3.0.0.dmg` **319 MB** (ULFO/lzfse) |
| Runtime: python.org framework Python copied into `Contents/Resources/python`, arm64-thinned, relinked with `install_name_tool` to `@loader_path` | build step "import check" with the bundled Python and a clean env; `test_bundled_python_imports_heavy_packages` | `sys.prefix` and `mlx` load from inside the bundle; mlx 0.32.5, OpenSSL 3.5.9 from the bundle; `pip check` clean |
| Packages: 85 distributions from `.venv` (dev-only pytest/playwright and their exclusive deps left out), lock written to `Contents/Resources/app/requirements.lock` | build output; unit test `test_select_distributions_drops_dev_only` | mlx, mlx-lm, mlx-vlm, mlx-audio, fastapi, … included |
| No absolute paths to the checkout / home; no foreign load commands | build step (fails the build otherwise); unit test of the scanner | 0 hits for the builder's home folder; 146 files hold third-party build-path strings (`/Users/runner/work/…`, `/Users/nad/build_macos_installer…` from the python.org build, examples like `/Users/me/code/project` in `static/js`), listed in `dist/.build/path-scan.json`, never opened |
| Signing: ad-hoc, hardened runtime, inside-out (371 items) | `codesign --verify --deep --strict` in the build and in the test on the copy from the dmg | ok. `spctl --assess --type execute`: **rejected** (expected for ad-hoc) |
| .dmg: volume "Astrala", `Astrala.app` + `Applications` → `/Applications` | build mounts it read-only, checks contents and signature, detaches | ok |
| Menu bar app runs from a copy outside `dist/` (copied out of the mounted dmg to `.test-data/macapp-run/Applications/`, made read-only with `chmod -R a-w`) | `tests/integration/test_macapp_bundle.py` (5 tests) | **5 passed** |
| Status item appears | app reports `statusItem.isVisible`, button window, template image, VoiceOver label ("Astrala, Astrala is running on …") in its test state file. System Events scripting was tried and refused ("osascript is not allowed assistive access", -1719) | ok via the app's own report |
| Server child answers `/healthz`, `/` and `/static/brand/icon.svg` | integration test | ok |
| Child runs from inside the copied bundle | `ps -o command` = `<copy>/Contents/Resources/python/bin/python3.14 -s -E -B <copy>/Contents/Resources/app/server.py --host 127.0.0.1 --port N --no-load`; own process group (pgid = pid); no `.venv`, no token | ok |
| Stop / Start (test signals SIGUSR1/SIGUSR2) | integration test | ok; port closed after Stop |
| No orphans: a `sleep 300` started through `/api/devtools/term` (own session, like llama-server/sd-cli) | killed by Stop; after Quit no process of the server tree is alive | ok |
| The web UI's own restart (`POST /api/engines/restart`, execv in place) | same pid comes back with a new boot id, flags `-s -E -B` kept, the app shows running again | ok |
| Second launch with the same data folder | exits 0 at once, logs "already running", the first server is untouched | ok |
| Port used by another program | test holds a listening socket; the app shows "Port N is used by another program" + "Choose Another Port…", starts nothing, the socket is untouched | ok |
| Crash handling | SIGKILL the server 3 times → "restarting (n of 3)" and back to running each time; 4th → "Stopped unexpectedly — see log", stays stopped, notification logged | ok |
| Quit | SIGTERM to the app → server stopped (SIGTERM, server exits in < 1 s), app exits 0 | ok |
| Unit tests `tests/unit/test_macapp_build.py` | 23 tests (version parsing, plist, wheel tags, lock, dist selection, path scanner, Mach-O detection, arguments, `--help`, static security checks on the Swift sources) | **23 passed** |
| `--with-engines` | built once to `.test-data/macapp-build-engines` (deleted afterwards) | ok: engines/ 294 MB copied without `engines/*/venv`, app 1.4 GB, signature verifies |
| `tests/unit` (whole suite, once at the end) | `.venv/bin/python -m pytest tests/unit -q -x` | all passed |

## Runtime approach and why

(a) python-build-standalone was the first choice, but this machine has no network access in this session
(`curl: Could not resolve host: api.github.com` / `pypi.org`), so nothing was downloaded. (b) works: the python.org
framework build that `.venv` is based on is copied, its real interpreter (`Resources/Python.app/Contents/MacOS/Python`;
the framework's `bin/python3.14` is only a launcher) becomes `bin/python3.14`, every `/Library/Frameworks/Python.framework/…`
load command is rewritten to `@loader_path/…`, and `sys.prefix` is computed from the bundle location. The `.venv`'s
packages are copied from each distribution's RECORD (same interpreter ABI, so the installed wheels are reused exactly
at the installed versions). No downloads were needed.

## Not done / not verified

- Opening the dmg on **another Mac** (Gatekeeper's message for an ad-hoc build is described in docs/MACAPP.md from
  how Gatekeeper treats ad-hoc, quarantined apps; not observed).
- `--sign` with a Developer ID and `--notarize-profile`: implemented, **never run** (ad-hoc only, no contact with Apple).
- Open at Login (`SMAppService.mainApp`), notifications, Open-browser-when-ready, keep-awake and the Port dialog are
  disabled or not exercised in test mode; they were compiled but not clicked through (no Accessibility permission to
  drive the menu). The keep-awake assertion uses `/api/status` `generating`; not observed with a real generation (no
  model loaded, GPU busy).
- Log rotation by size (5 MB, 3 files) is implemented, not exercised.
- A real llama-server / sd-cli child was not started (no model may be loaded); orphan handling was verified with a
  `sleep` child started in its own session through the server.
- Universal (x86_64) build: not supported (Apple silicon only).
- Light/dark: the icon is a template image (follows the menu bar); not visually checked.

## Requests for the lead

1. **`.gitignore`**: add `dist/` (it is not ignored; the build writes 1.4 GB there).
2. **`astrala/paths.py`**: `WORKSPACE = ROOT / "workspace"` is inside the read-only bundle and is the default agent
   working directory (`store.py` `"cwd"`, `customtools.py`). Proposed: `WORKSPACE = Path(env("WORKSPACE") or ROOT / "workspace").expanduser().resolve()`;
   the app will then set `ASTRALA_WORKSPACE=~/Library/Application Support/Astrala/workspace` (one line in
   `ServerProcess.childEnvironment`). Today the build ships an empty `workspace/` so `ensure_dirs()` does not fail;
   writes there fail with a permission error.
3. **Engines next to the code**: `astrala/imagegen.py:41` `ENGINE_DIR = ROOT / "engines" / "sdcpp"` and
   `astrala/threed.py:37` `ROOT / "engines" / "threed"` (and the sd.cpp installer writing there) must move to a
   data-folder location, e.g. `Path(paths.env("ENGINES") or paths.ROOT / "engines")`, with the app setting
   `ASTRALA_ENGINES=<support>/engines`. Until then image generation in the app needs `--with-engines`.
   llama.cpp is fine: runtimes go to `ASTRALA_ENGINES_RUNTIMES` (the app sets it to `<support>/engines/runtimes`);
   the in-checkout `bin/llama` is not bundled.
4. **Engines page, Python packages, when bundled**: `engines.target_python()` is `sys.executable` = the bundled Python.
   Measured with the bundle made read-only: pip's `decide_user_install()` returns **True** when pip runs without `-s`
   (as `_pip()` does) — so an "update" would silently install into `~/Library/Python/3.14/…`, which the server
   (started with `-s`) never imports; with `-s` pip fails with a permission error; on a writable copy it would rewrite
   files inside the signed bundle and break its signature. Proposed: the app sets `ASTRALA_BUNDLED=1` (it already
   does); when set, the server reports pip components as "bundled with the app — update the app" and refuses
   `/api/engines/install` for kind pip (keep llama.cpp runtime installs, which go to the data folder). The in-place
   restart (`/api/engines/restart`, execv) works under the app (tested).
5. **Web UI deep links**: the app opens `/#/settings/engines` (Check for Updates) and `/#/settings/network` (Allow
   other devices). `static/js/app.js` has no hash route for Settings sections; please route `#/settings/<section>` to
   `openSettings(section)`. For "network": in local mode binding to the LAN is a command-line choice; under the app
   the server always runs on 127.0.0.1, so that section should say so (or offer `lanserve`'s published-agents
   sharing, which the app does not block).
6. Optional: a parent-death guard in the server (exit when `ASTRALA_PARENT_PID` dies) would cover the case where the
   menu bar app itself is force-killed; today the server then keeps running until stopped (its log pipe closes).

## Lines for README and STATUS

README:
> **Mac app**: `.venv/bin/python tools/build_macapp.py` builds `dist/Astrala.app` and `dist/Astrala-<version>.dmg`, a
> menu bar app that runs Astrala in the background (Apple silicon, macOS 27+, no Python needed). See docs/MACAPP.md.

STATUS:
> macapp: menu bar app + self-contained .dmg (bundled python.org Python 3.14.10, 85 packages, 1.1 GB app / 319 MB dmg),
> ad-hoc signed; run from a read-only copy out of the dmg: start/stop/restart, crash backoff, port-busy, single
> instance, no orphans on quit — tests/integration/test_macapp_bundle.py 5 passed, tests/unit/test_macapp_build.py 23
> passed. Developer ID signing/notarization implemented, not run. Open: workspace/engines folders inside the bundle,
> pip updates when bundled (docs/status/macapp.md).

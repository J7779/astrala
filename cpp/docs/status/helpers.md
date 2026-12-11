> 2026-12-10: MLX, the Python model helpers, local text-to-speech and 3-D were removed; see media-engines.md for the current state (it supersedes this file where they differ).

# WP-25 helpers-macapp: final report

Feature library `feat_helpers` (cpp/src/feat_helpers, cpp/include/astrala/feat_helpers), the Python helper programs
(cpp/helpers), the `--cpp` mode of the Mac app build. Build line used:
`cmake -S cpp -B cpp/build-wp25[-asan|-rel|-tsan] -DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_helpers"`,
`cmake --build … -j3`.

## Implemented

### host.hpp / host.cpp: `ProcessHelperHost` (app::HelperHost), port of the helper parts of providers/mlx.py, tools/*_worker.py launch code, modelsafety.harden_env
- `program(name)`: `<root>/cpp/helpers/<name>.py`; `python()`: HostOptions.python, else `ASTRALA_HELPER_PYTHON`
  (absolute, executable), else `<root>/.venv/bin/python`, else `<root>/../python/bin/python3`; 503 otherwise.
- argv `[sandbox-exec -f <work>/profiles/<name>-<pid>-<n>.sb] <python> -I -B <program> <extra args>`.
- Environment: `proc::Environment::engine()` + `harden_for_models()` + HF_HUB_OFFLINE / TRANSFORMERS_OFFLINE /
  HF_DATASETS_OFFLINE / DO_NOT_TRACK / PYTHONDONTWRITEBYTECODE / PYTHONNOUSERSITE / TOKENIZERS_PARALLELISM=false,
  HF_HOME / HF_HUB_CACHE, `ASTRALA_MODELSAFETY=<root>/astrala/modelsafety.py`. Spec env names that look secret or
  start with `ASTRALA_HELPER_` are refused, except `ASTRALA_HELPER_WRITE_DIR` (existing absolute dir, not a link).
- Seatbelt profile per start: `(allow default)`, `(deny network*)` unless the helper is in `kNetworkHelpers`
  (`custom_tool`: custom tools run with the user's permissions, as customtools.py), `(deny file-write*)` except the
  helper temp root, the write dir, /private/var/folders, /dev/null, /dev/dtracehelper, /dev/tty*. `browser` is in
  `kSelfSandboxedHelpers` (not wrapped: Chromium applies its own Seatbelt sandbox and profiles cannot nest; it makes
  no request of its own, see browser.py).
- Restart budget: more than 3 crashes in 5 min → helper paused 10 min, 503 with a plain sentence.
- Idle sweep every 1 s stops helpers idle ≥ idle_stop with no user; `once()` for one-job helpers; `stop_all`, `reset`.
- `contained_file(root, path)`: device+inode containment (403 forbidden / 404) for every path a helper returns.
- `run_legacy_worker(LegacyJob, stop_token)`: legacy JSON-lines workers (job on stdin, events on stdout, junk and
  over-long lines ignored, stderr tail, kill_tree on cancel/timeout).

### mlx_provider.hpp / .cpp: `MlxHelperProvider` (app::ModelProvider, id/kind "mlx"), port of astrala/providers/mlx.py
- async load (helper `load` → backend, context_max), unload (kill on failure), memory, detect, list_models, status,
  context_size, supports_vision, request_features {seed, stop, prefill}, stream (vision content, prompt/token
  events, progress every 250 ms, stats mapping, cancel → done cancelled=true), public_info, wait_idle.
- `TagEventsFactory` injection; `make_think_only_parser` is a STAND-IN (think tags only, NO tool-call parsing) until
  WP-04's TagParser lands.

### appupdate.hpp / .cpp: port of astrala/appupdate.py (+ features/appupdate.py routes in register.cpp)
- version_key / is_newer / parse_stamp / platform_key / user_agent / parse_hosts / resolve_config / loopback_test /
  parse_feed (exact Python messages) / check_fresh (rollback, expiry, future-dated rules) / clean_text / fetch_feed
  (netclient: public_only, port 443, no redirects, 256 KB, 10 s; local_owner only for the loopback test seam).
- Signature verified with `crypto::verify_update_feed` before any field is read.
- `Updater`: state (kv `appupdate.state`), auto_enabled, due, check(auto), skip (400/409), remind, set_auto, status.
  Nothing is downloaded or installed; the offer only links to the download page.
- Background: `background().every("appupdate", 3600 s)`, start delay ASTRALA_UPDATE_AUTO_DELAY (0..3600, default 120).

### register.cpp: features "helpers" (order 5) and "appupdate" (order 126); FeatureSet `astrala_features_helpers()`.

### Routes served
`GET /api/appupdate` (user; versions only for non-admins), `POST /api/appupdate/check`, `POST /api/appupdate/remind`,
`POST /api/appupdate/settings` (exactly `{"auto": bool}`), `POST /api/appupdate/skip` (admin). Bodies ≤ 2048 bytes
(413), JSON object only (400).

### Python helper programs (cpp/helpers), protocol v1 unless noted
| program | from | methods |
|---|---|---|
| mlx_chat.py | providers/mlx.py (Engine, MLXBackend, `_render_sandboxed` verbatim, round 6 S1) | detect, load, unload, generate, render, memory; seam `main(backend=)` |
| mlx_speech.py | media.py mlx_audio half | stt.load, stt.run, tts.load, tts.run, unload; seam `main(loaders=)` |
| mlx_convert.py | convert.py `_CHILD` | convert {hf_path, mlx_path, args} (args whitelisted; output only in WRITE_DIR/tmp; no download, no token); seam `main(convert=)` |
| custom_tool.py | tool_runner.py | run {code, args}, one call per process, output to a log file |
| template.py | modelsx.py `_render_bounded` verbatim | render, one per process, rlimits + watchdog |
| interpreter.py | interpreter.py BOOT verbatim (NOT protocol v1: job JSON on stdin, run under WP-16's own profile) | - |
| browser.py | browser_tool.py render/available | available, render; every page request goes to the core with `ask("fetch")` |
| audiogen_worker.py | tools/audiogen_worker.py | run (one job; paths only in tmp/WRITE_DIR; round 6 G9 voice/lang names checked) |
| threed_worker.py | tools/threed_worker.py | run (one job; safetensors only; params → argv) |

## Tests
- C++ `test_feat_helpers`: 21 tests, 0 failed checks in debug (build-wp25), ASan+UBSan (build-wp25-asan) and
  Release (build-wp25-rel); 0 warnings with -Werror. TSan (build-wp25-tsan): 21 tests, 0 failed, 0 TSan reports.
- Hostile-helper tests (fake helpers in cpp/tests/feat_helpers/fixtures): oversized frame, endless output, invalid
  JSON, wrong sequence (second hello), silent hang (SIGSTOP), exit mid-stream, write outside its folder (sandbox
  refuses; symlinked output path refused by contained_file), network denied (listener on 18711), restart budget,
  idle stop, concurrency, legacy worker modes.
- Mutation loop (appupdate feed): 3000 iterations (seed 0x5eed2500abcd) + truncation at every offset + 2000 random
  field mutations; every mutated feed is refused or parsed consistently, never trusted unsigned.
- Helper programs: `.venv/bin/python -I -m pytest cpp/tests/feat_helpers/programs_tests -q -p no:cacheprovider` (moved there on 2026-12-09) → 13 passed
  (fake model modules only; template output compared with astrala/modelsx.py; interpreter.py compared with BOOT).
- Mac app: `.venv/bin/python -m pytest cpp/tests/feat_helpers/macapp -q -p no:cacheprovider` → 4 passed, 2 skipped
  without an app; with `ASTRALA_CPP_MACAPP=.test-data/cpp-wp25/macapp-patched/Astrala.app` → 6 passed (see below).
  tests/unit/test_macapp_build.py → 23 passed (Python packaging unchanged).
- Python HTTP tests (private harness copy `.test-data/cpp-wp25/py/tests`, ports 18722–18739, scratch inside it):
  `cd .test-data/cpp-wp25/py && ASTRALA_SERVER_BIN=$PWD/../../../cpp/build-wp25/src/server/astrala-server ../../../.venv/bin/python -m pytest tests/integration/test_appupdate_server.py tests/security/test_appupdate.py tests/ui/test_ui_appupdate.py -q -p no:cacheprovider`
  → 29 tests: 26 passed, 3 failed, none in WP-25 code:
  - test_component_update_routes_off_by_default: GET /api/engines 404 (engines package not in this build);
  - test_server_mode_roles: `--create-admin` not available (accounts package not in this build);
  - test_config_never_reads_the_settings_store: reads the Python source astrala/appupdate.py (static check of the
    Python module; not applicable to C++. The C++ config reads only the feed file, cfg.updates and env vars).
  The UI tests pass only after the private copy ignores console 404s for other packages' routes (/api/models,
  /api/appx/*, /sw.js, /api/agents, …); with the original assertion all 5 UI tests fail on those 404s alone.
  No /api/appupdate request failed.

## Mac app (`tools/build_macapp.py --cpp [--cpp-server PATH]`)
- Copies the Release binary `cpp/build-wp01-rel/src/server/astrala-server` (never rebuilt) to
  Contents/MacOS/astrala-server (checks arm64, system libraries only, `--version`), the bundled Python + venv
  distributions for the helpers, Resources/app = static/, astrala/templates/, astrala/agent_templates/,
  update_feed.json, license_keys.json, modelsafety.py, cpp/helpers/ (without tests and demo), example toml, README.
- Import check with the bundled Python (mlx, mlx_lm, mlx_vlm, mlx_audio, helper modules) and a real protocol hello
  from template.py; path scan; ad-hoc signing only: astrala-server with hardened runtime and NO entitlements;
  python keeps python.entitlements (unchanged); app.entitlements (empty) for the app. No keychain, no Apple contact.
- Built: `.venv/bin/python tools/build_macapp.py --cpp --skip-dmg --out .test-data/cpp-wp25/macapp` → ok (1.0 GB,
  372 items signed, codesign --verify --deep --strict ok; spctl rejects, as for any ad-hoc build).
  Unchanged Python build: `--skip-dmg --out .test-data/cpp-wp25/macapp-py` → ok.
- Server.swift: `extension AppPaths { cppServer, usesCppServer, serverPresent }`; when Contents/MacOS/astrala-server
  exists: argv `[astrala-server, --host, 127.0.0.1, --port, p, (--no-load)]`, env + ASTRALA_ROOT (Resources/app) and
  ASTRALA_HELPER_PYTHON (bundled python); posix_spawn uses argv[0]. `--model` is never passed.
- App.swift (outside my permitted files, NOT edited): its start guard requires Resources/app/server.py, so the
  `--cpp` app as built reports "This copy of Astrala is incomplete". The one-line change is in
  `cpp/docs/patches/wp25-macapp-app-swift.patch` (`guard paths.serverPresent else {`; git apply --check ok). Tested
  with the patch on a copy (`.test-data/cpp-wp25/macapp-patched`, Swift recompiled from a patched copy of the
  sources, re-signed ad-hoc): the app starts astrala-server with the expected argv on port 18741, /healthz 200,
  / serves static/index.html, SIGUSR1 stops the server and it is gone, quit exit 0.
- Not run: tests/integration/test_macapp_bundle.py (needs dist/Astrala.app or writes .test-data/macapp-run on random
  ports; both outside my limits). The .dmg step of --cpp was not run (--skip-dmg); its code is shared with the Python path.

## Deliberate differences
- mlx_convert does not download: the core fetches (hfhub), the helper converts a local folder; no token in the helper.
- MLX stats: `peak_memory_gb` is not in GenerationStats (dropped).
- Custom tools may use the network inside the host sandbox (as in Python); every other helper is network-denied.
- Browser: no own requests; page traffic through `ask("fetch")` answered by the core (SSRF rules stay in C++).
- `--cpp` ships the full venv (FastAPI etc.) for the helpers; trimming to helper requirements is not done.
- "Load model at start" in the app has no effect with the C++ server (core has no startup preload yet).

## Stubs / NOT IMPLEMENTED
- MLX library scan / presets (`list_models` returns what the injected library gives) — needs the models package.
- The core side of browser `ask("fetch")` — NOT IMPLEMENTED here (belongs to the browser tool package).

## Limits and constants
Helper: pause 10 min after >3 crashes/5 min, sweep 1 s, legacy line cap 1 MiB, stderr tail 4000. MLX: progress
250 ms, unload wait 120 s, quick call 10 s, load timeout 30 min. App update: feed ≤ 256 KB, notes ≤ 20000, URL ≤
2048, size ≤ 20 GiB, check every 3600 s, request body ≤ 2048. Helper programs: browser 25 s default / 120 s max, 300
requests, 25 MB total, 8 MB per response, text 40000; mlx_convert ≤ 16 args; mlx_speech ≤ 2000 sentences.

## Files created / changed
Created: cpp/include/astrala/feat_helpers/{host,appupdate,mlx_provider}.hpp; cpp/src/feat_helpers/{host,appupdate,
mlx_provider,register}.cpp, CMakeLists.txt; cpp/tests/feat_helpers/{main,host_test,appupdate_test,mlx_provider_test,
routes_test}.cpp, common.hpp, fixtures/*, macapp/test_macapp_cpp.py; cpp/helpers/{mlx_chat,mlx_speech,mlx_convert,
custom_tool,template,interpreter,browser,audiogen_worker,threed_worker}.py, programs_tests/{conftest,fakes,
test_programs}.py; cpp/docs/patches/wp25-macapp-app-swift.patch; this file.
Changed: tools/build_macapp.py (new --cpp/--cpp-server, build_cpp and helpers; Python path untouched),
macapp/Sources/Server.swift.

## Requests for the lead
1. (done 2026-12-09, see below) WP-04 TagParser.
2. Models package: MLX library scan and presets for the provider.
3. WP-16: run cpp/helpers/interpreter.py under its own deny-default profile (not through the host sandbox).
4. Browser tool package: implement the core side of `ask("fetch")` {method, url, headers, body_path, navigation,
   timeout} → {status, headers, body_path (inside the helper temp dir), final_url}; refusal = ask error.
5. WP-22: use `run_legacy_worker` or the audiogen/threed helpers via `once()`.
6. Approve applying cpp/docs/patches/wp25-macapp-app-swift.patch (App.swift start guard) — the `--cpp` app does
   not start its server without it.
7. (resolved by the proc follow-up, 2026-12-09) proc (astrala_helper.py, not mine): on stdin EOF the helper waits for in-flight requests without limit, so a
   one-job helper outlives a SIGKILLed server until its job ends (round 6 generators "no parent watch"); suggest a
   bounded grace then `os._exit`.
8. Linker warning "ignoring duplicate libraries: libastrala_app.a" comes from the astrala-server link (src/server),
   not from feat_helpers.

## Changes since the first report (2026-12-09)
1. **Real tag parser.** The think-tags-only stand-in (`make_think_only_parser`, class ThinkOnly) is removed. The
   default `MlxProviderOptions::parser` is now `make_tag_parser`, the providers.md `RealTagEvents` adapter over
   `feat_providers::TagParser`. feat_helpers links `astrala_feat_providers_parser` only (DEPS app crypto netclient
   feat_providers_parser), not the HTTP providers. ASTRALA_ONLY for the build-wp25* folders now includes
   feat_providers, because that directory defines the parser target.
   New tests in mlx_provider_test.cpp drive the real mlx_chat.py through the fake backend. They are ported from
   tests/unit/test_parser.py and the MLX stream path:
   - `mlx_tool_calls_json_any_chunking`: Hermes JSON call at chunk sizes 1/3/7/1000; reasoning "step one", text
     "Answer  tail", one call `grep` {"pattern":"x"} with id `call_…`, finish_reason "tool_calls".
   - `mlx_tool_calls_xml_split_across_chunks`: Qwen3-Coder XML call split inside the tags, `n` typed 5 from the
     schema. Also starts-in-think: "thinking..." is reasoning, "done" is text, finish "stop".
   - `mlx_tool_call_inside_think_stays_reasoning`: a `<tool_call>` inside `<think>` stays reasoning with no call,
     the same as Python TagParser (checked against astrala/providers/base.py).
2. **Helper runtime follow-up.** fixtures/fake_helper.py now calls `helper._write_line()` (4 places) instead of
   `write_raw()`, so the runtime's owner can remove `write_raw`. I re-ran the hostile-helper tests against the
   changed runtime (HOST_GONE_GRACE 5 s, parent watch) and all pass in every configuration below. Request 7 above is
   resolved by that runtime.
3. **Full rebuild.** All three configurations were rebuilt with `--clean-first -j2` after the http changes
   (streams_only, streaming bodies, flagged encoded separators). No feat_helpers code needed a change: its routes
   have no path parameters. Results:
   - debug build-wp25: 23 tests, 0 failed checks;
   - ASan+UBSan build-wp25-asan: 23/0;
   - Release build-wp25-rel: 23/0;
   - TSan build-wp25-tsan: 23/0, 0 reports;
   - zero compiler warnings. The duplicate-library linker note is unchanged and not ours.
   The count went from 21 to 23: the stand-in test was removed and 3 tool-call tests were added.
4. **programs_tests moved.** It is now `cpp/tests/feat_helpers/programs_tests/`; nothing depended on its old place.
   The conftest paths were updated, and the mlx_chat.py docstring now points there. Run it with
   `.venv/bin/python -I -m pytest cpp/tests/feat_helpers/programs_tests -q -p no:cacheprovider` → 13 passed.
   `CPP_HELPERS_SKIP` still names programs_tests and tests.
   - New test `test_cpp_build_ships_only_runtime_helpers` lists the helpers folder that `copy_cpp_resources`
     produces. It must be exactly the 10 runtime files: astrala_helper.py plus the 9 programs.
   - The built-bundle test also compares the bundle's Resources/app/cpp/helpers against the source folder minus the
     skip list.
   - I rebuilt the --cpp app (`--skip-dmg --out .test-data/cpp-wp25/macapp`) and made a patched-App.swift copy of it.
     `ASTRALA_CPP_MACAPP=.test-data/cpp-wp25/macapp-patched/Astrala.app pytest cpp/tests/feat_helpers/macapp` → 7
     passed. tests/unit/test_macapp_build.py → 23 passed.
5. **Python HTTP tests re-run on the new debug binary:** 29 tests, 26 passed, 3 failed. These are the same 3 as
   before (engines and accounts packages absent from this build; one static check of the Python source).

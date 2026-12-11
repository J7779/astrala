# Porting a Python test file to C++ on the test kit

The kit (`cpp/tests/http_suite/kit/`, library `astrala_http_suite`) gives a ported test everything `tests/harness.py`,
`tests/client.py`, `tests/helpers.py`, `tests/conftest.py`, `tests/ui_common.py` and the Python fakes gave it.
One include: `#include "kit/kit.hpp"`.

## Rules

1. **Never weaken an assertion.** Every `assert` of the Python file becomes an `ASSERT_MSG` / `CHECK` with the same
   condition, in the same order. No loosened comparisons, no removed checks, no wider timeouts unless the Python
   timeout was itself a flake source (say so in the file header).
2. **A test that fails against the C++ server is reported, not edited to pass.** Put the failure in your status
   file and in `PORTED.md` ("fails: <why>"). The server is fixed, not the test.
3. **Same test names.** One executable per Python file, the C++ test names equal the pytest names
   (`test_x`, parametrized `test_x[id]` via `PARAM_TEST`), so a JUnit comparison lines up test by test.
4. **Deliberate differences** (a Playwright selector expressed differently, a pydantic message reduced to its
   first line, ...) are listed in the file header comment and in `PORTED.md`. Anything dropped says why.
5. **No Python.** No test, CMake step or tool calls python. Golden data a Python reference produced is checked in
   as data under `cpp/tests/<pkg>/fixtures/`.
6. **Real models: never** (NO_PYTHON.md). The kit is offline by default: servers get `ASTRALA_TEST_OFFLINE=1` and a
   scratch `HOME`, `lfm_files()` finds nothing. A real-model test calls `require_real_model("why")` first; it runs
   only when the lead sets `ASTRALA_KIT_REAL_MODEL`.
7. Scratch only: `make_data` / `run_dir` / `tmp_path` are under `.test-data/<owner>/<build>-<name>/`. Set
   `ASTRALA_KIT_OWNER` (CMake cache variable or environment) to your builder name and `ASTRALA_KIT_PORTS=lo-hi` to
   your port range.

## Where a port goes and how it is registered

- `cpp/tests/<group>_suite/test_<name>.cpp` (group: security, integration, deploy) is picked up by the
  glob in `cpp/src/http_suite/CMakeLists.txt`: executable `http_<group>_test_<name>`, ctest
  `<group>.test_<name>`, labels `http_suite` and `<group>`, skip code 77, depends on `astrala-server` and the kit tools.
- A port that also calls product libraries in process adds `<group>/test_<name>.cmake` next to it (e.g.
  `target_link_libraries(http_security_test_round5_lead PRIVATE astrala_feat_studiotest)`), guarded by
  `if(TARGET ...)`. These are included, deferred, by a deferred call at the end of the configure, which cpp/src/http_suite/CMakeLists.txt
  includes. That is the only registration mechanism.
- Shared helpers of a slice: `<group>/<slice>_util.hpp` (header only; it is not globbed).
- Add a row to `cpp/tests/http_suite/PORTED.md`.
- Run: `ctest -L http_suite` (all ports), `ctest -LE http_suite` (unit tests only), or the executable directly:
  `conf_integration_test_rules [substring] | -k sub | --list | --junit out.xml`.

## Checking a port against its Python original

Both against the same server binary:

```
ASTRALA_SERVER_BIN=$PWD/cpp/build-X/src/server/astrala-server \
  .venv/bin/python -I -m pytest -p no:cacheprovider --rootdir=tests tests/integration/test_rules.py --junitxml=py.xml
cpp/build-X/src/http_suite/http_integration_test_rules --junit cpp.xml
cpp/build-X/src/http_suite/astrala-junit-compare py.xml cpp.xml      # "agree"/"DIFFER" per test, exit 0 if all agree
```

(Running the Python original is the lead's call once `tests/` is gone; until then only from the scratchpad, `-I`.)

## Helper mapping

| Python | C++ (namespace `astrala::kit`) |
|---|---|
| `pytest` test function | `TEST(test_x) { ... }`, `KIT_MAIN` at the end of the file |
| `@pytest.mark.parametrize("w", [1, 2])` | `PARAM_TEST(test_x, int, {{"1", 1}, {"2", 2}}) { use param; }` |
| `@pytest.fixture(scope="module")` | `auto& w = fixture<World>("W", [] { return std::make_shared<World>(...); });` (teardown = destructor, after the last test) |
| `pytest.skip(r)` / `pytest.importorskip` | `skip(r)` |
| `assert cond, msg` | `ASSERT_MSG(cond, msg)` (msg: anything `std::format` prints, Json included) |
| `tmp_path` | `tmp_path()` (fresh per test, under the scratch run folder) |
| `harness.ROOT` | `repo_root()` |
| `harness.make_data(name, settings=, providers=, lfm=)` | `make_data(name, {.settings, .providers, .lfm, .extra_ini})` |
| `harness.Server(data, args=, env=).start()` / `.stop()` / `.base` / `.log()` | `Server(data, {.args, .env}).start()` / `stop()` / `base()` / `log()`; `kill9()`, `pid()`, `full_env()` |
| `harness.free_port()` | `free_port()` (honours `ASTRALA_KIT_PORTS`, never repeats) |
| `harness.server_cmd(...)` + `subprocess.run` | `run_command(server_cmd({...}), env, cwd, input, timeout)` → `{returncode, output, timed_out}` |
| `subprocess.run(capture_output=True)` (stdout and stderr apart) | `run_command_split(...)` → `{returncode, out, err, timed_out}` |
| `harness.llama_pids()`, `wait_for(cond, t)` | `llama_pids()`, `wait_for(cond, timeout, step)` |
| `fake_provider_config({"ollama": port})` | `fake_provider_config({{"ollama", port}})` |
| `httpx.Client(base_url=...)` | `Http(base, {.headers, .timeout, .follow_redirects})`; `get/post/put/patch/del/head/options(path, RequestOptions)` |
| `json=`, `content=`, `data=`, `files=`, `params=`, `headers=` | `RequestOptions{.json, .content, .data, .files, .params, .headers, .follow_redirects, .timeout}` |
| `r.status_code`, `r.text`, `r.json()`, `r.headers["x"]`, `r.headers.get_list("set-cookie")` | same names; `r.header("x")` (optional), `r.headers.get_all("set-cookie")` |
| `client.cookies` | `http.cookies()` (`CookieJar`; Secure cookies only over https) |
| `httpx.stream(...)` / SSE / NDJSON | `http.stream(...)`, `http.stream_lines(...)`, `sse_events(text)`, `sse_frames(text)`, `ndjson_lines(text)` |
| raw socket request | `raw_request(port, bytes)` → `parse_raw_response` |
| `websockets.connect` | `WebSocket::connect(port, path, headers, subprotocols)`; `send_text/json/binary`, `receive(timeout)`, `close` |
| `client.Client(base).chat(messages, decide=..., **body)` | `Client(base).chat(messages, body, {.decide, .path, .on_event})` → `ChatResult{events, calls, results, text, ...}` |
| `helpers.ServerMode(name, ports).start()`; `.admin/.builder/.builder_b/.user_a/.user_b/.anon` | same (members are `shared_ptr<Api>`); `login`, `without_csrf`, `with_key`, `stop` |
| `api.r(method, path, body, **kw)` | `api.r(method, path, body /*optional<Json>*/, RequestOptions)` |
| `helpers.FAKE`, `FAKE_TAGS`, `ADMIN_PW`, `USER_PW`, `start_fakes()`, `new_id()` | same names |
| `fake_openai_server` (`start`, `LOG`, `BODIES`, `LOADED`, `CAPS`, `DELAY`, `HAS_UNLOAD_API`) | `fake::start(kind, port)`, `fake::LOG()`, `fake::bodies_since(n0)`, `fake::loaded(kind)` (plain read), `set_loaded`, `set_caps`, `set_delay`, `set_has_unload_api`, `reset` |
| `tests/fakes.py` | `cpp/tests/feat_providers/fake.hpp`, `cpp/tests/feat_agent/fakes.hpp` (package unit fakes); for ports, the kit's `fake::` |
| `mock_oidc.MockOIDC` + knobs | `MockOIDC(port)`; `start`, `issuer`, `set_knob`, `knob`, `calls`, `jwks_fetches`, `id_token`, `reset` |
| `appupdate_fake_feed` | `FakeFeed`: `publish({...})`, `set_body`, `body()`, `env()`, `requests()`, `feed_requests()`, `pub()` |
| `engines_fake_index` | `FakeIndex` (pypi / simple / files / gh), `make_zip`, `make_tar_gz`, `make_wheel`, `make_llama_archive` |
| `cryptography` Ed25519 / RSA in tests | `Ed25519Key` (RFC 8032 checked), `RsaKey` (memory only), `b64url`, `sha256_raw`, `hmac_sha256_raw` |
| `fake_mcp_stdio.py` | program `tool_path("fake-mcp-stdio")`; server entry `fake_mcp_stdio_spec(name)`; MCP HTTP client `McpHttp` |
| `fake_audiogen_engine.py` | program `tool_path("fake-audiogen-engine")` |
| `fake_threed_engine.py` | program `tool_path("fake-threed-engine")` (ignores a leading `-I <worker>`) |
| `fake_sd_video.py` | program `tool_path("fake-sd-video")` |
| `FAKE_CLI` of tests/unit/test_imagegen.py (fake sd-cli) | program `tool_path("fake-sd-cli")` |
| `ui_common.browser(size, scheme, reduced_motion, splash)` | `ui::browser({.size, .scheme, .reduced_motion, .splash})` → `ui::Page` |
| `page.goto`, `wait_for_selector`, `click`, `fill`, `keyboard.press`, `evaluate`, `locator().count()` | `go`, `wait_for`, `click`, `fill`, `press`, `eval`, `count` (see the table in `ui.hpp`) |
| `goto(page, "#/x")`, `wait_idle`, `wait_count`, `shot`, `ICON_CHECK`, `page.errors` | `ui::goto_(page, base, "#/x")`, `ui::wait_idle`, `ui::wait_count`, `ui::shot`, `ui::ICON_CHECK`, `page.errors()` |
| Playwright `get_by_role("button", name="X")` | `button:has-text("X")`; `exact=True` → `button:text-is("X")`; `get_by_text("X")` → `text=X` |
| Standalone fakes as programs (`python tests/fake_openai_server.py`) | `astrala-fake-openai`, `astrala-mock-oidc` in `<build>/src/http_suite/` |

## The `.py` files under `cpp/` (70 under `cpp/tests`, 10 helpers, 1 vendored), by owning package

Kinds and the suggested replacement:

- **G — fixture generator** (ran the Python reference once; output checked in): delete the script when the
  fixtures are frozen; the data stays. No C++ replacement needed.
- **X — cross-check / interop** (Python reads what C++ wrote, or the reverse): freeze the Python side's answers as
  fixtures (a checked-in Python-written data folder, expected JSON), then delete; or drop once the Python app is gone.
- **F — fake server or fake program**: a C++ program in the kit (`cpp/tests/kit/tools/`) or the package's tests.
- **T — Python tests of Python code that stays** (MLX-only helpers): keep with the helpers, or drive the helper
  from C++ through protocol v1 with a C++ fake model module (`cpp/tests/proc` already speaks the protocol).

| Package | Files | Kind | Suggested C++ replacement |
|---|---|---|---|
| app | fixtures/make_fixtures.py, fixtures/make_settings_defaults.py | G | none (fixtures frozen) |
| base | gen_corpus.py | G | none |
| crypto | fixtures/make_fixtures.py | G | none |
| crypto | fixtures/check_cpp_outputs.py | X | freeze the expected outputs; RFC/Wycheproof vectors in C++ |
| db | tools/gen_fixtures.py | G | none |
| docs | make_fixtures.py, fixtures/x.py (a fixture file, not a script) | G | none; x.py is data (rename to x.py.txt if the "no .py" count must reach 0) |
| docs | check_written_zips.py | X | read the zips back with `/usr/bin/unzip -t` and `zipinfo` from the C++ test (as kit's archive test does) |
| feat_actions | fixtures/gen_yaml_expected.py | G | none |
| feat_actions | vault_interop.py | X | freeze a Python-written vault as a fixture |
| feat_apicompat | fixtures/fake_speech.py | F | C++ fake helper on helperkit (like astrala-fake-helper) |
| feat_apicompat | log_parity.py, wire_compare.py | X | freeze the Python app's answers (request → response JSON) as fixtures; compare in C++ |
| feat_audio3d | fixtures/fake_audiogen_helper.py, fixtures/fake_threed_helper.py, fixtures/legacy_audio_worker.py, fixtures/legacy_threed_probe.py | F | C++ fake helpers (protocol v1, helperkit); the kit's astrala-fake-audiogen-engine / -threed-engine cover the legacy workers |
| feat_audio3d | crosscheck.py | X | frozen data folder |
| feat_auth | crosscheck.py | X | frozen Python-written auth database |
| feat_authx | fake_idp.py | F | kit `MockOIDC` (same endpoints and knobs) |
| feat_authx | py_authx.py, py_migrate.py | X | frozen fixtures |
| feat_chats | compat.py | X | frozen data folder |
| feat_chats | gen_fixtures.py | G | none |
| feat_dataops | crosscheck.py | X | frozen; archive validity via system unzip/tar |
| feat_dataops | http_probe.py | F/T | a C++ test on the kit (Server + Http) |
| feat_dataops | make_archive_fixtures.py, make_redact_fixtures.py | G | none |
| feat_devtools | fixtures/make_gitops_constants.py, fixtures/make_profile_cases.py | G | none |
| feat_flows | gen_fixtures.py | G | none |
| feat_flows | state_interop.py | X | frozen |
| feat_helpers | macapp/test_macapp_cpp.py | T | C++ test with `run_command` on tools/build_macapp output (lead: build_macapp itself is Python) |
| feat_helpers | programs_tests/conftest.py, fakes.py, test_programs.py | T | keep with cpp/helpers (MLX-only helpers stay Python), or C++ driver over protocol v1 |
| feat_imagegen | gen_fixtures.py | G | none |
| feat_imagegen | test_v1_key_order.py | T | a C++ test on the kit (Server + Http) |
| feat_knowledge | make_fixtures.py, make_rerank_fixture.py | G | none |
| feat_knowledge | check_cpp_kb.py | X | frozen expected search results |
| feat_localmodels | fake_hub.py | F | kit `FakeHttpServer` with the hub routes (as netclient's) — one shared C++ fake hub |
| feat_localmodels | fake_llama.py | F | C++ fake llama-server program (kit tool; same flags) |
| feat_localmodels | presets_interop.py | X | frozen models.ini cases |
| feat_mcp | fixtures/fake_http.py | F | kit `FakeHttpServer` + an MCP handler |
| feat_mcp | fixtures/fake_stdio.py | F | `astrala-fake-mcp-stdio` (kit) |
| feat_mcp | fixtures/crosscheck.py, fixtures/py_data.py | X | frozen |
| feat_modelsx | fixtures/fake_mlx_convert.py | F | C++ fake helper (helperkit) |
| feat_modelsx | compat.py | X | frozen |
| feat_modelsx | golden_modelsx.py, golden_templates.py | G | none |
| feat_providers | fake_upstream.py | F | `astrala-fake-openai` (kit) — same fakes on given ports |
| feat_providers | golden_modelinfo.py | G | none |
| feat_publish | compat.py | X | frozen |
| feat_publish | gen_fixtures.py | G | none |
| feat_runs | gen_fixtures.py | G | none |
| feat_selftools | gen_fixtures.py | G | none |
| feat_studiotest | gen_compat_fixtures.py, gen_guard_fixtures.py | G | none |
| media | make_fixtures.py | G | none |
| netclient | fake_hub.py | F | C++ fake hub (shared with feat_localmodels) on `FakeHttpServer` |
| netclient | tls_server.py | F | C++ loopback TLS server on the `tls` library |
| netclient | hf_interop.py | X | frozen cache layout fixture |
| proc | fixtures/demo_helper.py, scripts/child.py | F | C++ programs (a demo helper on helperkit; a "hostile child" program) |
| proc | python/test_astrala_helper.py | T | stays with cpp/helpers/astrala_helper.py while that helper is Python |
| textlib | gen_fixtures.py | G | none |
| ws | interop_peer.py | F | C++ peer on the ws library (or freeze the transcript) |
| helpers (cpp/helpers/*.py) | astrala_helper, audiogen_worker, browser, custom_tool, interpreter, mlx_chat, mlx_convert, mlx_speech, template, threed_worker | product | owner's decision: Python helpers for MLX-only models; not test code |
| third_party | mlx/.../MakeSingleHeader.py | vendored | untouched |

Deleting: a `.py` under `cpp/` may be deleted once its C++ replacement passes; say so in your status file. Only the
lead deletes anything under `tests/`.

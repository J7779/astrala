# NP-02 helperkit: status

## Header published (2026-12-09)
`cpp/include/astrala/helperkit/helper.hpp`, library `astrala_helperkit` (DEPS base only): the helper side of protocol v1,
a port of `cpp/helpers/astrala_helper.py` without `write_raw` and without the Python model guard. It compiles and its
round trip through the real `feat_helpers::ProcessHelperHost` (sandboxed) passes: test
`host_round_trip_cpp_helper_in_sandbox` in `cpp/tests/feat_helpers/host_test.cpp`; in-process and `proc::Helper`
tests in `cpp/tests/helperkit/helper_test.cpp`.

How to write a helper:

    #include "astrala/helperkit/helper.hpp"
    int main() {
        astrala::helperkit::Helper helper({.name = "template", .max_workers = 1});
        (void)helper.method("render", [](astrala::helperkit::Request& req) -> astrala::Result<astrala::Json> {
            if (auto s = req.check_cancelled(); !s) return std::unexpected(s.error());
            return astrala::Json::object({{"text", "..."}});
        });
        return helper.run();     // exits the process with _exit(0) when the host is done
    }

CMake (your package): `add_executable(<helper name> main.cpp)`, `target_link_libraries(<name> PRIVATE astrala_helperkit ...)`,
`set_target_properties(<name> PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/helpers)`. Add `helperkit` to
`ASTRALA_ONLY`.

API: `Helper(HelperOptions{name, max_workers, capabilities, model_guard})`, `method(name, fn)`, `run(RunOptions)`;
`Request::id/method/params`, `emit(event, data)`, `ask(question, data, timeout)` (every error is a refusal),
`cancelled()`, `check_cancelled()`, `sleep(ms)`, `stop_token()`, `tmpdir()`, `temp_path(suffix)`, `resolve_path(v)`.
A method returns `Result<Json>`; an error travels as `{"code","message"}`; an escaping exception becomes `failed`
`"Exception: <what>"`.

Same as astrala_helper.py: hello `{protocol 1, helper, pid, methods (sorted), capabilities, model_guard}`; heartbeats
every `ASTRALA_HELPER_HEARTBEAT`; input lines over `ASTRALA_HELPER_MAX_LINE` skipped whole; non-JSON / non-object /
invalid-id lines logged and ignored; `bad_request` for wrong method/params types and a duplicate id;
`unknown_method`; `unavailable` after the helper decided to end; outgoing messages over the line limit refused
(`too_large`); 16 pending questions per process; no answer in time = `denied`; ending bounded by
`kHostGoneGrace` 5 s (shutdown: requests may finish, then are cancelled; end of stdin or changed parent: cancelled at
once), then `_exit(0)` whatever the workers do; the protocol stream moved to a private descriptor and fd 1 pointed at
stderr. Deliberate differences: an error frame too long for the line limit is re-sent with its message cut (Python
dropped it and the core waited for its timeout); at most 1024 accepted-but-not-started requests (`busy`); the
heartbeat interval and line limit from the environment are clamped (50 ms..60 s, 4 KiB..64 MiB); no model guard (a
C++ helper never unpickles; `model_guard` in hello is whatever the program declares).

## Where helper programs live (for NP-07 packaging and every helper builder)
- Build tree: `<build>/helpers/<name>` (`RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/helpers`). Built today:
  `interpreter`, `custom_tool` (src/helperkit). Expected from others: `template` (NP-05), `browser` (NP-03),
  `astrala-engine` (NP-01, one multi-call program for mlx_chat, mlx_convert, mlx_speech, audiogen, threed).
- App bundle: `Astrala.app/Contents/Helpers/<name>` (next to `Contents/MacOS/astrala-server`). Sign each with the
  hardened runtime like the server. The interpreter needs nothing but the system JavaScriptCore framework; no JIT
  entitlement was needed in the tests (ad-hoc, unsigned build) - NP-07 must re-check with the hardened runtime:
  if JavaScriptCore's JIT is refused there, either `com.apple.security.cs.allow-jit` on `interpreter` and
  `custom_tool` only, or nothing (JavaScriptCore falls back to its interpreter, slower but correct).
- Test fixtures (never shipped): `<build>/test-helpers/` (`astrala-fake-helper`, `astrala-fake-legacy-worker`).
- The host finds the folder (`ProcessHelperHost::helpers_dir()`): `HostOptions::helpers_dir`, else
  `ASTRALA_HELPERS_DIR` (absolute), else `<exe dir>/../Helpers` if it exists (bundle), else `<exe dir>/../../helpers`
  (build tree: `<build>/src/server/astrala-server`).

## Host changes (cpp/src/feat_helpers/host.cpp, host.hpp)
- `program(name)`: `<helpers dir>/<name>`; for `mlx_chat`, `mlx_convert`, `mlx_speech`, `audiogen`, `threed` the
  multi-call `<helpers dir>/astrala-engine`, started as `astrala-engine <engine name>` (`audiogen` -> `audiogen_worker`,
  `threed` -> `threed_worker`; table `kEngineHelpers`). A C++ helper runs itself: argv `[program, (engine name),
  extra args...]`, no interpreter, no Python flags, no `PYTHON*` variables, no `ASTRALA_MODELSAFETY`. A file that is
  not executable is refused (503 "its program is not executable.").
- Each helper keeps its own Seatbelt profile (`sandbox_profile(temp_root, writable, network, fork)`): writes only in
  its temp root / the caller's writable folder / the system per-user folders; `(deny network*)` for every C++ helper
  (custom_tool included: it asks the core instead); NEW `(deny process-fork)` for `custom_tool`, `interpreter`,
  `template` (`kNoForkHelpers`: they run code written by the model or the customer). `browser` stays
  self-sandboxed (not wrapped).
- LEGACY PYTHON FALLBACK, one marked block in host.cpp (`is_legacy_python_program`, `legacy_python_program`,
  `legacy_python_launch`) plus these, all to be removed by the lead at the end: `ProcessHelperHost::python()` (and
  `app::HelperHost::python()` in the contract), `HostOptions::python`, `HostOptions::legacy_python`,
  `kLegacyNetworkHelpers` (network for `custom_tool.py`), `HelperSpec::python`, the `-I -B` argv,
  `PYTHONDONTWRITEBYTECODE` / `PYTHONNOUSERSITE` / `ASTRALA_MODELSAFETY`. While a `.py` exists and no C++ program
  does, `program()` returns the `.py` and `build()` starts it with the helper Python as before.

## interpreter (src/helperkit/interpreter_main.cpp) - JavaScript through JavaScriptCore
Same protocol as interpreter.py (NOT protocol v1): job JSON on stdin `{code, files, paths (ignored), timeout?}`, the
job folder as cwd, stdout = `console.log`/`print` output then the REPL display of the last expression (strings quoted,
objects as 2-space JSON, `undefined` prints nothing), stderr = `console.warn`/`console.error` and an uncaught error
as `<Name>: <message>` plus `  at fn (line L, column C)` frames, exit 1; a bad job exits 2. `fs.readText`,
`fs.writeText`, `fs.list`, `fs.exists` for plain names in the job folder only (5 MiB read, 20 MiB write). An array of
objects as last value is also written as `result_table.csv`. No network, timers, modules, processes (a bare
JSContext has none; the profile denies them anyway). Each stream capped at 4 MiB in the child. A job `timeout`
arms `alarm(timeout + 1)` in the child (defence in depth). Limits stay in feat_devtools (profile, rlimits, wall
clock, memory watchdog, caps). Proven: `while (true) {}` killed by the host at its deadline (run_capture timeout,
1.5 s), and by its own alarm (SIGALRM) when the host does not; works under a deny-by-default profile with
`(deny mach-lookup)`, `(deny process-fork)`, `(deny network*)` (JIT included).

## custom_tool (src/helperkit/custom_tool_main.cpp) - JavaScript, protocol v1
Contract in `cpp/include/astrala/helperkit/customtool.hpp`. `run {code, args}` -> `{ok, result, log_path}` /
`{ok: false, error, traceback, log_path}` (same shape as custom_tool.py); `check {code}` -> `{python, problem:
{lineno, msg} | null, has_run}` (never runs the code). The tool defines `function run(args)` (one object argument;
a returned promise is awaited; a value JSON cannot hold becomes its display text, as Python's repr). Limits: result
512 KiB, log 1 MiB, one call per process, cancellation (timeout / stop) ends the process at once (`_exit`), 50 http
requests per call. A stored Python tool never runs: `looks_like_python(code)` (a `def f(...):` line, `from x import
y`, bare `import x`) -> `{ok: false, error: "This tool was written in Python, which this version does not include.
Rewrite it in JavaScript."}`.

### Network for custom tools (FLAG FOR THE SECURITY REVIEW)
`http.request({method, url, headers, body, timeout_ms})`, `http.get(url, headers)`, `http.post(url, body, headers)`
in the tool are `ask("http", ...)`; the helper itself has `(deny network*)`. The core answers with
`feat_helpers::answer_custom_tool_http` / `custom_tool_on_ask()` (`cpp/include/astrala/feat_helpers/customtool_http.hpp`):
validation again (GET/HEAD/POST; no Host/Cookie/Content-Length/Transfer-Encoding/Connection/Upgrade headers; 32
headers; body 256 KiB only on POST; timeout <= 30 s), `netclient::Client(Policy::public_only())` in every mode
(public addresses only, ports 80/443/8080/8443, every redirect hop re-resolved and re-checked, the connected address
re-checked: loopback, LAN, link-local, the app's own listeners refused), response cut at 512 KiB (`truncated`),
`Set-Cookie` dropped, body as text. Python custom tools had the user's whole network; this is stricter (a local-mode
owner can no longer reach LAN services from a custom tool - lead decision if that must change: `Policy::local_owner()`
in local mode would allow private addresses and still refuse the app's own listeners).

## Migration note (custom tools)
- Stored tools keep their data; nothing is rewritten. A tool whose code is Python is never run: a call answers the
  sentence above as a tool error, the model sees it, and the Studio shows it. The list route should mark it
  (`"python": true`, request R2) so the owner sees which tools to rewrite.
- New tools are JavaScript: `function run(args) { ... }` instead of `def run(**kwargs)`; `args.text` instead of
  `text`; `console.log` instead of `print`; `http.get(url)` instead of `urllib`/`requests`; no file system, no
  modules, no timers. Template (constant for feat_agent, request R1):

      function run(args) {
        // Return the text repeated. Replace this with your own logic.
        // Arguments arrive as one object matching the JSON schema.
        // Return a string, or anything JSON can represent.
        return Array(args.times || 1).fill(args.text).join(" ");
      }

- Exported agent files with Python tools import unchanged; their tools are marked and refused the same way.

__TAIL__

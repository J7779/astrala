# Status: protect (protected build: native code instead of source)

> Removed on 2026-12-10: the Python code protection (Cython build) has nothing to protect any more; the C++ app is
> built and checked by `deploy/macos/build_app.sh` / `astrala-pack` (docs/MACAPP.md). Kept as history.

Date: 2026-12-09. Built and run on this Mac (Apple silicon, macOS 27.2, Python 3.14.10 from python.org, Xcode clang 21).

**Question from the owner:** rewrite Astrala in C++ so the code cannot be stolen? **Answer:** a rewrite is not realistic
(the app is built on Python-only libraries: MLX-LM, MLX-VLM, MLX-Audio, FastAPI), but Astrala's *own* code can be
compiled to native machine code at build time. That is what `--protect` does:

```sh
.venv/bin/python tools/protect_build.py --setup                 # once: pinned Cython + esbuild into .test-data/protect-tools
.venv/bin/python tools/build_macapp.py --protect                # dist/Astrala.app + .dmg, protected
.venv/bin/python tools/build_macapp.py --protect --out .test-data/protect-out    # what the tests use
.venv/bin/python tools/protect_build.py --scan dist/Astrala.app # lists any own .py/.pyc/map left in a bundle
```

## What the protected build does

| Item | How | Result (last build) |
|---|---|---|
| Own Python → native | Every module of `astrala/` (incl. `features/`, `providers/`, `auth/`), `server.py` and the runtime `tools/*.py` is translated with **Cython 3.3.2** to C and compiled with **Xcode clang** (`-O2`, arm64) into `<name>.cpython-314-darwin.so`; local symbols stripped (`strip -x`); docstrings left out (`--no-docstrings`); `.py` deleted | **125 native modules**, 0 bytecode-only, 0 excluded. ~45 s with 6 jobs |
| Programs | Modules started as programs get a generated launcher `.py` (≤ 10 lines, no product code) that imports the compiled module and runs its former `if __name__ == "__main__":` block (renamed `__protect_main__` at build time): `server.py` (run by the menu bar app and re-executed by `/api/engines/restart`), `astrala/guardian.py` (`python -m astrala.guardian`), `astrala/migrate.py` (`python -m astrala.migrate`), `astrala/tool_runner.py` (`python -I tool_runner.py`), `astrala/modelsafety.py` (loaded by file path from the audio worker), `tools/audiogen_worker.py`, `tools/threed_worker.py`, `tools/astrala_cli.py`, `tools/astrala_mcp_stdio.py` | 9 launchers. The menu bar app and the restart code need **no change**: they still run `app/server.py` |
| Worker interpreters | `audiogen_worker` runs under the app's own Python. `threed_worker` runs under `engines/threed/venv`, which `astrala/threed.py` creates with `sys.executable -m venv`, i.e. the bundled Python 3.14 — same ABI, so the native worker loads there (checked: `--help` runs; a real 3D job was not run, GPU busy). If `ASTRALA_THREED_PYTHON` points at a different Python version, the compiled worker cannot load there | compiled, not left as scripts |
| Dev-only tools left out | `tools/*.py` ship only if the app's code names them in a string (or `astrala_cli.py`, a user tool) | left out: `build_macapp.py`, `protect_build.py`, `route_table.py`, `make_shell_template.py`, `gpu_lock.py`, `sign_update_feed.py` (release signing tool) |
| Web UI | Own JS and CSS under `static/` (not `static/vendor/`) minified file by file with **esbuild 0.28.2** (`--minify`, `--legal-comments=inline`, `--charset=utf8`; `--format=esm` only for files with `import`/`export`, so module-level names are shortened; classic scripts `boot.js`, `sw.js`, `widget.js` keep their globals). No bundling, same file names, import specifiers and export names; no source maps | 91 files, 1.26 MB → 0.92 MB. The build compares the export list of all **52** ES modules before and after (esbuild bundle pass, which also fails on an import of a missing export) and refuses `eval`/`new Function` added by minification; licence comments are checked to survive |
| Stray files | `__pycache__`, `.map`, `.orig`, `.rej`, `.bak`, `.c`, `.pyx`, `tests/`, `docs/`, `.scratch/`, briefs: removed from the app folder | none were present in this tree |
| Fail loudly | After the steps the app folder is scanned; any own `.py` that is not a generated launcher, any `.pyc` not named by `--protect-allow`, any stray → build fails with the list. A module that does not compile fails the build with the compiler output and the hint to use `--protect-allow MODULE` (ships that module as `.pyc` only) | tested (unit test `test_compile_small_package_and_fail_loudly`, `test_protect_scan_cli`) |
| Import check | The build imports every native module with the bundled Python (scratch data folder) and requires `features.summary()` to report every feature module loaded and no errors | "125 native modules imported, 27 feature modules loaded, no errors" |
| Stack overflow guard | Compiled functions call each other on the C stack without CPython's recursion check: deep recursion that raises `RecursionError` in Python **crashed the process** (found by `test_knowledgex.py`: a 100 000-deep JSON upload → segfault in `extract._flatten`). Every function that is part of a call cycle within its module (58 functions in 26 modules) gets a first statement calling a tiny pure-Python function; entering a Python frame runs CPython 3.14's C-stack check, so the overflow becomes `RecursionError` again | the test passes on the compiled tree; unit test checks the transformation |

## Compatibility checks (Cython vs this code base)

Cython was chosen over Nuitka because it worked on the first try with every module and compiles in ~45 s (Nuitka
was not tried; a per-module Nuitka build of 125 modules is much slower, and nothing failed with Cython that would
need it). Needed settings: `annotation_typing=False` (otherwise Cython enforces annotations at run time, e.g.
`q: str | None = Query(None)` fails at import), `binding=True` (cyfunctions with `__signature__`, `__globals__`, so
FastAPI's signature inspection and dependency injection work), language level 3.

Verified by running the code: FastAPI routes defined in compiled modules (`async def` handlers, path/query/body
parameters, `Request` injection, `from __future__ import annotations`), async generators for SSE, dataclasses,
pydantic models, `inspect.iscoroutinefunction`/`signature` on compiled functions, `globals()[name]` (server.py), the
`importlib.import_module("astrala.features.<name>")` loader (27/27 load), monkeypatching through module attributes
(unit tests), `exec` with an explicit namespace (tool_runner).

`__file__` uses: a compiled module's `__file__` is its `.so` in the same folder, so every
`Path(__file__).resolve().parent(.parent)` (`paths.py`, `config.py`, `imagegen.py`, `threed.py`, `audiogen.py`,
`web.py` templates, `studiotest.py` agent_templates, `modelsx.py` render child) still finds the same folders. Two uses
point at a `.py` file and are covered by launchers: `customtools.py` `Path(__file__).with_name("tool_runner.py")`, and
`tools/audiogen_worker.py` loading `astrala/modelsafety.py` by path. `server.py`'s log config names
`server.JsonLogFormatter` when not `__main__` — the compiled module is named `server`, so that resolves.

## Tests run (all on this Mac, scratch data, free ports, fake model servers, no model loaded)

| What | Result |
|---|---|
| `tests/unit/test_protect_build.py` (11 tests: names, main-block transform, launchers, stack guards incl. executing the transformed code, scan, dev-tool selection, esbuild args, `--protect` arguments, `--scan` CLI, end-to-end compile of a small package with FastAPI-style async function, dataclass, `__file__` path, deep recursion → RecursionError, `-m` launcher, `--protect-allow` bytecode, offender detection) | **11 passed** |
| `tests/unit/test_macapp_build.py` with the changed `build_macapp.py` | **23 passed** |
| Default build (no `--protect`) into `.test-data/protect-default-out` (then deleted) | ok, ships source as before (130 `.py`) |
| `build_macapp.py --protect --out .test-data/protect-out` | ok, **116 s** (default build ~63–110 s; protect adds ~50 s), app **1.1 GB**, dmg **329 MB**; app folder 48 MB (source tree: astrala 7.6 MB + static 10 MB): the native modules are ~4× the size of the source; signature verifies; no checkout/home paths in the binaries (build path scan) |
| `tests/integration/test_protect_bundle.py` against a read-only copy (11 tests): no own source/bytecode/strays, docstrings absent from binaries, minified JS/CSS, vendor byte-identical, signature; server from the bundle: `/healthz`, `/`, static, all feature modules loaded with no errors and no tracebacks in the log; chat run streamed to the end (fake model); agent + knowledge upload + index + bm25 search (`/api/kb` and `/api/kbx`); one route per feature module (27) and Settings data routes; `/api/engines/restart` re-exec through the launcher (same pid, new boot id); tool_runner under `-I`; guardian with `-m` kills its child when the parent dies; workers and CLI tools import; server mode: `--create-admin`, login, user refused on admin route, anonymous refused; browser (Playwright + Chrome): Code, Agents, Create, Models pages and Settings dialog with no console errors | **11 passed** |
| `tests/integration/test_macapp_bundle.py` with `ASTRALA_MACAPP_APP=.test-data/protect-out/Astrala.app` (menu bar app from the dmg copy: start/stop/restart, crash backoff, port busy, single instance, no orphans) | **5 passed** |
| `tests/unit` run against the compiled tree (`tests/` copied next to the compiled `app/`, so `ROOT` is the compiled tree) | see below |

Unit tests on the compiled tree: **1895 tests, 1870 passed, 22 failed, 3 collection errors** (132 s). Every failure
is a test that needs a file the protected app does not contain, none is a behaviour difference of the compiled code:
3 collection errors import dev tools that are not shipped (`build_macapp`, `protect_build`, `sign_update_feed`);
`test_deploy_artifacts` (13) and `test_appx_launcher` (1) need `deploy/`; `test_engines` (3) need `requirements.txt`
and `.git` (maintainer switch); `test_appx` (2) read the source text of `static/sw.js` / the theme CSS, which is
minified; `test_audiogen` (2) read `astrala/audiogen.py` as text / set `GUARD` on the launcher module of a worker
loaded by file path (the compiled worker reads its own global). An earlier run on the compiled tree found a real
problem (segfault on deep recursion, fixed by the stack guards above).

Performance (bundled Python, same machine, best of 3): `import server` 0.45 s protected vs 0.35 s source when warm
(1.4 s on the very first start: 125 signed `.so` files are loaded and checked); `extract` of 20 000 JSON records
12 ms vs 13 ms; `redact_obj` on 20 000 objects 0.48 s vs 0.48 s. No measurable change in request handling; the
heavy work is in MLX/numpy/regex C code either way.

## What it protects against, and what it does not

- **Casual reading and copying: yes.** There is no `.py` or `.pyc` of Astrala's code in the app (only the launchers,
  ≤ 10 lines each, no logic). Logic, control flow and comments are gone; docstrings are not compiled in.
- **A determined reverse engineer: slowed down, not stopped.** The `.so` files are ordinary machine code that a
  disassembler/decompiler (Ghidra, IDA) reads; Cython's generated C has recognisable patterns. Rebuilding readable
  Python from it is laborious, but possible for a motivated person.
- **Still readable / recoverable:** names of modules, functions, classes, arguments and globals (Python needs them at
  run time: `inspect.signature` and `dir()` on an imported module show them); string constants — route paths, SQL,
  error messages, prompts and agent instructions — are stored compressed in the `.so` by Cython (not visible with
  `strings`, e.g. 0 hits for `/api/` in `server.so`) but are trivially recovered by importing the module or
  decompressing; the Jinja templates (`astrala/templates/*.html`), `agent_templates/`, JSON data, locales,
  `whatsnew.json`, `update_feed.json`, README.md, `astrala.example.toml`, `requirements.txt/.lock` (data, shipped as
  they are); the OpenAPI schema the running server serves.
- **The JavaScript runs in the customer's browser** and can always be read: minification removes comments,
  whitespace and local/module-level names, but a pretty-printer makes it readable again; strings, export names and
  the API calls stay. Treat the web UI as public.
- Nothing is encrypted (encryption of strings/code would need the key in the same bundle: no real protection).
- Licensing/terms of sale and a licence check are separate questions; this build only removes readable source.

## Tools and downloads (this session; the owner approved PyPI/npm for build tools)

- PyPI: `cython==3.3.2` (wheel `cython-3.3.2-cp314-cp314-macosx_11_0_arm64.whl`, 3.1 MB) into
  `.test-data/protect-tools/venv` (created with `.venv/bin/python -m venv`; `.venv` untouched).
- npm: `esbuild@0.28.2` (147 KB) + `@esbuild/darwin-arm64@0.28.2` (10.6 MB, the native binary) into
  `.test-data/protect-tools/npm` (npm's install script was not run; the build calls the platform binary directly).
- Xcode's clang (`Apple clang version 21.0.0`), `strip`. Nothing goes into the repository or the bundle.
- Total tools folder: 44 MB. `tools/protect_build.py --setup [--tools DIR]` recreates it (pinned versions; the
  build refuses other versions). Override the location with `--protect-tools DIR` or `ASTRALA_PROTECT_TOOLS`.

## Not done / not verified

- A real model, image/audio/3D/video generation job inside the protected app (GPU busy; workers were only started
  with `--help`). The 3D worker under a real `engines/threed/venv` was not run.
- Cross-module recursion (A in one module calling B in another calling A) is not guarded; a very deep such chain
  could still crash instead of raising RecursionError. None is known in the code.
- Developer ID signing / notarization of a protected build (same code path as the default build; not run).
- Nuitka was not evaluated by building (Cython worked for everything).

## Requests for the lead

1. `tools/audiogen_worker.py` `_model_guard()`: loading `astrala/modelsafety.py` by **file path** breaks when the
   module is compiled; the protected build covers it with a launcher, but a sturdier form is: try
   `importlib.import_module("astrala.modelsafety")` after inserting `Path(__file__).resolve().parents[1]` into
   `sys.path` (it is stdlib-only, so importing it does not pull in the app), and fall back to the file path.
2. New code that **starts a Python module as a program** (`python -m astrala.x`, `python path/to/x.py`) or **loads a
   module by file path** must be added to `ENTRY_POINTS` in `tools/protect_build.py`; otherwise the protected build
   still builds (the build only warns via `main_blocks_not_entry` in `protect-report.json`) but that program will not
   run. `tests/unit/test_protect_build.py::test_entry_points_cover_every_main_block_the_app_runs` checks the known ones.
3. `.gitignore`: `.test-data/` is already ignored (tools and test outputs live there).
4. Release process: run `tests/integration/test_protect_bundle.py` and `ASTRALA_MACAPP_APP=… test_macapp_bundle.py`
   against every protected build before shipping it.

## Lines for README and STATUS

README:
> **Protected build**: `.venv/bin/python tools/build_macapp.py --protect` ships Astrala's own Python code compiled to
> native machine code (Cython + clang, no `.py`/`.pyc`) and its web UI minified. See docs/MACAPP.md "Protected build".

STATUS:
> protect: `build_macapp.py --protect` — 125 own modules → native `.so` (Cython 3.3.2), 9 launchers, JS/CSS minified
> (esbuild 0.28.2, exports verified), build fails on any leftover own source; protected app passes
> test_protect_bundle.py (11) and test_macapp_bundle.py (5); unit tests 11 + 23 passed.

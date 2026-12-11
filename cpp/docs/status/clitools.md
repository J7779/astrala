# NP-06 clitools: `astrala` and `astrala-mcp-stdio` (C++, no Python)

## What exists

| Program | Sources | Port of |
|---|---|---|
| `astrala` | `cpp/src/tools/cli/{main,cli,args}.cpp`, `args.hpp` | `tools/astrala_cli.py` |
| `astrala-mcp-stdio` | `cpp/src/tools/mcp_stdio/{main,bridge}.cpp` | `tools/astrala_mcp_stdio.py` |

Build rules and the shared helpers: `cpp/src/clitools/{CMakeLists.txt, common.cpp}` (library `astrala_clitools`,
DEPS base netclient; libcurl through netclient). Public headers `cpp/include/astrala/clitools/{common,cli,mcp_stdio}.hpp`
(namespace `astrala::clitools`): `cli::run(args, env, io, interrupt, seams)`, `mcp_stdio::run(args, env, io, seams)`,
`cli::help_text()`, `cli::valid_run_id()`, `Env`, `Io`, `Seams` (tests only), `write_fd`, `terminal_safe`, `py_str`,
`py_strip`, `first_code_points`, `parse_url`, `is_loopback_host`, `url_for_message`, `header_safe_secret`, `Secret`,
`wipe_string`. Tests: `cpp/tests/clitools/` (`test_clitools`, ctest name `clitools`).

Configure with the server list plus `clitools` (and `helperkit`, which feat_helpers now needs):
`ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;platform;docs;media;ws;license;app;server;feat_actions;feat_agent;feat_apicompat;feat_appmgmt;feat_audio3d;feat_auth;feat_authx;feat_chats;feat_dataops;feat_devtools;feat_helpers;feat_localmodels;feat_mcp;feat_modelsx;feat_providers;feat_publish;feat_studiotest;feat_workspace;feat_runs;clitools;helperkit"`.
Without `server` in the list the server tests fail with REQUIRE (the binary path is empty).

### Why `cpp/src/clitools/` and not `cpp/src/tools/CMakeLists.txt`
NP-07 (buildtools) builds its programs in `cpp/src/tools/` too. I first wrote `cpp/src/tools/CMakeLists.txt` (15:49)
and overwrote NP-07's file of 15:43 without knowing it existed; I put back what their build folder shows of it (target
`astrala-gpu-lock` from `gpu_lock/main.cpp`, `ASTRALA_REPO_ROOT`) with a note at the top, and moved my rules to my own
folder `cpp/src/clitools/`. NP-07 also replaced `cpp/tests/tools/{main.cpp,support.hpp}` while my tests were there;
those two files are theirs now, mine moved to `cpp/tests/clitools/`. NP-07 should check `cpp/src/tools/CMakeLists.txt`.

## Same as Python
- Commands `run` (default) / `models` / `chats` / `status`; every flag (`--url --key-file --timeout --output-format
  --json -q/--quiet --model --agent --cwd --mode --max-turns --no-tools --allow --session --detach --limit -h`);
  argparse rules (unique-prefix abbreviations, `--opt=value`, intermixed positionals, `--`, negative numbers and words
  with spaces are positionals, `-qh` clusters, argparse error texts, usage + `astrala-cli: error: ...`, exit 2).
- Output formats text / json / stream-json byte-compatible with Python's `json.dumps(..., ensure_ascii=False)`
  (`python_json_dumps`); text-mode stderr lines `[tool] ... [:200]`, `[approval] ...`, `[notice]`/`[error]`,
  `[queued] waiting for a free slot…`; sub-agent events (`parent`) hidden in text mode.
- Exit codes 0/1/2/3/4/130; 401 -> 4; 403 whose detail contains "key" -> 4; other >= 400 -> 1 with
  `Server refused (<status>): <detail or text[:300]>`; transport errors -> 3 `Cannot reach Astrala at <url>/: <class>`.
- `ASTRALA_URL`, `ASTRALA_API_KEY` (stripped), key file (`--key-file`, default `~/.config/astrala/api_key`; refused when
  group/other bits are set: `... can be read by other users. Run: chmod 600 ...`); a key is never sent over plain http
  to a host that is not loopback (`localhost`, `*.localhost`, 127/8, ::1, ::ffff:127/104).
- stdin attached to the prompt (``prompt\n\n```\nstdin\n```  ``), 1,000,000-byte limit, UTF-8 repaired as
  `errors="replace"`; `--cwd` sent as `abspath(expanduser())`; `--allow a, b,` split and stripped; `--limit` clamped
  1..500; `--max-turns` outside 1..200 -> exit 2.
- The run is followed live (`GET /api/runs/<id>/events`, `id:`/`data:` lines, `Last-Event-ID`), reconnect after a
  drop with the backoff `min(2^tries * 0.2, 3)` s, `Lost the connection to the server.` (exit 3) after 5 reconnects;
  Ctrl-C cancels the run on the server (`POST /api/runs/<id>/cancel`), prints `Cancelled.`, exit 130; a closed stdout
  ends with exit 0.
- Bridge: `ASTRALA_URL` (default, trailing `/` removed), `ASTRALA_API_KEY` must start with `ak_` (same message, exit
  2); one stdin line = one POST to `/v1/mcp` with `Content-Type: application/json`, `Accept: application/json,
  text/event-stream`, `Authorization: Bearer`; blank and non-JSON lines skipped; notifications (no `id`) and batches
  POSTed but not answered; JSON-RPC 2.0 answers passed through as `json.dumps` writes them; anything else becomes
  `{"jsonrpc": "2.0", "id": <id>, "error": {"code": -32000, "message": "Astrala answered HTTP <status>: <error or
  detail>[:300]"}}`; unreachable -> status 0 and `astrala-mcp: cannot reach <url>: ...` on stderr; timeout 600 s per
  connect/read; universal newlines; exit 0 when stdin ends.

## Deliberate differences (all are refusals or crash fixes)
CLI:
1. A 3xx answer is never followed and is a refusal (exit 1 `The server answered with a redirect (<status>); it is not
   followed.`), in API calls and in the event stream. (httpx did not follow either, but then parsed the body.)
2. An answer that is not a JSON object, an event that is not a JSON object, a run id that is not `[A-Za-z0-9_-]{1,128}`
   (it is put in URL paths), an answer over 16 MB, an event line over 4 MB: exit 1 with a message (Python: traceback).
3. Time limits Python did not have (`read=None`): a buffered call fails after 4 x `--timeout` without a byte (min 1 s)
   and after 10 x `--timeout` in all (min 5 s; default 300 s); the event stream reconnects after
   max(4 x `--timeout`, 45 s) without a byte (the server sends a keep-alive every 15 s).
4. Server URL with user info or with `?`/`#` refused (exit 2; httpx would have sent the user info as Basic auth).
5. Key file must be a regular file of at most 64 KB; a key with characters that cannot be a header value is refused
   (exit 2, the key is not printed).
6. `--key-file` cannot be abbreviated (Python took `--key ak_...` for `--key-file ak_...` and printed
   `Key file not found: ak_...`); an unrecognised option is echoed without its `=value`.
7. Server text written to stderr (and to stdout when stdout is a terminal) has C0/C1 controls, DEL, bidi overrides
   replaced by `?` (escape-sequence injection from a model or a hostile server).
8. Trust store: the system's (libcurl + SecureTransport) instead of certifi's bundle. Verification always on.
9. Python's docstring says `--cwd` / `--mode auto` with a key exit 1; its `check()` gives 4 (the server's 403 text
   contains "key"). Ported as the code does (4); the test asserts 4.
10. Program name in messages stays `astrala-cli` (usage, `astrala-cli: ...`) and the User-Agent `astrala-cli/1`, so
    scripts that parse stderr keep working; the executable is `astrala`.
Bridge:
11. `ASTRALA_URL` must be http(s) with a host and no user info, and plain http only to loopback (exit 2). Python sent
    the key over plain http to any host and accepted any urllib scheme.
12. Redirects are not followed (urllib followed 301/302/303 to any host WITH the Authorization header); a 3xx is an
    ordinary non-JSON-RPC answer (`Astrala answered HTTP 302: `).
13. A stdin line over 16 MB is skipped (note on stderr), an answer over 16 MB becomes the error answer
    `Astrala's answer is larger than 16 MB.`; invalid UTF-8 on a line skips the line (Python: UnicodeDecodeError,
    exit 1); a closed stdout ends with exit 0 (Python: BrokenPipeError traceback).
14. `--help` prints a short usage (Python ignored all arguments); User-Agent `astrala-mcp-stdio/1` (urllib's before).
Not added: a key prompt without echo (Python has none; the key comes from the environment or the 0600 file only).

## Tests (`test_clitools`)
SEE_RESULTS

## Python test files these tests make obsolete
- `tests/integration/test_cli_runner.py`: all 7 tests ported with the same assertions (server_test.cpp), plus the
  live-follow test of `cpp/docs/patches/wp17-tests.patch` (`server_cli_follows_a_run_live`; the patch need not be
  applied).
- `tests/integration/test_mcpx_server.py`: only the stdio-shim lines at the end of
  `test_astrala_mcp_endpoint_with_sdk_client` (`server_mcp_stdio_shim_speaks_the_same_protocol`); the rest of that
  file tests the MCP server (feat_mcp), not this package.
- Not obsoleted, need another owner: `tests/integration/test_protect_bundle.py` (runs `tools/astrala_cli.py --help`
  and `tools/astrala_mcp_stdio.py --help` inside the packaged bundle: NP-07 should run the two C++ binaries instead),
  `tests/unit/test_protect_build.py` (keeps `astrala_cli.py` in the bundle list: NP-07).

## Requests for the lead / other packages
- Repository root `astrala-cli` (shell wrapper that runs `tools/astrala_cli.py`): point it at the built `astrala`
  binary, or delete it with the Python tree.
- feat_mcp (`cpp/src/feat_mcp/endpoint.cpp:634`, Python `astrala/mcp_server.py:400`): the Claude Desktop snippet
  still says `"command": "python3", "args": ["/path/to/astrala/tools/astrala_mcp_stdio.py"]`; it should name the
  `astrala-mcp-stdio` binary where NP-07 bundles it, with no args.
- NP-07: bundle `astrala` and `astrala-mcp-stdio` (targets in `cpp/src/clitools/`); check
  `cpp/src/tools/CMakeLists.txt` (see above).
- `cpp/src/helperkit/customtool.cpp:54` (NP-02, mid-edit at 16:2x) failed with `-Werror` (unused `python_line`); the
  server target did not build for a while; my mutation runs build only `astrala_clitools/fast test_clitools/fast`.

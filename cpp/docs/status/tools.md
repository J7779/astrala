# Builder "tools" (no-Python move, 2026-12-10): what replaced what

| Python / script | Replacement | Tested |
|---|---|---|
| cpp/helpers/interpreter.py (code interpreter) | `interpreter` program (src/helperkit/interpreter_main.cpp, JavaScriptCore) run by feat_devtools/interpreter.cpp under the deny-default profile (`sandbox-exec`, no network/fork/mach-lookup, writes only in the job folder), rlimits, wall clock, memory watchdog, output/disk caps | test_feat_devtools 51/0 (debug), test_helperkit 26/0 (debug, ASan, Release) |
| agent tool `python_run` | `javascript_run` (feat_devtools/tools.hpp kInterpreterTool), description says JavaScript, not Node, not Python | routes_test |
| cpp/helpers/custom_tool.py | `custom_tool` program (JavaScript, protocol v1) + `astrala_helperkit_net` (helperkit/customtool_http.hpp: core answer to ask("http"), public addresses only) | customtool_http_test (sandboxed, no network/no fork) |
| cpp/helpers/browser.py | `browser` program + library astrala_cdp (restored from engine-conversion-snapshot) | test_cdp (debug, ASan, Release), test_cdp_broker (debug) |
| cpp/helpers/template.py | `template` program + library astrala_jinja (restored) | test_jinja (all three) |
| cpp/helpers/astrala_helper.py | astrala_helperkit (helper side of protocol v1, restored) | test_helperkit |
| cpp/helpers/{mlx_chat,mlx_convert,mlx_speech,audiogen_worker,threed_worker}.py | none (MLX / 3-D removed by builder "media") | - |
| gen_unicode_tables.py, gen_unicode.py, gen_assets.py | checked-in .inc kept byte-identical (first line names the source: CPython 3.14.10 / Unicode 16.0.0; astrala/sharehtml.py + features/chatx.py); SHA-256 pinned in tests/buildtools/generated_data_test.cpp | test_buildtools |
| tools/astrala_cli.py, astrala-cli | `astrala` (src/tools/cli, src/clitools); ./astrala-cli now execs it | test_clitools unit/hostile/bridge pass; server_* need astrala-server in the configure |
| tools/astrala_mcp_stdio.py | `astrala-mcp-stdio`; feat_mcp client_snippets points Claude Desktop at Contents/MacOS/astrala-mcp-stdio | test_clitools bridge |
| tools/gpu_lock.py, dev_license.py, route_table.py, sign_update_feed.py, make_shell_template.py | astrala-gpu-lock, astrala-dev-license, astrala-route-table, astrala-sign-update-feed, astrala-shell-template (src/buildtools) | test_buildtools 29/0 |
| tools/build_macapp.py, deploy/macos/make_app.sh | deploy/macos/build_app.sh + astrala-pack (engines -> Contents/Resources/engines flat, tools -> Contents/MacOS, MLX removed) | pack tests need a Release astrala-server (skipped here); build_app.sh not run end to end |
| tools/protect_build.py, tools/{audiogen,threed}_worker.py | none needed (Python-bundle protection; removed engines) | - |
| licensing/reference_verify.py, licensing/tests/e2e_test.py | licensing/tests/e2e_test.cpp (independent check with Security.framework ECDSA) | licensing ctest 3/3 (89 checks) |
| macapp Swift starting Python, python.entitlements | np07 patch applied (C++ server only), entitlements file deleted | swiftc compile check |
| start.command | runs cpp/build-release astrala-server (builds it on first start) | zsh -n |
| Dockerfile, docker-compose.yml, .dockerignore | deleted: the core is macOS-only (Security, JavaScriptCore, CoreFoundation, sandbox-exec, Metal engines) | - |

Patches for files owned by others: cpp/docs/patches/tools-feat_helpers-cpp-helpers.patch,
cpp/docs/patches/tools-feat_agent-js-custom-tools.patch (tested in a scratch copy: test_feat_agent 90/0, the
host-level custom_tool tests 4/4).

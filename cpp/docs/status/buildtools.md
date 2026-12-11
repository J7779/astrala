# NP-07 buildtools: build and packaging tools without Python

Package: `cpp/src/buildtools/` (library `astrala_buildtools` + programs), tests `cpp/tests/buildtools/` (ctest
`buildtools`), scratch `.test-data/np07/<build>/`. Namespace `astrala::buildtools`.
Configure (all tools + all tests):
`-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_providers;feat_helpers;helperkit;license;buildtools"`.
Minimal (no feed signer, route-table/pack tests fall back to `cpp/build-wp01-rel` server): `"base;crypto;proc;license;textlib;buildtools"`.

## Replacements

| Python | C++ | Status |
|---|---|---|
| `tools/gpu_lock.py` | `astrala-gpu-lock -- CMD...` | done; same lock file `.test-data/gpu.lock`, flock, contents, exit codes; interop checked both ways with the Python one |
| `cpp/src/textlib/gen_unicode_tables.py` | checked-in `unicode_tables.inc` (pinned) | done, .py deleted |
| `cpp/src/feat_knowledge/gen_unicode.py` | checked-in `unicode_data.inc` (pinned) | done, .py deleted |
| `cpp/src/feat_chats/gen_assets.py` | checked-in `assets.inc` (pinned) | done, .py deleted |
| `tools/sign_update_feed.py` | `astrala-sign-update-feed` keygen/pubkey/sign/verify | done |
| `tools/dev_license.py` | `astrala-dev-license` keygen/issue/revoke/machine-code | done |
| `tools/route_table.py` | `astrala-route-table [--write\|--check]` | done (see request 1) |
| `tools/make_shell_template.py` | `astrala-shell-template [--check]` | done; byte-identical to the checked-in app.html |
| `tools/build_macapp.py` | `astrala-pack` (.app + .dmg, `--check APP`) | done for the parts that exist; see "NOT done" |
| `tools/protect_build.py` | none needed | Python-build-only (Cython protection of the Python bundle): delete |
| `tests/integration/test_macapp_bundle.py`, `test_protect_bundle.py` (what applies) | `pack_test.cpp`, `macho_test.cpp` | done |
| `tests/run_all.sh` | `cpp/tests/run_all.sh` | written; refusal paths run; full run and real stage NOT run (as instructed) |

Generated data: the three generators were re-run before deletion and reproduced the checked-in files byte for byte.
`generated_data_test.cpp` pins their SHA-256 and cross-checks the tables against the system ICU for every code point
assigned in Unicode <= 16.0 (private-use excluded: Apple's ICU gives vendor properties there). Data stays CPython
3.14.10 / Unicode 16.0.0.

## Security properties
Mutation-checked (check removed, a test failed): key folder inside the repository, W+X segment, stack protector,
Python file extensions, throwaway licence keys, codesign seal in --check. O_EXCL on key files is a second layer
behind an explicit exists-check, so removing either one alone is still caught by the other (not separately detectable).

- Private keys (Ed25519 feed key, P-256 licence key) are read only from an operator-given file path (16 KiB cap), never
  taken on the command line, never printed or logged, held in wiping buffers and zeroed with memset_s; key files are
  created O_EXCL mode 0600 and never overwritten; key folders and licence outputs inside the repository are refused.
- Ed25519 signing: RFC 8032, constant-time field arithmetic and scalar multiplication; RFC §7.1 vectors; every
  signature verified by the app's own `crypto::ed25519_verify`; signed feeds verified by `crypto::verify_update_feed`
  and `feat_helpers::parse_feed`; licences/revocations by `license::parse_and_verify[_revocations]`.
- Pack check (`astrala-pack --check`, also run inside pack and on the mounted dmg): no .py/.pyc/.pyo/.pyd/.pth, no
  site-packages/__pycache__/Python.framework/python* executables, no Python shebang, no Mach-O naming the Python C API;
  every Mach-O: arm64, PIE, stack protector, no W+X segment, no allow-stack-execution, ad-hoc signed with hardened
  runtime, no absolute non-system or relative library path, @rpath/@loader_path/@executable_path inside the bundle, no
  LC_DYLD_ENVIRONMENT, entitlements only `disable-library-validation` and only on programs linking a bundled dylib;
  no link leaving the bundle, nothing world-writable; plus `codesign --verify --deep --strict` (catches any changed,
  added or removed file).
- Ad-hoc signing only (`codesign --sign -`), never a keychain or identity. Refuses `<repo>/dist` without `--allow-dist`;
  refuses throwaway dev licence keys and `--license-required` without keys; update URL must be https with a key.

## Bundle layout (astrala-pack)
`Contents/MacOS/{Astrala,astrala-server}`, `Contents/Helpers/{<helpers>,astrala-engine}`,
`Contents/Resources/mlx/{libmlx.dylib,libjaccl.dylib,mlx.metallib}` (NOT Frameworks: codesign refuses the metallib
there and MLX loads it from beside libmlx; engine rpath `@executable_path/../Resources/mlx`),
`Contents/Resources/app` (= ASTRALA_ROOT: static/, astrala/templates, astrala/agent_templates,
astrala/update_feed.json, astrala/license_keys.json, bin/llama, engines/, README.md, astrala.example.toml),
`pack-report.json` beside the app with "missing" and "left_out" lists.
Proven: a stand-in engine built against cpp/third_party/mlx, packed, ad-hoc + hardened runtime, loaded the bundled
libmlx and mlx.metallib and ran a GPU add (`gpu sum 2.0`) through astrala-gpu-lock.

## Tests (ctest `buildtools`, 29 tests)
gpu_lock_test, generated_data_test, ed25519_sign_test, feed_tool_test, dev_license_test, text_tools_test,
macho_test (truncation/bit-flip fuzz of the Mach-O reader; 14 bundle-check rules each fired on a built case),
pack_test (full app + dmg with stand-in engine and helper; engine starts under hardened runtime; feed and keys
embedded; 5 tamper cases refused by --check; bad inputs refused).

## NOT done
- The app-launch test (launch Astrala.app with ASTRALA_APP_TEST, start/stop/quit, no orphans, taken port, restart
  backoff) is not written: the menu bar app refuses to start the server without a bundled Python (macapp/Sources is
  off-limits; patch below). `cpp/tests/feat_helpers/macapp` therefore not replaced yet.
- `tests/deploy/*.py`: Docker/Linux and the Python server; the C++ core is macOS-only. Not ported; `deploy/` files
  still name Python (lead decision).
- Real helper executables (NP-02) and the real `astrala-engine` (NP-01) were not packed (not built yet): optional
  inputs, reported as "missing". llama.cpp binary and engines/ likewise.
- `docs/SECURITY.md` route table: `astrala-route-table --check` reports it out of date against the C++ server (it was
  generated from the Python server); `--write` not run on docs/ (off-limits).
- Full `cpp/tests/run_all.sh` run not done (builds everything four times); real-model stage deliberately not run.
- The app's minimum macOS comes out as 27.0 (the server and libmlx are built for 27.0).

## Requests
1. core/server: add `"explicit": true|false` to `astrala-server --routes` rows (the Python table marked rows whose
   role was declared explicitly); until then every row shows as classified.
2. lead: apply `cpp/docs/patches/np07-macapp-no-python.patch` (macapp: no Python guard, no ASTRALA_HELPER_PYTHON,
   ASTRALA_HELPERS_DIR=Contents/Helpers; compiles); then the app-launch test can be written.
3. NP-02: helpers are packed into `Contents/Helpers/` and found via ASTRALA_HELPERS_DIR (in the patch).
4. NP-01: engine at `Contents/Helpers/astrala-engine`, MLX at `Contents/Resources/mlx/` (rpath rewritten by the packer).
5. lead: delete `tools/gpu_lock.py`, `tools/sign_update_feed.py`, `tools/dev_license.py`, `tools/route_table.py`,
   `tools/make_shell_template.py`, `tools/build_macapp.py`, `tools/protect_build.py` and the two integration tests once
   the owner switches; regenerate docs/SECURITY.md with `astrala-route-table --write`.
6. feat_helpers already compiles `cpp/src/buildtools/common/ed25519_sign.cpp` for its feed tests (fine; keep the path).

## Incident
Early on I wrote into `cpp/src/tools` and `cpp/tests/tools`, which NP-06 (clitools) was also using, and overwrote
NP-06's `cpp/tests/tools/support.hpp` (and possibly main.cpp). NP-06 has since moved to `cpp/src/clitools` and
`cpp/tests/clitools` with its own support.hpp; my files are now in `buildtools`. `cpp/src/tools/` still holds NP-06's
old `CMakeLists.txt`, `cli/`, `mcp_stdio/` (theirs; not touched). NP-06 should confirm nothing of theirs was lost.

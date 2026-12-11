# cleanup2: no Python under cpp/ (2026-12-10)

Every Python test fixture, generator, fake server and cross-check under `cpp/` was replaced by C++ (or zsh for
process glue). Where a test compared with the Python app, the Python side was run **once** (2026-12-10, repository
`.venv`, `python -I`, data in `.test-data/cleanup2/...`, never the real data folder) and its output checked in as a
golden; the C++ tests now compare with those goldens. `find cpp -name '*.py' -not -path '*/build*'` is empty.

## Goldens: what they are and how they were made

| Suite | Golden (under `cpp/tests/`) | Made by (removed script, one run) | Used by |
|---|---|---|---|
| base | `base/corpus/` (json, utf8, toml, url, encoding, time, redact, ini, pydumps, floatrepr; 1550 files) | `base/gen_corpus.py` | json/text/encoding/clock_ids/toml/log/ini tests (`ASTRALA_BASE_CORPUS`); a missing corpus is a failure |
| crypto | `crypto/fixtures/passwords_cpp.tsv`, `ecdsa_cpp.tsv` (C++-made, verified by Python) | `crypto/fixtures/check_cpp_outputs.py` (passed once) | password/signature tests check the C++ output against them; aead test re-seals Python containers byte-identically |
| db | `db/fixtures/python_core.fingerprint`, `python_first.db.gz`, `cpp_sample_rows.txt` | `db/tools/gen_fixtures.py` (+ `interop.sh`) | `db/interop.zsh` (ctest `db_interop`) |
| docs | `docs/fixtures/cpp_written.zip`, `cpp_written_many.head/.tail` (CPython's zipfile read them once); `x.py` renamed `x.py.input` | `docs/check_written_zips.py` | zip_test, extract_test (`input_fixture`) |
| feat_actions | `feat_actions/fixtures/vault_py/vault.key`, `act_secrets.tsv` | `feat_actions/vault_interop.py` | vault_test |
| feat_auth | `feat_auth/fixtures/python_data.db.gz`, `python_data.json` (with `made_at`), `python_login.html`, `python_error.html` | `feat_auth/crosscheck.py` (+ `.sh`) | `feat_auth/crosscheck.zsh` (clock set from `made_at`) |
| feat_authx | `feat_authx/fixtures/llama_python/`, `orrery_legacy/`, `orrery_python/`, `signin_python/`, `orrery_fuzz_python.json` | `feat_authx/py_migrate.py`, `py_authx.py` | migrate_test, binary_test; `fake_idp.py` became `fake_idp.cpp` |
| feat_chats | `feat_chats/fixtures/compat/py.db`, `py-export-alice.md/.json` | `feat_chats/compat.py` (+ `.sh`) | compat_test (export time normalised), conformance_test (footer date normalised) |
| feat_flows | `feat_flows/fixtures/state_python.json` | `feat_flows/state_interop.py` | compat_test |
| feat_imagegen | `feat_imagegen/fixtures/python.json` (already frozen) | `feat_imagegen/gen_fixtures.py` removed | fixtures_test; `test_v1_key_order.py` became `v1_key_order.cpp` (kit, real server) |
| feat_knowledge | `feat_knowledge/fixtures/` (tokenizers, tiny BERT models, `emb_ref.json`, `text_ref.json`, `tok_cases.json`, `kb-py/`, `kb_py_results.json`, `rerank_ref.json`) | `make_fixtures.py`, `make_rerank_fixture.py` (from git HEAD; they wrote to `.test-data/cpp-wp08/fixtures`, which no longer existed) | `ASTRALA_KB_FIXTURES` now points at the checked-in folder |
| feat_knowledge | `feat_knowledge/fixtures/kb_cpp_python_results.json`: Python's `Knowledge.search` on the base the C++ store built (282 results, 0 problems) | `feat_knowledge/check_cpp_kb.py` | kbcompat_test `cpp_built_kb_for_python` (same rules as the script) |
| feat_localmodels | `feat_localmodels/fixtures/presets_python/{ops,legacy,blank}.ini`, `read_ops.json` | `presets_interop.py write` / `read ops.ini` | units_test `presets_byte_for_byte_with_python` |
| feat_publish | `feat_publish/fixtures/compat_python/astrala.db`, `py.json` (with `made_at`) | `feat_publish/compat.py py`; `compat.py check` passed once on the C++-written data | compat_test: tokens re-signed at `made_at` must equal Python's byte for byte; key hash / prefix / snapshot forms |
| netclient | `netclient/fixtures/hf_python/scan_of_cpp_cache.txt`, `load_of_cpp_cache.txt`, `python_cache.tar.gz` (a cache written by `hf_hub_download` from the C++ fake hub), `scan_of_python_cache.txt` | `netclient/hf_interop.py` (huggingface_hub) | hfcache_test |
| ws | `ws/fixtures/python_server_echo.bin.gz`, `python_client.bin.gz`, `python_server_for_client.bin.gz` (wire transcripts of websockets 17.4) | `interop_peer.py` + two throw-away recorders | interop_test (replayed over the in-memory pipe) |

## Fakes now in C++

- `tests/mini_http.hpp`: small threaded raw-socket HTTP/1.1 server for the fakes below.
- `feat_localmodels/fake_llama.cpp` (`astrala-test-fake-llama`), `fake_hub.cpp` (`astrala-test-fake-hub`); `python.hpp` → `fakes.hpp`.
- `feat_providers/fake_upstream.cpp` (`astrala-test-fake-upstream`, the kit's `fake_openai` + a /bodies port; built when the test kit is in the configure).
- `netclient/fake_hub.cpp` (`astrala-test-netclient-hub`), `netclient/tls_server.cpp` (`astrala-test-tls-server`: the project's tls Listener behind a TCP front that reads the SNI from the ClientHello; built when `tls` is in the configure).
- `feat_authx/fake_idp.cpp` (`astrala-test-authx-fake-idp`).
- `feat_imagegen/v1_key_order.cpp` + `v1_key_order.cmake` (ctest `feat_imagegen.v1_key_order`, needs the kit and astrala-server); one deferred include line added at the end of `src/feat_imagegen/CMakeLists.txt`.

## UI

`static/js/settings/modelsx.js`: the "Convert & LoRA" tab (MLX conversion, routes gone) is now "LoRA adapters" (the
LoRA part, which still has `/api/modelsx/lora` routes). `cpp/tests/ui_suite/modelsx_ui_test.cpp:55` still lists the
tab name "Convert & LoRA" and needs "LoRA adapters" (ui_suite is not this builder's to edit).

## Not done / known

- `cpp/tests/tls/support.cpp` still writes and runs an embedded Python TLS client (`kClientPy`, `ASTRALA_TLS_PYTHON`
  in `src/tls/CMakeLists.txt`). It is not a `.py` file under cpp/ and was not in this brief.
- `netclient` `real_cache_scanned_read_only`: the comparison with huggingface_hub on the machine's real cache cannot
  be a golden; the test now checks the scan's own consistency (read-only, blob sizes).
- `ws`: our server answers a close with code 1000 and no reason; websockets repeats the reason. Every other frame is
  byte-identical to the websockets server's.
- Pre-existing failures seen, not from this work: `feat_authx` `oidc_ported_presets_are_complete` (entra preset
  issuer `{entra}/{tenant}/v2.0`); other builders' `*_ported_test.cpp` files were mid-edit at times.
- Index incident: during the feat_db work `git rm --cached cpp/tests/db/interop.sh` was run by mistake and undone at
  once with `git restore --staged`; the index is as it was.

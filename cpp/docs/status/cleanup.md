# Builder "cleanup" (no-Python move, 2026-12-10): leftovers of MLX, 3-D, TTS and the Python test tooling

## Changed
- feat_selftools: tools `astrala_speech_generate` and `astrala_model3d_generate` removed; generation kinds are
  image, music, video (create_job_status / create_job_cancel / create_list enum); create_models reports image, music,
  video; `_MODEL_ROUTES` (execute.cpp) without /api/threed/jobs; area label "Create (images, audio, video)". 72 tools.
  Fixtures (tests/feat_selftools/fixtures/*.json) frozen and edited by hand (the two tools, their matrix cells and
  validation cases removed; "speech"/"model3d" kind cases now "music"/"video"); gen_fixtures.py deleted.
- feat_modelsx: the HF -> MLX conversion removed (convert.cpp, Converter / ConvertDeps / ConvertSpec / convert_*;
  routes /api/modelsx/convert{,/estimate,/cancel} now 404; route policy without "convert"). No GGUF function lived
  there. Tests: convert_test.cpp, the golden "convert*" cases, compat.py (Python data cross-check, dropped),
  golden_modelsx.py, golden_templates.py, fixtures/fake_mlx_convert.py deleted; template_test uses the C++ `template`
  helper of the build (WP19_HELPERS_DIR); new test routes_mlx_conversion_is_gone.
- feat_dataops: "delete my data" still removes old voice samples (audiogen/voices/<user>) and the rows of the old
  tables threed_models / audiogen_voices; media_delete_test creates those tables as an old data folder has them (no
  threed feature). Archive cross-check by Python replaced by `/usr/bin/unzip -tqq` on the archives the tests write.
  crosscheck.py, http_probe.py (manual probe, not ported), make_archive_fixtures.py, make_redact_fixtures.py deleted.
- feat_apicompat: no CMake dependency on feat_helpers (the test target links it: the tests install the helpers
  feature); comment of make_local_speech updated (whisper-cli); tests/feat_apicompat/main.cpp and
  tests/feat_helpers/main.cpp set ASTRALA_DATA to a scratch folder; log_parity.py, wire_compare.py deleted.
- feat_agent: cpp/docs/patches/tools-feat_agent-js-custom-tools.patch applied.
- feat_mcp: fake servers are C++ programs (tests/feat_mcp/fixtures/fake_http.cpp -> astrala-test-mcp-fake-http,
  fake_stdio.cpp -> astrala-test-mcp-fake-stdio; same modes as the Python ones); routes_test drives the
  astrala-mcp-stdio program; units_test: the Python cross-check (crosscheck.py, py_data.py) is replaced by
  client_snippets_use_the_cpp_stdio_bridge. static/js/settings/mcpx.js texts: astrala-mcp-stdio, JavaScript /
  javascript_run.
- app/store.cpp: default settings without media_tts_model, media_tts_voice, generation_max_seconds_3d,
  threed_tokens_per_model, threed_daily_models (fixture settings_defaults.json and hooks_test updated;
  make_fixtures.py / make_settings_defaults.py deleted). proc/environment.cpp: comment only (see below).
- proc: tests/proc/fixtures/child.cpp (astrala-test-proc-child) replaces scripts/child.py; demo_helper.cpp
  (astrala-test-proc-demo-helper, on astrala_helperkit) replaces fixtures/demo_helper.py; the 16 helper-protocol
  tests that reported SKIP run again.
- feat_helpers: appupdate tests sign feeds with the test kit's Ed25519Key and serve them with kit::FakeFeed
  (test_feat_helpers links astrala_http_suite); fixtures/*.py, programs_tests/ (tests of the removed Python helper
  programs) and macapp/test_macapp_cpp.py (tests of the Python tools/build_macapp.py) deleted.
- Frozen-fixture generators deleted (fixtures stay): crypto, docs, feat_actions, feat_chats, feat_devtools (2),
  feat_flows, feat_knowledge (2), feat_providers, feat_publish, feat_runs, feat_studiotest (2), media, textlib,
  src/feat_knowledge/gen_unicode.py, src/textlib/gen_unicode_tables.py.

## Not done
See the final report of the builder (remaining *.py list, engines/threed, engines/sdcpp, bin/llama still referenced).

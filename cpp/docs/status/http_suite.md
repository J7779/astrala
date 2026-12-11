# http_suite (builder tests-http, 2026-12-10)

Ports of tests/security, tests/integration and tests/deploy to C++ tests that drive the real astrala-server binary.
Per-test mapping and the failing tests with their assertions: cpp/tests/http_suite/PORTED.md.

## Layout
- cpp/src/http_suite/CMakeLists.txt: library astrala_http_suite (harness, cpp/tests/http_suite/kit/), the fakes
  (astrala-fake-openai, -mcp-stdio, -audiogen-engine, -sd-cli, -sd-video, astrala-mock-oidc, astrala-junit-compare),
  test_http_suite (harness self-tests), one executable per ported file: http_<group>_test_<name>, ctest
  <group>.test_<name>, labels http_suite + group. Picked up by the existing glob in cpp/CMakeLists.txt; that file was
  not edited. Server dependency and in-process parts (<group>_suite/*.cmake) are added in a deferred call.
- cpp/tests/security_suite/, cpp/tests/integration_suite/ (cpp/tests/deploy_suite/ removed: Docker dropped).
- Origin: harness and ports taken from the tag engine-conversion-snapshot (cpp/tests/kit, cpp/tests/conformance,
  cpp/tests/testkit) and adapted; test_videogen_server is new.

## Safety
- Every server gets ASTRALA_DATA under .test-data/tests-http/; kit::require_scratch_data() refuses to start
  astrala-server (Server::start and run_command) without ASTRALA_DATA inside .test-data/.
- Servers run offline (ASTRALA_TEST_OFFLINE=1) with a scratch HOME. Real-model tests skip unless ASTRALA_KIT_REAL_MODEL=1.
- ASTRALA_KIT_RESULTS_DIR=<dir> makes each executable write <dir>/<program>.tsv (status, test, message).

## Results (live tree, 2026-12-10, builder fixes; own build folders cpp/build-fixes[-asan|-rel])
- Debug, label http_suite: 58 entries, 53 pass + 7 skipped entries (real models / tools not installed), failing only
  integration.test_media (3 tests: the TTS settings and remote /v1/audio/speech changed with the TTS removal; needs
  re-specifying with that work). The 21 failures listed before are fixed or re-specified (PORTED.md).
- ASan (suite, server and helpers all ASan): as debug, plus security.test_round5_exec net511 (a fork-without-exec
  child crashes in libsystem_trace under ASan; passes in debug and release).
- Release: as debug (only integration.test_media fails in the label).

## Not done
- tests/integration/test_videogen_real.py not ported (real models).
- integration.test_media needs re-specifying for the removed TTS settings.

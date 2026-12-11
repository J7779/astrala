# Built programs the integration ports start (builder finalize). /v1/rerank in test_imagegen_server: the feat_localmodels fake llama-server (tests/feat_localmodels/fake_llama.cpp,
# --rerank mode) is installed as the test server's astrala-engine. Only when that fake is in the configure.
if(TARGET http_integration_test_imagegen_server AND TARGET astrala-test-fake-llama)
  add_dependencies(http_integration_test_imagegen_server astrala-test-fake-llama)
  target_compile_definitions(http_integration_test_imagegen_server PRIVATE I2_FAKE_LLAMA="$<TARGET_FILE:astrala-test-fake-llama>")
endif()

# test_cli_runner: the `astrala` command-line program of this build (clitools), so the test runs instead of skipping.
if(TARGET http_integration_test_cli_runner AND TARGET astrala)
  add_dependencies(http_integration_test_cli_runner astrala)
  target_compile_definitions(http_integration_test_cli_runner PRIVATE I2_CLI_BIN="$<TARGET_FILE:astrala>")
endif()

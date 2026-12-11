# astrala_feat_providers (WP-04): the model scheduler, OpenAI-compatible / Ollama / pool providers, the stream and
# tag parsers, model info (GGUF / MLX folders / server metadata), heavy GPU job queue and the usage ledger.
# The stream / tag parser alone (astrala/parser.py, providers/base.py TagParser): no network code, so the llama.cpp
# (WP-05) and MLX (WP-25) providers can link it without the HTTP providers.
astrala_library(feat_providers_parser
  SOURCES parser.cpp
  DEPS app)

astrala_library(feat_providers
  SOURCES modelinfo.cpp usage.cpp gpu_jobs.cpp openai_compat.cpp pool.cpp manager.cpp modelmeta.cpp
          routes.cpp register.cpp
  DEPS app feat_providers_parser netclient proc db)
target_include_directories(astrala_feat_providers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

get_filename_component(_fp_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_fp_build_name ${CMAKE_BINARY_DIR} NAME)
astrala_test(feat_providers SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/parser_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/modelinfo_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/modelinfo_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/scheduler_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/stream_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/misc_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/chatcore_providers_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/pool_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/routes_test.cpp)
target_include_directories(test_feat_providers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                       ${CMAKE_SOURCE_DIR}/tests/app)
target_compile_definitions(test_feat_providers PRIVATE
  ASTRALA_REPO_ROOT="${_fp_root}"
  ASTRALA_FP_SCRATCH="${_fp_root}/.test-data/cpp-wp04/${_fp_build_name}")

# The upstream fakes of stream_test.cpp (tests/feat_providers/fake_upstream.cpp) use the test kit, which is
# configured after this folder: built at the end of the configure when the kit is there, else the path stays empty.
function(astrala_feat_providers_fake_upstream)
  if(TARGET astrala_http_suite AND TARGET test_feat_providers)
    add_executable(astrala-test-fake-upstream ${CMAKE_SOURCE_DIR}/tests/feat_providers/fake_upstream.cpp)
    target_link_libraries(astrala-test-fake-upstream PRIVATE astrala_http_suite)
    add_dependencies(test_feat_providers astrala-test-fake-upstream)
    target_compile_definitions(test_feat_providers PRIVATE ASTRALA_FP_FAKE_UPSTREAM="$<TARGET_FILE:astrala-test-fake-upstream>")
  elseif(TARGET test_feat_providers)
    target_compile_definitions(test_feat_providers PRIVATE ASTRALA_FP_FAKE_UPSTREAM="")
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_feat_providers_fake_upstream)

# The core's HTTP test client (tests/app/support.cpp), compiled with the core's private include folder.
add_library(test_feat_providers_support OBJECT ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_providers_support PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests/app
                                                               ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_feat_providers_support PRIVATE astrala_app)
target_compile_definitions(test_feat_providers_support PRIVATE
  ASTRALA_APP_ROOT="${_fp_root}"
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${_fp_root}/.test-data/cpp-wp04/${_fp_build_name}/core")
target_link_libraries(test_feat_providers PRIVATE test_feat_providers_support)

# The parser library alone, as feat_agent / feat_helpers link it (no HTTP providers).
astrala_test(feat_providers_parser SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/parser_only_main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_providers/parser_test.cpp)
target_include_directories(test_feat_providers_parser PRIVATE ${CMAKE_SOURCE_DIR}/tests)

# astrala_feat_apicompat (WP-10): the OpenAI-compatible /v1 API, the Anthropic, Ollama and Responses API shapes, API
# key limits and the request log, speech / embeddings / media routes (features "apicompat_v1" 48, "media" 100,
# "apicompat" 101). Python: server.py (OpenAI-compatible API), astrala/features/{apicompat,media}.py,
# astrala/api_{anthropic,ollama,responses}.py, astrala/media.py.
astrala_library(feat_apicompat
  SOURCES shapes.cpp gate.cpp routes_v1.cpp routes_admin.cpp media.cpp local_speech.cpp audioin_v1.cpp mcp_gate.cpp publish_hook.cpp register.cpp
  DEPS app media crypto proc netclient feat_auth feat_providers feat_localmodels feat_audio3d)
target_include_directories(astrala_feat_apicompat PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_apicompat PROPERTIES ASTRALA_FEATURE_SET ON)
# Uploaded audio is probed and decoded in the sandboxed media child (feat_audio3d::probe_audio_child / decode_wav_child).
# The media folder may be configured after this one: checked at the end of configure.
function(astrala_apicompat_probe)
  if(TARGET astrala-media-probe)
    add_dependencies(astrala_feat_apicompat astrala-media-probe)
    if(TARGET test_feat_apicompat)
      add_dependencies(test_feat_apicompat astrala-media-probe)
    endif()
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_apicompat_probe)

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/feat_apicompat/main.cpp)
  file(GLOB _ac_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_apicompat/*_test.cpp)
  astrala_test(feat_apicompat SOURCES
    ${CMAKE_SOURCE_DIR}/tests/feat_apicompat/main.cpp ${_ac_tests}
    ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
  target_include_directories(test_feat_apicompat PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                             ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
  target_compile_definitions(test_feat_apicompat PRIVATE
    ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
    ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp10")
  # The tests install the helpers feature (astrala_features_helpers); the library itself does not use it.
  target_link_libraries(test_feat_apicompat PRIVATE astrala_feat_helpers)
endif()
# With feat_mcp in the build (configured after this folder, so checked at the end of configure): /v1/mcp's V1Gate test.
function(astrala_apicompat_mcp_test)
  if(TARGET astrala_feat_mcp AND TARGET test_feat_apicompat)
    target_sources(test_feat_apicompat PRIVATE ${CMAKE_SOURCE_DIR}/tests/feat_apicompat/mcp_gate_check.cpp)
    target_link_libraries(test_feat_apicompat PRIVATE astrala_feat_mcp)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_apicompat_mcp_test)
# Published agents' web keys on /v1 (feat_publish, configured after this folder): linked when it is in the build.
function(astrala_apicompat_publish)
  if(TARGET astrala_feat_publish)
    target_link_libraries(astrala_feat_apicompat PUBLIC astrala_feat_publish)
    target_compile_definitions(astrala_feat_apicompat PRIVATE ASTRALA_APICOMPAT_PUBLISH=1)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_apicompat_publish)

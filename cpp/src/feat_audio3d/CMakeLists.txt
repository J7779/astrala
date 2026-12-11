# astrala_feat_audio3d (WP-22): music generation (acestep.cpp children), audio input for chats, and the whisper.cpp
# speech-to-text runner (features "audiogen" 122, "audioin" 123). Text-to-speech, voice cloning and 3-D generation were
# removed with MLX (2026-12-10). Python: astrala/{audiogen,audioin}.py and astrala/features/{audiogen,audioin}.py.
astrala_library(feat_audio3d
  SOURCES common.cpp setup.cpp engines.cpp audiogen.cpp audioin.cpp routes.cpp register.cpp
  DEPS app media textlib proc platform feat_localmodels)
target_include_directories(astrala_feat_audio3d PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_audio3d PROPERTIES ASTRALA_FEATURE_SET ON)
# One heavy generation at a time across every generator: the shared gate of feat_providers (gpu_jobs) when that
# library is part of the build; otherwise a process-wide gate of this library (same FIFO semantics).
# feat_providers is configured after this folder (alphabetical order), so the check runs at the end of configure.
function(astrala_audio3d_gpu_gate)
  if(TARGET astrala_feat_providers)
    target_link_libraries(astrala_feat_audio3d PUBLIC astrala_feat_providers)
    target_compile_definitions(astrala_feat_audio3d PRIVATE ASTRALA_AUDIO3D_SHARED_GPU=1)
    message(STATUS "feat_audio3d: shared GPU gate (feat_providers)")
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_audio3d_gpu_gate)
if(TARGET astrala-media-probe)
  add_dependencies(astrala_feat_audio3d astrala-media-probe)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/feat_audio3d/main.cpp)
  file(GLOB _a3_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_audio3d/*_test.cpp)
  astrala_test(feat_audio3d SOURCES
    ${CMAKE_SOURCE_DIR}/tests/feat_audio3d/main.cpp ${_a3_tests}
    ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
  target_include_directories(test_feat_audio3d PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                       ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
  get_filename_component(_wp22_build ${CMAKE_BINARY_DIR} NAME)
  target_compile_definitions(test_feat_audio3d PRIVATE
    ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
    ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp22/${_wp22_build}"
    ASTRALA_A3_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_audio3d/fixtures"
    ASTRALA_A3_PROBE="$<TARGET_FILE:astrala-media-probe>")
  # The fake acestep.cpp / whisper.cpp programs (C++; behaves as ace-lm, ace-synth or whisper-cli by its name).
  add_executable(astrala-fake-audio-engine ${CMAKE_SOURCE_DIR}/tests/feat_audio3d/fake_engine.cpp)
  add_dependencies(test_feat_audio3d astrala-fake-audio-engine)
  target_compile_definitions(test_feat_audio3d PRIVATE ASTRALA_A3_FAKE_ENGINE="$<TARGET_FILE:astrala-fake-audio-engine>")
endif()

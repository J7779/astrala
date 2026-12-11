# astrala_feat_modelsx (WP-19): model tools — memory estimates and admission, pressure unloads, preload schedule, the
# arena (Elo), benchmarks, chat-template preview (template helper). The HF -> MLX conversion was removed with MLX.
# Python: astrala/modelsx.py, astrala/features/modelsx.py, astrala/bench.py.
astrala_library(feat_modelsx
  SOURCES logic.cpp template.cpp bench.cpp service.cpp routes.cpp register.cpp
  DEPS app crypto feat_providers feat_localmodels feat_apicompat)
target_include_directories(astrala_feat_modelsx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/feat_modelsx/main.cpp)
  file(GLOB _wp19_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_modelsx/*.cpp)
  astrala_test(feat_modelsx SOURCES ${_wp19_tests})
  target_include_directories(test_feat_modelsx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                     ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/tests/feat_providers)
  get_filename_component(_wp19_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
  get_filename_component(_wp19_build_name ${CMAKE_BINARY_DIR} NAME)
  target_compile_definitions(test_feat_modelsx PRIVATE
    WP19_REPO_ROOT="${_wp19_root}"
    WP19_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_modelsx/fixtures"
    WP19_SCRATCH="${_wp19_root}/.test-data/cpp-wp19/${_wp19_build_name}"
    WP19_HELPERS_DIR="${CMAKE_BINARY_DIR}/helpers")
  # The `template` helper program (src/jinja) is configured after this folder: depend on it at the end of configure.
  function(astrala_modelsx_late)
    if(TARGET template)
      add_dependencies(test_feat_modelsx template)
    endif()
  endfunction()
  cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_modelsx_late)
  # The core's HTTP test client (tests/app/support.cpp) and WP-25's helper host for the template / convert helpers.
  add_library(test_feat_modelsx_support OBJECT ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
  target_include_directories(test_feat_modelsx_support PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/tests)
  target_include_directories(test_feat_modelsx_support PRIVATE $<TARGET_PROPERTY:astrala_app,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_options(test_feat_modelsx_support PRIVATE $<TARGET_PROPERTY:astrala_app,INTERFACE_COMPILE_OPTIONS>)
  target_link_libraries(test_feat_modelsx_support PRIVATE astrala_flags)   # ASTRALA_<platform> definitions (tests/http/tsock.hpp)
  target_compile_definitions(test_feat_modelsx_support PRIVATE
    ASTRALA_APP_ROOT="${_wp19_root}"
    ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
    ASTRALA_APP_SCRATCH="${_wp19_root}/.test-data/cpp-wp19/${_wp19_build_name}/core")
  target_link_libraries(test_feat_modelsx PRIVATE test_feat_modelsx_support astrala_feat_helpers)
endif()

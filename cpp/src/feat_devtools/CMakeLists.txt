# astrala_feat_devtools (WP-16): the coding workbench (working directories, files, hardened git, review of agent
# edits, the command runner routes), the code interpreter's core side (sandbox profile, limits, watchdog) and the
# browser tool's core side (URL checks, the fetch broker for the browser helper).
astrala_library(feat_devtools
  SOURCES gitops.cpp engine.cpp interpreter.cpp browser.cpp routes.cpp register.cpp
  DEPS app feat_agent crypto netclient textlib proc db)
target_include_directories(astrala_feat_devtools PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# The command runner (feat_workspace, WP-15) is optional: without it the term routes answer 503.
# (feat_workspace's folder is added after this one, so the decision waits for the end of the configure.)
function(astrala_devtools_workspace)
  if(TARGET astrala_feat_workspace)
    target_link_libraries(astrala_feat_devtools PUBLIC astrala_feat_workspace)
    target_compile_definitions(astrala_feat_devtools PRIVATE ASTRALA_HAVE_WORKSPACE=1)
  else()
    target_compile_definitions(astrala_feat_devtools PRIVATE ASTRALA_HAVE_WORKSPACE=0)
  endif()
  # The interpreter / browser / screen / clipboard tools need feat_mcp (store_file, McpxExtras).
  if(TARGET astrala_feat_mcp)
    target_sources(astrala_feat_devtools PRIVATE ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tools.cpp)
    target_link_libraries(astrala_feat_devtools PUBLIC astrala_feat_mcp)
    target_compile_definitions(astrala_feat_devtools PRIVATE ASTRALA_HAVE_MCP=1)
  else()
    target_compile_definitions(astrala_feat_devtools PRIVATE ASTRALA_HAVE_MCP=0)
  endif()
  # The interpreter tests run the C++ `interpreter` program (src/helperkit, JavaScriptCore) when helperkit is configured.
  if(TARGET test_feat_devtools)
    if(TARGET interpreter)
      add_dependencies(test_feat_devtools interpreter)
      target_compile_definitions(test_feat_devtools PRIVATE ASTRALA_INTERPRETER_PROGRAM="$<TARGET_FILE:interpreter>")
    else()
      target_compile_definitions(test_feat_devtools PRIVATE ASTRALA_INTERPRETER_PROGRAM="")
    endif()
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_devtools_workspace)

file(GLOB _wp16_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_devtools/*.cpp)
if(_wp16_tests)
  astrala_test(feat_devtools SOURCES ${_wp16_tests})
  get_filename_component(_wp16_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
  get_filename_component(_wp16_build_name ${CMAKE_BINARY_DIR} NAME)
  target_include_directories(test_feat_devtools PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests ${CMAKE_SOURCE_DIR}/src
                             ${CMAKE_SOURCE_DIR}/tests/app)
  target_compile_definitions(test_feat_devtools PRIVATE
    ASTRALA_REPO_ROOT="${_wp16_root}"
    WP16_SCRATCH="${_wp16_root}/.test-data/cpp-wp16/${_wp16_build_name}")
  add_library(test_feat_devtools_support OBJECT ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
  target_include_directories(test_feat_devtools_support PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/tests)
  target_include_directories(test_feat_devtools_support PRIVATE $<TARGET_PROPERTY:astrala_app,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_options(test_feat_devtools_support PRIVATE $<TARGET_PROPERTY:astrala_app,INTERFACE_COMPILE_OPTIONS>)
  target_link_libraries(test_feat_devtools_support PRIVATE astrala_flags)   # ASTRALA_<platform> definitions (tests/http/tsock.hpp)
  target_compile_definitions(test_feat_devtools_support PRIVATE
    ASTRALA_APP_ROOT="${_wp16_root}"
    ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
    ASTRALA_APP_SCRATCH="${_wp16_root}/.test-data/cpp-wp16/${_wp16_build_name}/core")
  target_link_libraries(test_feat_devtools PRIVATE test_feat_devtools_support)
endif()

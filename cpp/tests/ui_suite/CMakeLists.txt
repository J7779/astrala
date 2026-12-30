# test_ui_suite: C++ ports of tests/ui/*.py (Playwright) -- see cpp/tests/PORTED_UNIT_UI.md.
# Drives the installed Google Chrome (or $ASTRALA_BROWSER) over the DevTools protocol against the real
# astrala-server on a random loopback port, with ASTRALA_DATA in .test-data/tests-unit/<build>/.
# Exit code 77 (ctest: skipped) when no browser or no server binary exists.
if(TARGET astrala-server AND TARGET astrala_base AND TARGET astrala_crypto)
  file(GLOB _ui_tests CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp)
  if(ASTRALA_WINDOWS)
    # The kit (uikit.cpp) starts the server and Chrome with posix_spawn, process groups and --remote-debugging-pipe on
    # descriptors 3/4: not ported. On Windows the suite is main.cpp alone, which reports itself skipped (77).
    set(_ui_tests)
    add_executable(test_ui_suite ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp)
  else()
    add_executable(test_ui_suite ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp ${CMAKE_CURRENT_SOURCE_DIR}/uikit.cpp ${_ui_tests})
  endif()
  target_link_libraries(test_ui_suite PRIVATE astrala_base astrala_crypto)
  if(NOT ASTRALA_WINDOWS)
    target_link_libraries(test_ui_suite PRIVATE sqlite3)   # uikit.cpp: the Advanced mode preference of the test accounts
  endif()
  target_include_directories(test_ui_suite PRIVATE ${CMAKE_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR})
  # port-ui2 files (ui2_support.hpp) and port-ui1 files (chat/appupdate_ported_test.cpp): the HTTP kit's fakes, its kit/tools engines, the feat_mcp fake stdio server.
  if(TARGET astrala_http_suite)
    target_link_libraries(test_ui_suite PRIVATE astrala_http_suite)
    target_compile_definitions(test_ui_suite PRIVATE UI_HAVE_KIT=1)
    foreach(_ui2_tool astrala-fake-sd-cli astrala-fake-sd-video astrala-fake-audio-engine astrala-test-mcp-fake-stdio)
      if(TARGET ${_ui2_tool})
        add_dependencies(test_ui_suite ${_ui2_tool})
      endif()
    endforeach()
    if(TARGET astrala-test-mcp-fake-stdio)
      target_compile_definitions(test_ui_suite PRIVATE UI_FAKE_MCP_STDIO="$<TARGET_FILE:astrala-test-mcp-fake-stdio>")
    endif()
    if(TARGET astrala-fake-audio-engine)
      target_compile_definitions(test_ui_suite PRIVATE UI_FAKE_AUDIO_ENGINE="$<TARGET_FILE:astrala-fake-audio-engine>")
    endif()
  endif()
  get_filename_component(_ui_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
  get_filename_component(_ui_build ${CMAKE_BINARY_DIR} NAME)
  target_compile_definitions(test_ui_suite PRIVATE
    UI_REPO="${_ui_root}"
    UI_SCRATCH="${_ui_root}/.test-data/tests-unit/${_ui_build}-ui"
    UI_SERVER_BIN="$<TARGET_FILE:astrala-server>")
  add_dependencies(test_ui_suite astrala-server)
  add_test(NAME ui_suite COMMAND test_ui_suite)
  set_tests_properties(ui_suite PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 2400 LABELS ui)
endif()

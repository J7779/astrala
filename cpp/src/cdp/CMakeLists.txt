# astrala_cdp (NP-03): headless Chromium through the Chrome DevTools Protocol over --remote-debugging-pipe, the port
# of cpp/helpers/browser.py (render.cpp) and the `browser` helper program built on NP-02's helperkit.
# System libraries only.
if(ASTRALA_MACOS)
  set(_cdp_os os_apple.cpp)
elseif(ASTRALA_WINDOWS)
  set(_cdp_os)   # Browser::launch is unavailable on Windows (core.cpp)
else()
  set(_cdp_os os_linux.cpp)
endif()
astrala_library(cdp
  SOURCES find.cpp pieces.cpp core.cpp session.cpp render.cpp ${_cdp_os}
  DEPS base)

# The helper program and the tests that drive it through proc::Helper need helperkit and proc, which are configured
# after this folder: decided at the end of the configure.
function(astrala_cdp_late)
  if(TARGET astrala_helperkit)
    add_executable(browser ${CMAKE_SOURCE_DIR}/src/cdp/browser_main.cpp)
    target_link_libraries(browser PRIVATE astrala_cdp astrala_helperkit)
    set_target_properties(browser PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/helpers)
  endif()
  if(TARGET test_cdp AND TARGET browser AND TARGET astrala_proc)
    target_link_libraries(test_cdp PRIVATE astrala_proc)
    target_compile_definitions(test_cdp PRIVATE CDP_HELPER_BIN="${CMAKE_BINARY_DIR}/helpers/browser")
    add_dependencies(test_cdp browser)
  endif()
  if(TARGET astrala_feat_devtools AND TARGET browser AND TARGET astrala_proc)
    add_executable(test_cdp_broker ${CMAKE_SOURCE_DIR}/tests/cdp_broker/main.cpp
                   ${CMAKE_SOURCE_DIR}/tests/cdp_broker/broker_test.cpp ${CMAKE_SOURCE_DIR}/tests/cdp/testserver.cpp)
    target_link_libraries(test_cdp_broker PRIVATE astrala_cdp astrala_feat_devtools)
    if(ASTRALA_WINDOWS)
      target_link_libraries(test_cdp_broker PRIVATE ws2_32)   # the loopback page server (tests/cdp/testserver.cpp)
    endif()
    target_include_directories(test_cdp_broker PRIVATE ${CMAKE_SOURCE_DIR}/src/cdp)
    get_filename_component(_cdpb_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
    get_filename_component(_cdpb_name ${CMAKE_BINARY_DIR} NAME)
    target_compile_definitions(test_cdp_broker PRIVATE CDP_HELPER_BIN="${CMAKE_BINARY_DIR}/helpers/browser"
                               CDP_SCRATCH="${_cdpb_root}/.test-data/np03/${_cdpb_name}")
    add_dependencies(test_cdp_broker browser)
    add_test(NAME cdp_broker COMMAND test_cdp_broker)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_cdp_late)

file(GLOB _cdp_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/cdp/*.cpp)
if(_cdp_tests)
  astrala_test(cdp SOURCES ${_cdp_tests})
  target_include_directories(test_cdp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  if(ASTRALA_WINDOWS)
    target_link_libraries(test_cdp PRIVATE ws2_32)   # the loopback page server (tests/cdp/testserver.cpp)
  endif()
  get_filename_component(_cdp_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
  get_filename_component(_cdp_build_name ${CMAKE_BINARY_DIR} NAME)
  target_compile_definitions(test_cdp PRIVATE
    CDP_SCRATCH="${_cdp_root}/.test-data/np03/${_cdp_build_name}")
  set_tests_properties(cdp PROPERTIES TIMEOUT 1500)
endif()

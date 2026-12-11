# astrala_http_suite: the HTTP test harness (cpp/tests/http_suite/kit/, include as "kit/<name>.hpp") that drives the
# real astrala-server binary — the C++ replacement of tests/harness.py, tests/client.py, tests/helpers.py,
# tests/conftest.py and the Python fakes — and the ports of tests/security, tests/integration and tests/deploy
# (one executable per Python file, the C++ test names equal the pytest names). Test code only; never linked into the
# product. Mapping: cpp/tests/http_suite/PORTED.md.
#
#   test_http_suite                the harness's own tests (label http_suite_self)
#   astrala-fake-*                 standalone fakes (OpenAI-compatible backend, OIDC, MCP stdio, engines, sd-cli)
#   http_<group>_<file>            cpp/tests/<group>_suite/test_<file>.cpp, ctest "<group>.<file>",
#                                  labels http_suite and <group> (ctest -L http_suite / -L security / ...)
#
# Every server a test starts gets ASTRALA_DATA in a fresh folder under .test-data/<owner>/<build>-<name>/ and a
# loopback port from ASTRALA_KIT_PORTS (default range in kit/env.cpp).
set(ASTRALA_KIT_OWNER "tests-http" CACHE STRING "Scratch owner folder under .test-data/ for the HTTP suites")

set(_kit ${CMAKE_SOURCE_DIR}/tests/http_suite/kit)
file(GLOB _kit_sources CONFIGURE_DEPENDS ${_kit}/*.cpp)
if(ASTRALA_MACOS)
  set(_kit_libs curl z xml2)
else()   # the RSA signing of the fakes (kit/test_crypto.cpp) uses OpenSSL here
  set(_kit_libs astrala::curl z astrala::xml2 astrala::openssl)
endif()
astrala_library(http_suite SOURCES ${_kit_sources}
  DEPS base http crypto ws proc
  LIBS ${_kit_libs}
  FRAMEWORKS Security CoreFoundation)
target_include_directories(astrala_http_suite PUBLIC ${CMAKE_SOURCE_DIR}/tests/http_suite)
get_filename_component(_kit_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(astrala_http_suite PUBLIC
  ASTRALA_KIT_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_KIT_BUILD="${_kit_build_name}"
  ASTRALA_KIT_OWNER="${ASTRALA_KIT_OWNER}"
  ASTRALA_KIT_TOOLS="${CMAKE_BINARY_DIR}/src/http_suite"
  ASTRALA_KIT_FIXTURES="${_kit}/fixtures"
  # src/server is configured after this folder (alphabetical); its output path is fixed by its own CMakeLists.
  ASTRALA_KIT_SERVER_BIN="${CMAKE_BINARY_DIR}/src/server/astrala-server${CMAKE_EXECUTABLE_SUFFIX}")

# Standalone fakes: kit/tools/<name>.cpp -> astrala-<name> (e.g. astrala-fake-openai).
set(_kit_tools "")
file(GLOB _kit_tool_sources CONFIGURE_DEPENDS ${_kit}/tools/*.cpp)
foreach(_src IN LISTS _kit_tool_sources)
  get_filename_component(_name ${_src} NAME_WE)
  string(REPLACE "_" "-" _exe "astrala-${_name}")
  add_executable(${_exe} ${_src})
  target_link_libraries(${_exe} PRIVATE astrala_http_suite)
  list(APPEND _kit_tools ${_exe})
endforeach()

set(_http_targets "")

# The harness's own tests.
file(GLOB _kit_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/http_suite/selftest/*.cpp)
if(_kit_tests)
  astrala_test(http_suite SOURCES ${_kit_tests})
  if(_kit_tools)
    add_dependencies(test_http_suite ${_kit_tools})
  endif()
  set_tests_properties(http_suite PROPERTIES LABELS http_suite_self SKIP_RETURN_CODE 77)
  list(APPEND _http_targets test_http_suite)
endif()

# Ports: one executable per Python test file.
foreach(_group IN ITEMS security integration deploy)
  file(GLOB _srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/${_group}_suite/test_*.cpp)
  foreach(_src IN LISTS _srcs)
    get_filename_component(_name ${_src} NAME_WE)
    set(_exe http_${_group}_${_name})
    add_executable(${_exe} ${_src})
    target_link_libraries(${_exe} PRIVATE astrala_http_suite)
    if(_kit_tools)
      add_dependencies(${_exe} ${_kit_tools})
    endif()
    add_test(NAME ${_group}.${_name} COMMAND ${_exe})
    set_tests_properties(${_group}.${_name} PROPERTIES LABELS "http_suite;${_group}" SKIP_RETURN_CODE 77 TIMEOUT 1800)
    list(APPEND _http_targets ${_exe})
  endforeach()
endforeach()

# Deferred to the end of the configure, when every target exists: the server dependency and the parts
# (<group>_suite/*.cmake) of ports that also call product libraries in process.
function(astrala_http_suite_finish)
  if(TARGET astrala-mcp-stdio AND TARGET http_integration_test_mcpx_server)
    add_dependencies(http_integration_test_mcpx_server astrala-mcp-stdio)
  endif()
  if(TARGET astrala-route-table AND TARGET http_security_test_route_policy)
    add_dependencies(http_security_test_route_policy astrala-route-table)
  endif()
  foreach(_t IN LISTS ARGN)
    if(TARGET astrala-server)
      add_dependencies(${_t} astrala-server)
    endif()
  endforeach()
  file(GLOB _parts ${CMAKE_SOURCE_DIR}/tests/security_suite/*.cmake ${CMAKE_SOURCE_DIR}/tests/integration_suite/*.cmake
       ${CMAKE_SOURCE_DIR}/tests/deploy_suite/*.cmake)
  foreach(_part IN LISTS _parts)
    include(${_part})
  endforeach()
endfunction()
cmake_language(EVAL CODE "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL astrala_http_suite_finish ${_http_targets})")

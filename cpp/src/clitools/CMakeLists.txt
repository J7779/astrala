# NP-06 clitools: the `astrala` command-line client (sources cpp/src/tools/cli/, port of tools/astrala_cli.py) and
# the MCP stdio bridge `astrala-mcp-stdio` (sources cpp/src/tools/mcp_stdio/, port of tools/astrala_mcp_stdio.py).
# This folder only holds the build rules and the shared helpers (common.cpp), so cpp/src/tools/CMakeLists.txt stays
# NP-07's. System libraries only (libcurl through astrala_netclient).
set(_tools ${CMAKE_SOURCE_DIR}/src/tools)
astrala_library(clitools
SOURCES common.cpp ${_tools}/cli/args.cpp ${_tools}/cli/cli.cpp ${_tools}/mcp_stdio/bridge.cpp
DEPS base netclient)
target_include_directories(astrala_clitools PRIVATE ${_tools}/cli ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/http)
if(ASTRALA_WINDOWS)   # CommandLineToArgvW (clitools::program_args); fileio_windows.cpp
  target_link_libraries(astrala_clitools PUBLIC shell32 astrala_http)
endif()

add_executable(astrala ${_tools}/cli/main.cpp)
target_link_libraries(astrala PRIVATE astrala_clitools)
add_executable(astrala-mcp-stdio ${_tools}/mcp_stdio/main.cpp)
target_link_libraries(astrala-mcp-stdio PRIVATE astrala_clitools)

# Tests (cpp/tests/clitools/): unit and hostile-server tests in process, the two programs as child processes against
# fakes, and against a real astrala-server on scratch data when the server and its packages are in this configure.
astrala_test(clitools SOURCES
  ${CMAKE_SOURCE_DIR}/tests/clitools/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/clitools/support.cpp
  ${CMAKE_SOURCE_DIR}/tests/clitools/units_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/clitools/hostile_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/clitools/bridge_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/clitools/server_test.cpp
  DEPS proc http tls)
target_include_directories(test_clitools PRIVATE ${_tools}/cli ${CMAKE_SOURCE_DIR}/tests/clitools)
get_filename_component(_clitools_build_name ${CMAKE_BINARY_DIR} NAME)
add_dependencies(test_clitools astrala astrala-mcp-stdio)
target_compile_definitions(test_clitools PRIVATE
  ASTRALA_CLITOOLS_CLI="$<TARGET_FILE:astrala>"
  ASTRALA_CLITOOLS_BRIDGE="$<TARGET_FILE:astrala-mcp-stdio>"
  ASTRALA_CLITOOLS_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/np06/${_clitools_build_name}"
  ASTRALA_CLITOOLS_REPO="${CMAKE_SOURCE_DIR}/..")
# astrala-server is configured after this folder (sorted order): decided at the end.
function(astrala_clitools_finish)
  if(TARGET astrala-server)
    add_dependencies(test_clitools astrala-server)
    target_compile_definitions(test_clitools PRIVATE ASTRALA_CLITOOLS_SERVER="$<TARGET_FILE:astrala-server>")
  else()
    target_compile_definitions(test_clitools PRIVATE ASTRALA_CLITOOLS_SERVER="")
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_clitools_finish)

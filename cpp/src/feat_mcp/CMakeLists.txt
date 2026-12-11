# astrala_feat_mcp: MCP client (streamable HTTP, legacy SSE, stdio), the mcpx extras (pins, stdio servers,
# resources, prompts), Astrala as an MCP server (/v1/mcp). Features "mcp" (45) and "mcpx" (116) (WP-11).
astrala_library(feat_mcp
  SOURCES jsonrpc.cpp sanitize.cpp transport.cpp hub.cpp endpoint.cpp register.cpp
  DEPS app crypto netclient textlib proc db)
target_include_directories(astrala_feat_mcp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_mcp PROPERTIES ASTRALA_FEATURE_SET ON)

astrala_test(feat_mcp SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/units_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/hostile_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/client_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/concurrency_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_mcp/mcpx_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
# src/app first: support.cpp includes the core's "internal.hpp".
target_include_directories(test_feat_mcp PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                 ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
get_filename_component(_mcp_repo_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_mcp_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_mcp PRIVATE
  ASTRALA_APP_ROOT="${_mcp_repo_root}"
  ASTRALA_REPO_ROOT="${_mcp_repo_root}"
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_MCP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_mcp/fixtures"
  ASTRALA_APP_SCRATCH="${_mcp_repo_root}/.test-data/cpp-wp11/${_mcp_build_name}"
  $<$<TARGET_EXISTS:astrala_feat_auth>:ASTRALA_HAVE_AUTH=1>
  $<$<TARGET_EXISTS:astrala_feat_agent>:ASTRALA_HAVE_AGENT=1>)
target_link_libraries(test_feat_mcp PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_auth> $<TARGET_NAME_IF_EXISTS:astrala_feat_agent>)

# The fake MCP servers of the tests (C++ programs; they replaced fixtures/fake_http.py and fake_stdio.py on 2026-12-10).
add_executable(astrala-test-mcp-fake-http ${CMAKE_SOURCE_DIR}/tests/feat_mcp/fixtures/fake_http.cpp)
target_link_libraries(astrala-test-mcp-fake-http PRIVATE astrala_http astrala_base)
add_executable(astrala-test-mcp-fake-stdio ${CMAKE_SOURCE_DIR}/tests/feat_mcp/fixtures/fake_stdio.cpp)
target_link_libraries(astrala-test-mcp-fake-stdio PRIVATE astrala_base)
add_dependencies(test_feat_mcp astrala-test-mcp-fake-http astrala-test-mcp-fake-stdio)
target_compile_definitions(test_feat_mcp PRIVATE
  ASTRALA_MCP_FAKE_HTTP="$<TARGET_FILE:astrala-test-mcp-fake-http>"
  ASTRALA_MCP_FAKE_STDIO="$<TARGET_FILE:astrala-test-mcp-fake-stdio>")
# The stdio bridge astrala-mcp-stdio (src/clitools) that the Claude Desktop snippet names; routes_test drives it.
function(astrala_mcp_late)
  if(TARGET astrala-mcp-stdio)
    add_dependencies(test_feat_mcp astrala-mcp-stdio)
    target_compile_definitions(test_feat_mcp PRIVATE ASTRALA_MCP_STDIO_BRIDGE="$<TARGET_FILE:astrala-mcp-stdio>")
  else()
    target_compile_definitions(test_feat_mcp PRIVATE ASTRALA_MCP_STDIO_BRIDGE="astrala-mcp-stdio-not-built")
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_mcp_late)

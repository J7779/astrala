# astrala_feat_actions (WP-12): secrets vault, connections, HTTP actions, OpenAPI import (JSON + YAML subset),
# agent handoffs and triggers (webhooks, schedules, folder watch). Python: astrala/actions.py, astrala/vault.py,
# astrala/triggers.py, astrala/features/actions.py.
file(GLOB _actions_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
# Windows: zlib from the toolchain prefix (CMake's FindZLIB), advapi32 for the vault key file's owner-only DACL.
set(_actions_libs z)
if(ASTRALA_WINDOWS)
  find_package(ZLIB REQUIRED)
  set(_actions_libs ZLIB::ZLIB advapi32)
endif()
astrala_library(feat_actions
  SOURCES ${_actions_sources}
  DEPS app crypto netclient
  LIBS ${_actions_libs})
target_include_directories(astrala_feat_actions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# The MCP package's SecretVault seam: provided only when this build also configures feat_mcp (its header's base class
# has its key function in astrala_feat_mcp, which the server links; this library does not link it).
if(EXISTS ${CMAKE_SOURCE_DIR}/src/feat_mcp/CMakeLists.txt AND (ASTRALA_ONLY STREQUAL "" OR "feat_mcp" IN_LIST ASTRALA_ONLY))
  target_sources(astrala_feat_actions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/optional/mcp_vault.cpp)
  target_compile_definitions(astrala_feat_actions PRIVATE ASTRALA_ACTIONS_WITH_MCP=1)
  set(_actions_with_mcp ON)
endif()
# Accounts are read through feat_auth's AuthCore (svc.find<feat_auth::AuthCore>()), never with SQL on its tables.
# Without feat_auth in the build, a server-mode lookup finds no account (fails closed: no trigger run, approval asked).
if(EXISTS ${CMAKE_SOURCE_DIR}/src/feat_auth/CMakeLists.txt AND (ASTRALA_ONLY STREQUAL "" OR "feat_auth" IN_LIST ASTRALA_ONLY))
  target_link_libraries(astrala_feat_actions PUBLIC astrala_feat_auth)
  target_compile_definitions(astrala_feat_actions PUBLIC ASTRALA_ACTIONS_WITH_AUTH=1)
  set(_actions_with_auth ON)
endif()
# The agent-loop bridge tests run the real feat_agent loop with a scripted model (test link only).
if(EXISTS ${CMAKE_SOURCE_DIR}/src/feat_agent/CMakeLists.txt AND (ASTRALA_ONLY STREQUAL "" OR "feat_agent" IN_LIST ASTRALA_ONLY))
  set(_actions_with_agent ON)
endif()

file(GLOB _actions_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_actions/*.cpp)
if(_actions_with_auth AND _actions_with_agent)
  file(GLOB _actions_bridge_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_actions/with_agent/*.cpp)
  list(APPEND _actions_tests ${_actions_bridge_tests})
endif()
astrala_test(feat_actions SOURCES ${_actions_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
if(_actions_with_auth AND _actions_with_agent)
  target_link_libraries(test_feat_actions PRIVATE astrala_feat_agent)
  target_compile_definitions(test_feat_actions PRIVATE ASTRALA_ACTIONS_BRIDGE_TESTS=1)
endif()
if(_actions_with_mcp)
  # The test binary resolves the seam's base class like the server does.
  target_link_libraries(test_feat_actions PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_mcp>)
endif()
target_include_directories(test_feat_actions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                     ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_actions_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_actions PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp12/${_actions_build_name}"
  ASTRALA_ACTIONS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_actions/fixtures"
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/..")

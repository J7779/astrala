astrala_library(feat_agent
  SOURCES register.cpp routes.cpp util.cpp guard.cpp tools.cpp websearch.cpp studio.cpp support.cpp subagents.cpp loop.cpp adapters.cpp integrations.cpp
  DEPS app crypto netclient textlib proc db docs helperkit_net)
target_include_directories(astrala_feat_agent PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# Optional neighbours: when their libraries are in the build, their stores back the agent's seams.
target_compile_definitions(astrala_feat_agent PRIVATE
  $<$<TARGET_EXISTS:astrala_feat_chats>:ASTRALA_HAVE_CHATS=1>
  $<$<TARGET_EXISTS:astrala_feat_providers>:ASTRALA_HAVE_PROVIDERS=1>
  $<$<TARGET_EXISTS:astrala_feat_knowledge>:ASTRALA_HAVE_KNOWLEDGE=1>
  $<$<TARGET_EXISTS:astrala_feat_flows>:ASTRALA_HAVE_FLOWS=1>)
# feat_flows links feat_agent (it calls the studio); the agent calls flows.clean_flows back: a cycle of two static
# libraries, which the linker resolves.
target_link_libraries(astrala_feat_agent PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_chats>
  $<TARGET_NAME_IF_EXISTS:astrala_feat_providers> $<TARGET_NAME_IF_EXISTS:astrala_feat_knowledge>
  $<TARGET_NAME_IF_EXISTS:astrala_feat_flows>)

astrala_test(feat_agent SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/tools_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/websearch_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/studio_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/approvals_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/loop_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/hostile_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/drift_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/hold_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/seams_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/via_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/subagents_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/flows_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/topics_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/chatcore_agent_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_agent/migration_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
# src/app first: support.cpp includes the core's "internal.hpp" (feat_agent has its own private one).
target_include_directories(test_feat_agent PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                   ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_feat_agent PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp06")
# The drift test compares the private copies with feat_providers' functions when that library is in the build.
target_compile_definitions(test_feat_agent PRIVATE $<$<TARGET_EXISTS:astrala_feat_providers>:ASTRALA_HAVE_PROVIDERS=1>
  $<$<TARGET_EXISTS:astrala_feat_flows>:ASTRALA_HAVE_FLOWS=1>)
target_link_libraries(test_feat_agent PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_providers>
  $<TARGET_NAME_IF_EXISTS:astrala_feat_flows>)

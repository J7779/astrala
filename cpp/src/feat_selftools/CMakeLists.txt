# astrala_feat_selftools: the management tools (astrala_*), their policy, approval, limits, audit and the
# /api/selftools routes (WP-24).
astrala_library(feat_selftools
  SOURCES policy.cpp execute.cpp tools.cpp register.cpp
  DEPS app feat_agent feat_dataops feat_providers netclient textlib db)
target_include_directories(astrala_feat_selftools PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

get_filename_component(_st_repo_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_st_build_name ${CMAKE_BINARY_DIR} NAME)
astrala_test(feat_selftools SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/fixture_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/policy_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/isolation_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/e2e_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_selftools/selftools_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
# src/app first: support.cpp includes the core's "internal.hpp".
target_include_directories(test_feat_selftools PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                       ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_feat_selftools PRIVATE
  ASTRALA_APP_ROOT="${_st_repo_root}"
  ASTRALA_REPO_ROOT="${_st_repo_root}"
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_SELFTOOLS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_selftools/fixtures"
  ASTRALA_APP_SCRATCH="${_st_repo_root}/.test-data/cpp-wp24/${_st_build_name}"
  $<$<TARGET_EXISTS:astrala_feat_chats>:ASTRALA_HAVE_CHATS=1>
  $<$<TARGET_EXISTS:astrala_feat_runs>:ASTRALA_HAVE_RUNS=1>
  $<$<TARGET_EXISTS:astrala_feat_actions>:ASTRALA_HAVE_ACTIONS=1>
  $<$<TARGET_EXISTS:astrala_feat_workspace>:ASTRALA_HAVE_WORKSPACE=1>
  $<$<TARGET_EXISTS:astrala_feat_studiotest>:ASTRALA_HAVE_STUDIOTEST=1>
  $<$<TARGET_EXISTS:astrala_feat_knowledge>:ASTRALA_HAVE_KNOWLEDGE=1>)
# The end-to-end isolation test runs the real packages whose routes the tools call (each only when built).
target_link_libraries(test_feat_selftools PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_runs>
  $<TARGET_NAME_IF_EXISTS:astrala_feat_actions> $<TARGET_NAME_IF_EXISTS:astrala_feat_workspace>
  $<TARGET_NAME_IF_EXISTS:astrala_feat_studiotest> $<TARGET_NAME_IF_EXISTS:astrala_feat_mcp>)

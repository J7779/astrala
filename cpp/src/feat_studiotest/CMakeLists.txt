# astrala_feat_studiotest: Studio test pane, suites and runs, tracing, guardrails, permission rules, audit log (WP-14).
astrala_library(feat_studiotest
  SOURCES pytext.cpp rules.cpp guardrails.cpp studiotest.cpp service.cpp guard.cpp routes.cpp rules_routes.cpp register.cpp
  DEPS app feat_agent feat_dataops feat_providers textlib db crypto
  LIBS astrala::icu
  FRAMEWORKS CoreFoundation)
target_include_directories(astrala_feat_studiotest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_studiotest PROPERTIES ASTRALA_FEATURE_SET ON)
# The knowledge package (WP-06) is optional: with it, solutions carry and import knowledge files and the knowledge
# ownership check can read a base's content. Its folder is added before this one only by name order, so the decision
# waits for the end of the configure (as feat_devtools does).
function(astrala_studiotest_knowledge)
  if(TARGET astrala_feat_knowledge)
    target_link_libraries(astrala_feat_studiotest PUBLIC astrala_feat_knowledge)
    target_compile_definitions(astrala_feat_studiotest PRIVATE ASTRALA_ST_WITH_KNOWLEDGE=1)
    if(TARGET test_feat_studiotest)
      target_compile_definitions(test_feat_studiotest PRIVATE ASTRALA_ST_WITH_KNOWLEDGE=1)
    endif()
  else()
    target_compile_definitions(astrala_feat_studiotest PRIVATE ASTRALA_ST_WITH_KNOWLEDGE=0)
    if(TARGET test_feat_studiotest)
      target_compile_definitions(test_feat_studiotest PRIVATE ASTRALA_ST_WITH_KNOWLEDGE=0)
    endif()
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_studiotest_knowledge)

astrala_test(feat_studiotest SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/rules_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/guardrails_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/studiotest_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/studiotest_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/studiotest_more_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/solutions_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/guard_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_studiotest/rules_agent_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_studiotest PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                        ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_feat_studiotest PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp14")

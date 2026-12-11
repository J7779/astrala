# astrala_feat_workspace (WP-15): projects, memory, skills, custom commands, hooks; working folders (codeenv); the
# workbench command runner. Two features from one library: workspace (105), codeenv (124).
astrala_library(feat_workspace
  SOURCES util.cpp engine.cpp skills.cpp hooks.cpp terminal.cpp codeenv.cpp agent.cpp routes_workspace.cpp
          routes_codeenv.cpp register.cpp
  DEPS app feat_agent feat_chats docs proc textlib db)
target_include_directories(astrala_feat_workspace PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_workspace PROPERTIES ASTRALA_FEATURE_SET ON)

file(GLOB _ws_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_workspace/*.cpp)
astrala_test(feat_workspace SOURCES ${_ws_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_workspace PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                       ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
get_filename_component(_ws_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_workspace PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp15/${_ws_build_name}")

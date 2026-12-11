# astrala_feat_flows (WP-13): topic flows. The model, validation, safe expression language, templates, entities,
# the interpreter (turn handler of the agent loop), the flow_state table and the /api/flows editor routes.
# Python: astrala/flows.py, astrala/features/flows.py.
astrala_library(feat_flows
  SOURCES pytext.cpp expr.cpp model.cpp runtime.cpp register.cpp
  DEPS app textlib db feat_agent)
target_include_directories(astrala_feat_flows PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# Optional neighbour: hand-offs inside published conversations use the publisher's live snapshot when it is linked.
target_compile_definitions(astrala_feat_flows PRIVATE $<$<TARGET_EXISTS:astrala_feat_publish>:ASTRALA_FLOWS_HAVE_PUBLISH=1>)
target_link_libraries(astrala_feat_flows PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_publish>)

file(GLOB _flows_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_flows/*.cpp)
astrala_test(feat_flows SOURCES ${_flows_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_flows PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                  ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
get_filename_component(_flows_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_flows PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp13/${_flows_build_name}"
  ASTRALA_FLOWS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_flows/fixtures")

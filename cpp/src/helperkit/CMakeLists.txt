# astrala_helperkit (NP-02): the helper side of helper protocol v1 in C++ (port of cpp/helpers/astrala_helper.py) and
# the custom-tool contract (base only: safe to link into the server). astrala_helperkit_js: the JavaScriptCore wrapper
# for the interpreter and custom_tool helper programs (never linked into the server).
# Shipped helper programs are written to <build>/helpers/<name> (cpp/docs/status/helperkit.md "Where helper programs
# live"); test fixtures to <build>/test-helpers/.
#
# JavaScriptCore is a macOS system framework. Elsewhere there is no system JavaScript engine: helperkit_js and the
# interpreter / custom_tool programs are not built, and the core reports JavaScript tools as unavailable
# (feat_helpers host, feat_devtools interpreter). ASTRALA_HAVE_JS tells the tests which case they are in.
astrala_library(helperkit
  SOURCES helper.cpp customtool.cpp
  DEPS base)
# astrala_helperkit_net: the core side of the custom_tool helper's http question (guarded client; linked into the
# server, never into a helper program).
astrala_library(helperkit_net
  SOURCES customtool_http.cpp
  DEPS helperkit netclient)
if(ASTRALA_MACOS)
  astrala_library(helperkit_js
    SOURCES js_engine.cpp
    DEPS helperkit
    FRAMEWORKS JavaScriptCore)

  add_executable(interpreter interpreter_main.cpp)
  target_link_libraries(interpreter PRIVATE astrala_helperkit_js)
  add_executable(custom_tool custom_tool_main.cpp)
  target_link_libraries(custom_tool PRIVATE astrala_helperkit_js)
  set_target_properties(interpreter custom_tool PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/helpers)
endif()

# Test fixture, never shipped: a protocol-v1 helper that misbehaves on request (also used by the feat_helpers tests).
add_executable(astrala-fake-helper ${CMAKE_SOURCE_DIR}/tests/helperkit/fake_helper.cpp)
target_link_libraries(astrala-fake-helper PRIVATE astrala_helperkit)
if(ASTRALA_WINDOWS)
  target_link_libraries(astrala-fake-helper PRIVATE ws2_32)   # the "connect" probe (tests/http/tsock.hpp)
endif()
set_target_properties(astrala-fake-helper PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/test-helpers)

get_filename_component(_np02_build ${CMAKE_BINARY_DIR} NAME)
astrala_test(helperkit SOURCES
  ${CMAKE_SOURCE_DIR}/tests/helperkit/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/helperkit/helper_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/helperkit/customtool_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/helperkit/interpreter_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/helperkit/customtool_http_test.cpp
  DEPS proc helperkit_net)
add_dependencies(test_helperkit astrala-fake-helper)
target_include_directories(test_helperkit PRIVATE ${CMAKE_SOURCE_DIR}/tests)
target_compile_definitions(test_helperkit PRIVATE
  ASTRALA_FAKE_HELPER="$<TARGET_FILE:astrala-fake-helper>"
  ASTRALA_NP02_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/np02/${_np02_build}")
if(ASTRALA_MACOS)
  add_dependencies(test_helperkit interpreter custom_tool)
  target_compile_definitions(test_helperkit PRIVATE ASTRALA_HAVE_JS=1
    ASTRALA_INTERPRETER="$<TARGET_FILE:interpreter>"
    ASTRALA_CUSTOM_TOOL="$<TARGET_FILE:custom_tool>")
else()
  target_compile_definitions(test_helperkit PRIVATE ASTRALA_HAVE_JS=0
    ASTRALA_INTERPRETER="${CMAKE_BINARY_DIR}/helpers/interpreter"
    ASTRALA_CUSTOM_TOOL="${CMAKE_BINARY_DIR}/helpers/custom_tool")
endif()
set_tests_properties(helperkit PROPERTIES TIMEOUT 600)

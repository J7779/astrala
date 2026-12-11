# astrala_feat_chats (WP-07): conversations and the sidebar, attachment text, share as HTML, prompts, compare runs,
# analytics and exports. Three features from one library: chats (35), chatcore (102), chatx (103).
astrala_library(feat_chats
  SOURCES util.cpp store.cpp sharehtml.cpp analytics.cpp extract_client.cpp routes.cpp register.cpp
  DEPS app proc textlib feat_knowledge)
target_include_directories(astrala_feat_chats PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_chats PROPERTIES ASTRALA_FEATURE_SET ON)
# Sanitizer builds only: the extractor child links the compiler's sanitizer runtime, which its sandbox must be able
# to read (release builds never set this).
if(ASTRALA_SANITIZE OR ASTRALA_SANITIZE_THREAD)
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-resource-dir OUTPUT_VARIABLE _chats_rt OUTPUT_STRIP_TRAILING_WHITESPACE)
  target_compile_definitions(astrala_feat_chats PRIVATE ASTRALA_CHATS_SANITIZER_RUNTIME="${_chats_rt}/lib/darwin")
endif()

# The sandboxed extraction child (docs library inside); found next to the server or in this build folder.
add_executable(astrala-chats-extract extract_main.cpp)
target_link_libraries(astrala-chats-extract PRIVATE astrala_docs astrala_base)
if(ASTRALA_WINDOWS)
  target_link_libraries(astrala-chats-extract PRIVATE shell32)   # CommandLineToArgvW (UTF-16 arguments)
endif()
add_dependencies(astrala_feat_chats astrala-chats-extract)

# The test links the dataops package when it is in the build, for the real Redactor (export redaction checks).
file(GLOB _chats_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_chats/*.cpp)
astrala_test(feat_chats SOURCES ${_chats_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_link_libraries(test_feat_chats PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_dataops>)
target_compile_definitions(test_feat_chats PRIVATE $<$<TARGET_EXISTS:astrala_feat_dataops>:ASTRALA_CHATS_TEST_DATAOPS=1>)
target_include_directories(test_feat_chats PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                   ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_chats_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_chats PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp07/${_chats_build_name}"
  ASTRALA_CHATS_EXTRACT_BIN="$<TARGET_FILE:astrala-chats-extract>"
  ASTRALA_DOCS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/docs/fixtures"
  ASTRALA_CHATS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_chats/fixtures")

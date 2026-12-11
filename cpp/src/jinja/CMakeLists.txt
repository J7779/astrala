# astrala_jinja: chat-template interpreter (the Jinja language as model chat templates use it); see
# cpp/include/astrala/jinja/template.hpp and cpp/docs/status/jinja.md.
astrala_library(jinja SOURCES text.cpp lexer.cpp parser.cpp interp.cpp builtins.cpp template.cpp DEPS base FRAMEWORKS CoreFoundation LIBS astrala::icu)
astrala_test(jinja SOURCES
  ${CMAKE_SOURCE_DIR}/tests/jinja/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/jinja/smoke_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/jinja/golden_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/jinja/bounds_test.cpp)
target_compile_definitions(test_jinja PRIVATE ASTRALA_JINJA_FIXTURES="${CMAKE_SOURCE_DIR}/tests/jinja/fixtures")

# The `template` helper program (replaces cpp/helpers/template.py), written to <build>/helpers/template where
# feat_helpers' ProcessHelperHost::program("template") looks for it. helperkit is configured before this folder.
if(TARGET astrala_helperkit)
  add_executable(template template_main.cpp)
  target_link_libraries(template PRIVATE astrala_jinja astrala_helperkit)
  set_target_properties(template PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/helpers)
  # proc is configured after this folder: the helper tests are added at the end of the configure
  function(astrala_jinja_late)
    if(TARGET astrala_proc)
      target_sources(test_jinja PRIVATE ${CMAKE_SOURCE_DIR}/tests/jinja/helper_test.cpp)
      target_link_libraries(test_jinja PRIVATE astrala_proc)
      target_compile_definitions(test_jinja PRIVATE ASTRALA_TEMPLATE_HELPER="$<TARGET_FILE:template>")
      add_dependencies(test_jinja template)
    endif()
  endfunction()
  cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_jinja_late)
endif()

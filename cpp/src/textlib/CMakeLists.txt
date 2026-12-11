# astrala_textlib: linear-time regex (Python re syntax), page templates (Jinja subset), unified diff, fnmatch/glob, shlex.
astrala_library(textlib SOURCES regex.cpp template.cpp diff.cpp glob.cpp shlex.cpp DEPS base)
astrala_test(textlib SOURCES
  ${CMAKE_SOURCE_DIR}/tests/textlib/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/textlib/regex_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/textlib/regex_fixture_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/textlib/template_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/textlib/tools_test.cpp)
target_compile_definitions(test_textlib PRIVATE
  ASTRALA_TEXTLIB_FIXTURES="${CMAKE_SOURCE_DIR}/tests/textlib/fixtures"
  ASTRALA_TEXTLIB_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-textlib")

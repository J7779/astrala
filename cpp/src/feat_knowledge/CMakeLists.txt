# astrala_feat_knowledge (WP-08): knowledge bases (sources, chunking, BM25 + dense + hybrid retrieval), the built-in
# BERT sentence embedder on Accelerate, reranking, the web crawler and the knowledgex routes. Two features from one
# library: knowledge (40) and knowledgex (113).
file(GLOB _kb_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp ${CMAKE_CURRENT_SOURCE_DIR}/*.mm)
list(FILTER _kb_sources EXCLUDE REGEX "(extract_main\\.cpp|ocr_vision\\.mm|ocr_tesseract\\.cpp)$")
astrala_library(feat_knowledge
  SOURCES ${_kb_sources}
  DEPS app crypto docs netclient proc textlib feat_localmodels
  FRAMEWORKS Accelerate)
target_include_directories(astrala_feat_knowledge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(astrala_feat_knowledge PRIVATE ACCELERATE_NEW_LAPACK)
set_target_properties(astrala_feat_knowledge PROPERTIES ASTRALA_FEATURE_SET ON)
# WP-06's StudioStore for agent lookups when the agent package is in the build (configured before this folder:
# alphabetical order); without it the studio adapter uses the agents table directly. No link from here:
# astrala_feat_agent already links astrala_feat_knowledge, and a link back would make a cycle of static libraries.
# Executables that contain both (the server, this test) link astrala_feat_agent themselves.
if(TARGET astrala_feat_agent)
  target_compile_definitions(astrala_feat_knowledge PRIVATE ASTRALA_KB_WITH_AGENT=1)
  target_include_directories(astrala_feat_knowledge PRIVATE $<TARGET_PROPERTY:astrala_feat_agent,INTERFACE_INCLUDE_DIRECTORIES>)
endif()
# Sanitizer builds only (the feat_chats pattern): the extraction child links the compiler's sanitizer runtime
# (@rpath/libclang_rt.*_osx_dynamic.dylib), which its sandbox must be able to read. Release and debug builds never
# set this, so the shipped profile is unchanged.
if(ASTRALA_SANITIZE OR ASTRALA_SANITIZE_THREAD)
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-resource-dir OUTPUT_VARIABLE _kb_rt OUTPUT_STRIP_TRAILING_WHITESPACE)
  target_compile_definitions(astrala_feat_knowledge PRIVATE ASTRALA_KB_SANITIZER_RUNTIME="${_kb_rt}/lib/darwin")
endif()

# The sandboxed document-extraction child (docs library inside); found next to the server or in this build folder.
# OCR and pictures: Vision, ImageIO and CoreGraphics on macOS (ocr_vision.mm); elsewhere Tesseract (C interface),
# Leptonica, libheif, and Poppler with cairo (ocr_tesseract.cpp).
if(ASTRALA_MACOS)
  add_executable(astrala-kb-extract extract_main.cpp ocr_vision.mm)
  set_source_files_properties(ocr_vision.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
  target_link_libraries(astrala-kb-extract PRIVATE astrala_docs astrala_base "-framework Foundation" "-framework CoreGraphics" "-framework ImageIO" "-framework Vision")
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(ASTRALA_KB_OCR REQUIRED IMPORTED_TARGET tesseract lept libheif cairo poppler-glib)
  add_executable(astrala-kb-extract extract_main.cpp ocr_tesseract.cpp)
  target_link_libraries(astrala-kb-extract PRIVATE astrala_docs astrala_base PkgConfig::ASTRALA_KB_OCR)
endif()
target_include_directories(astrala-kb-extract PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_dependencies(astrala_feat_knowledge astrala-kb-extract)

# Test-only stand-in child (crash, flood, hang, garbage) for the extraction-failure tests.
add_executable(astrala-kb-extract-fake ${CMAKE_SOURCE_DIR}/tests/feat_knowledge/fake_extract/main.cpp)
target_link_libraries(astrala-kb-extract-fake PRIVATE astrala_flags)

file(GLOB _kb_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_knowledge/*.cpp)
astrala_test(feat_knowledge SOURCES ${_kb_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_knowledge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                       ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_kb_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_knowledge PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp08/${_kb_build_name}"
  ASTRALA_KB_EXTRACT_BIN="$<TARGET_FILE:astrala-kb-extract>"
  ASTRALA_KB_FAKE_EXTRACT_BIN="$<TARGET_FILE:astrala-kb-extract-fake>"
  ASTRALA_KB_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_knowledge/fixtures")   # Python-made goldens, see docs/status/cleanup2.md
add_dependencies(test_feat_knowledge astrala-kb-extract-fake)
# With the agent package: the test links astrala_feat_agent before astrala_feat_knowledge (which feat_agent depends
# on), replacing astrala_test's own list, so no static library is listed twice.
if(TARGET astrala_feat_agent)
  set_property(TARGET test_feat_knowledge PROPERTY LINK_LIBRARIES astrala_feat_agent astrala_feat_knowledge)
  target_compile_definitions(test_feat_knowledge PRIVATE ASTRALA_KB_WITH_AGENT=1)
endif()
if(ASTRALA_WINDOWS)
  target_link_libraries(test_feat_knowledge PRIVATE ws2_32)   # the loopback test servers (tests/feat_knowledge/sock.hpp)
endif()

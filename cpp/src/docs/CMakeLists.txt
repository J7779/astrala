# astrala_docs: archives (zip, gzip), hardened XML/HTML parsing over libxml2, text extraction from documents
# (OOXML, PDF through PDFKit, HTML, CSV, RTF, EPUB, plain text). Depends on astrala/base/result.hpp only.
# PDF text: PDFKit on macOS (pdf_text.mm), Poppler through its C interface (poppler-glib) elsewhere. Charset decoding:
# CoreFoundation on macOS, ICU elsewhere.
if(ASTRALA_MACOS)
  set(_docs_pdf ${CMAKE_SOURCE_DIR}/src/platform/pdf_text.mm)
  set(_docs_pdf_libs)
else()
  set(_docs_pdf ${CMAKE_SOURCE_DIR}/src/platform/pdf_text_poppler.cpp)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(ASTRALA_POPPLER_GLIB REQUIRED IMPORTED_TARGET poppler-glib)
  set(_docs_pdf_libs PkgConfig::ASTRALA_POPPLER_GLIB)
endif()
astrala_library(docs
  SOURCES text_util.cpp zip.cpp xml.cpp html_text.cpp formats.cpp json_lines.cpp email.cpp extract.cpp more_formats.cpp cfb_formats.cpp ${_docs_pdf}
  LIBS z archive sqlite3 astrala::icu ${_docs_pdf_libs}
  FRAMEWORKS PDFKit Foundation CoreFoundation)
if(ASTRALA_MACOS)
  set_source_files_properties(${CMAKE_SOURCE_DIR}/src/platform/pdf_text.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
endif()
if(ASTRALA_WINDOWS)
  target_link_libraries(astrala_docs PUBLIC astrala_base)   # zip.cpp opens archives with fs::open_beneath there
endif()
find_package(LibXml2 REQUIRED)   # the macOS SDK's libxml2 (headers under usr/include/libxml2)
target_link_libraries(astrala_docs PRIVATE LibXml2::LibXml2)
astrala_test(docs SOURCES
  ${CMAKE_SOURCE_DIR}/tests/docs/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/docs/zip_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/docs/xml_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/docs/extract_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/docs/more_formats_test.cpp)
target_compile_definitions(test_docs PRIVATE
  ASTRALA_DOCS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/docs/fixtures"
  ASTRALA_DOCS_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-docs/run-${CMAKE_BUILD_TYPE}$<$<BOOL:${ASTRALA_SANITIZE}>:-asan>")
if(ASTRALA_WINDOWS)
  target_link_libraries(test_docs PRIVATE ws2_32)   # xml_test.cpp: the loopback listener
endif()
# The extractor as a stand-alone program, for running hostile documents in a short-lived (sandboxed) child process.
add_executable(astrala-docs-extract extract_main.cpp)
target_link_libraries(astrala-docs-extract PRIVATE astrala_docs)
add_test(NAME docs_extract_main COMMAND astrala-docs-extract --name report.docx ${CMAKE_SOURCE_DIR}/tests/docs/fixtures/report.docx)
set_tests_properties(docs_extract_main PROPERTIES PASS_REGULAR_EXPRESSION "^ok docx - 0 [0-9]+\nHello")

# zlib: the system library ("z") on macOS and Linux; on Windows the CLANG64 package through CMake's FindZLIB (it also
# puts zlib.h on the include path). Winsock and the Win32 pieces of fileio.hpp / netsock.hpp on Windows.
if(ASTRALA_WINDOWS)
  find_package(ZLIB REQUIRED GLOBAL)
  set(ASTRALA_ZLIB ZLIB::ZLIB CACHE INTERNAL "zlib for Astrala targets")
  set(_http_libs ZLIB::ZLIB ws2_32 bcrypt advapi32)
  set(_http_os fileio_windows.cpp)
else()
  set(ASTRALA_ZLIB z CACHE INTERNAL "zlib for Astrala targets")
  set(_http_libs z)
endif()
astrala_library(http
  SOURCES headers.cpp parser.cpp request.cpp cookies.cpp response.cpp router.cpp connection.cpp server.cpp
          gzip.cpp multipart.cpp static_files.cpp stream_queue.cpp json_helpers.cpp ${_http_os}
  DEPS base
  LIBS ${_http_libs})
astrala_test(http
  SOURCES ${CMAKE_SOURCE_DIR}/tests/http/main.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/parser_test.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/server_test.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/router_test.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/multipart_test.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/static_test.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/json_test.cpp
          ${CMAKE_SOURCE_DIR}/tests/http/followup_test.cpp)
# Scratch files of the tests (never the owner's data/ folder).
target_compile_definitions(test_http PRIVATE ASTRALA_HTTP_TEST_DATA="${CMAKE_SOURCE_DIR}/../.test-data/cpp-http")
target_link_libraries(test_http PRIVATE ${ASTRALA_ZLIB})
target_include_directories(test_http PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})   # fileio.hpp
# Manual interop/benchmark tools (not run by ctest).
add_executable(http_interop_server ${CMAKE_SOURCE_DIR}/tests/http/interop_server.cpp)
target_link_libraries(http_interop_server PRIVATE astrala_http)
add_executable(http_bench ${CMAKE_SOURCE_DIR}/tests/http/bench.cpp)
target_link_libraries(http_bench PRIVATE astrala_http)
target_include_directories(http_bench PRIVATE ${CMAKE_SOURCE_DIR}/tests/http)

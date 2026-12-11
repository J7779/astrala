# macOS: CommonCrypto SHA-1 and arc4random. Elsewhere the handshake digest and the random nonces / masking keys come
# from the crypto library (OpenSSL).
set(_ws_deps "")
if(NOT ASTRALA_MACOS)
  set(_ws_deps crypto)
endif()
astrala_library(ws SOURCES frame.cpp handshake.cpp connection.cpp socket.cpp DEPS ${_ws_deps}
  LIBS $<$<BOOL:${ASTRALA_WINDOWS}>:ws2_32>)
# The socket layer shared with the http library (cpp/src/http/netsock.hpp: POSIX sockets / Winsock).
target_include_directories(astrala_ws PRIVATE ${CMAKE_SOURCE_DIR}/src/http)
astrala_test(ws SOURCES
  ${CMAKE_SOURCE_DIR}/tests/ws/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/ws/frame_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/ws/handshake_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/ws/connection_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/ws/interop_test.cpp)
# The interop test replays wire transcripts of Python's `websockets` package (tests/ws/fixtures/*.bin.gz, zlib).
target_compile_definitions(test_ws PRIVATE ASTRALA_WS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/ws/fixtures")
target_link_libraries(test_ws PRIVATE ${ASTRALA_ZLIB})

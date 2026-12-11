# Outbound HTTP for the Astrala core: the SSRF guard (netguard.py), a libcurl client, SSE parsing, resumable
# downloads and the Hugging Face cache layout. System libraries only: libcurl, CoreFoundation, CommonCrypto (macOS).
# Unicode data for IDNA: CoreFoundation on macOS, ICU elsewhere (unicode.hpp). SHA-256 of downloads: CommonCrypto on
# macOS, the crypto library elsewhere.
if(ASTRALA_MACOS)
  set(_nc_unicode unicode_apple.cpp)
  set(_nc_deps base)
  set(_nc_libs curl)
else()
  set(_nc_unicode unicode_icu.cpp)
  set(_nc_deps base crypto)
  if(ASTRALA_WINDOWS)
    list(APPEND _nc_deps http)   # fileio_windows.cpp (positional reads, the Win32 handle of a descriptor)
  endif()
  set(_nc_libs astrala::curl astrala::icu)
endif()
astrala_library(netclient
  SOURCES address.cpp url.cpp ${_nc_unicode} guard.cpp client.cpp sse.cpp download.cpp hfcache.cpp
          jsonhttp.cpp
  DEPS ${_nc_deps}
  LIBS ${_nc_libs}
  FRAMEWORKS CoreFoundation)
# The socket and file helpers shared with the http library (cpp/src/http/netsock.hpp, fileio.hpp).
target_include_directories(astrala_netclient PRIVATE ${CMAKE_SOURCE_DIR}/src/http)
if(ASTRALA_WINDOWS)
  target_link_libraries(astrala_netclient PUBLIC ws2_32 bcrypt advapi32)
endif()
astrala_test(netclient SOURCES
  ${CMAKE_SOURCE_DIR}/tests/netclient/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/address_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/fetch_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/stream_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/tls_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/download_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/hfcache_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/jsonhttp_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/netclient/netguard_ported_test.cpp)
target_compile_definitions(test_netclient PRIVATE ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/..")
if(ASTRALA_WINDOWS)   # tests/netclient/support.hpp starts the fakes and openssl.exe through the proc library
  target_link_libraries(test_netclient PRIVATE astrala_proc)
endif()
# The fake servers the tests start (C++; they replaced fake_hub.py and tls_server.py). The TLS server uses the
# project's tls library, configured after this folder: added at the end of the configure when it exists.
add_executable(astrala-test-netclient-hub ${CMAKE_SOURCE_DIR}/tests/netclient/fake_hub.cpp)
# SHA-256/SHA-1: CommonCrypto on macOS, OpenSSL elsewhere (the platform macro picks; this tool does not take astrala_flags).
target_link_libraries(astrala-test-netclient-hub PRIVATE astrala::openssl)
if(ASTRALA_WINDOWS)
  target_link_libraries(astrala-test-netclient-hub PRIVATE ws2_32)
endif()
target_compile_definitions(astrala-test-netclient-hub PRIVATE
  $<$<BOOL:${ASTRALA_MACOS}>:ASTRALA_MACOS=1> $<$<BOOL:${ASTRALA_LINUX}>:ASTRALA_LINUX=1> $<$<BOOL:${ASTRALA_WINDOWS}>:ASTRALA_WINDOWS=1>)
target_include_directories(astrala-test-netclient-hub PRIVATE ${CMAKE_SOURCE_DIR}/tests)
add_dependencies(test_netclient astrala-test-netclient-hub)
target_compile_definitions(test_netclient PRIVATE ASTRALA_NC_FAKE_HUB="$<TARGET_FILE:astrala-test-netclient-hub>")
function(astrala_netclient_tls_server)
  if(TARGET astrala_tls)
    add_executable(astrala-test-tls-server ${CMAKE_SOURCE_DIR}/tests/netclient/tls_server.cpp)
    target_link_libraries(astrala-test-tls-server PRIVATE astrala_tls)
    add_dependencies(test_netclient astrala-test-tls-server)
    target_compile_definitions(test_netclient PRIVATE ASTRALA_NC_TLS_SERVER="$<TARGET_FILE:astrala-test-tls-server>")
  else()
    target_compile_definitions(test_netclient PRIVATE ASTRALA_NC_TLS_SERVER="")
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_netclient_tls_server)

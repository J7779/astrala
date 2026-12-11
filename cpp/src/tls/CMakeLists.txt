# astrala_tls: built-in HTTPS with an in-memory identity (no keychain), and the plain-HTTP redirect-only listener.
# macOS: Network.framework + Security (system frameworks only). Elsewhere: OpenSSL 3 over POSIX sockets
# (identity_openssl.cpp, listener_openssl.cpp), same settings and behaviour.
if(ASTRALA_MACOS)
  set(_tls_impl identity.cpp listener.cpp)
else()
  set(_tls_impl identity_openssl.cpp listener_openssl.cpp)
endif()
astrala_library(tls SOURCES pem.cpp ${_tls_impl} redirect.cpp
  DEPS base crypto
  FRAMEWORKS Network Security CoreFoundation
  LIBS astrala::openssl $<$<BOOL:${ASTRALA_WINDOWS}>:ws2_32>)   # openssl: empty on macOS
# The socket layer shared with the http library (cpp/src/http/netsock.hpp: POSIX sockets / Winsock).
target_include_directories(astrala_tls PRIVATE ${CMAKE_SOURCE_DIR}/src/http)
set(_tls_tests
  ${CMAKE_SOURCE_DIR}/tests/tls/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/support.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/redirect_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/redirect_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/pem_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/listener_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/http_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/tls/keychain_test.cpp)
astrala_test(tls SOURCES ${_tls_tests} DEPS http)
if(ASTRALA_WINDOWS)   # tests/tls/support.cpp runs openssl.exe and the client through the proc library
  target_link_libraries(test_tls PRIVATE astrala_proc)
endif()
# The TLS client the tests run: Network.framework on macOS (replaced the Python ssl client script), OpenSSL elsewhere
# (same commands and one-line outputs).
if(ASTRALA_MACOS)
  add_executable(astrala-tls-test-client ${CMAKE_SOURCE_DIR}/tests/tls/client_main.cpp)
else()
  add_executable(astrala-tls-test-client ${CMAKE_SOURCE_DIR}/tests/tls/client_main_openssl.cpp)
  target_link_libraries(astrala-tls-test-client PRIVATE astrala::openssl)
endif()
target_link_libraries(astrala-tls-test-client PRIVATE astrala_tls astrala_base)
add_dependencies(test_tls astrala-tls-test-client)
get_filename_component(_tls_build_name ${CMAKE_BINARY_DIR} NAME)
# Scratch folder for generated certificates, the client tools and the archive the keychain-symbol test inspects.
target_compile_definitions(test_tls PRIVATE
  ASTRALA_TLS_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-tls/${_tls_build_name}"
  ASTRALA_TLS_CLIENT="$<TARGET_FILE:astrala-tls-test-client>"
  ASTRALA_TLS_ARCHIVE="$<TARGET_FILE:astrala_tls>")

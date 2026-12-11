# astrala_license: licence verification for the app (no signing, no network, no files).
# Also built by the standalone generator project licensing/CMakeLists.txt, so test paths are relative to this file.
set(_license_tests ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/license)
# macOS: CommonCrypto + Security.framework. Linux / Windows: OpenSSL 3 (the generator build in licensing/ includes
# no Platform.cmake and is macOS-only, so the stand-in is listed only when the app build says Linux or Windows).
set(_license_libs "")
if(ASTRALA_LINUX OR ASTRALA_WINDOWS)
  set(_license_libs astrala::openssl)
endif()
astrala_library(license
  SOURCES codec.cpp cjson.cpp keys.cpp license.cpp state.cpp
  FRAMEWORKS Security CoreFoundation
  LIBS ${_license_libs})
astrala_test(license SOURCES
  ${_license_tests}/main.cpp
  ${_license_tests}/codec_test.cpp
  ${_license_tests}/cjson_test.cpp
  ${_license_tests}/keys_test.cpp
  ${_license_tests}/license_test.cpp
  ${_license_tests}/state_test.cpp
  ${_license_tests}/license_ported_test.cpp)

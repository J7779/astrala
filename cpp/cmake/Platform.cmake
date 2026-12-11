# Which operating system this build is for, and the libraries that stand in for the macOS system frameworks elsewhere.
#
#   ASTRALA_MACOS / ASTRALA_LINUX / ASTRALA_WINDOWS   exactly one is ON
#   astrala::openssl  astrala::icu  astrala::curl  astrala::xml2   imported targets (Linux, Windows; empty on macOS)
#
# A library picks its implementation per platform in its own CMakeLists.txt, for example
#   if(ASTRALA_MACOS) set(_impl hash_apple.cpp) else() set(_impl hash_openssl.cpp) endif()
# and lists the stand-ins with LIBS (astrala_library ignores FRAMEWORKS off macOS).
#
# Preprocessor: ASTRALA_MACOS, ASTRALA_LINUX or ASTRALA_WINDOWS is defined to 1 for every Astrala target (astrala_flags).
set(ASTRALA_MACOS OFF)
set(ASTRALA_LINUX OFF)
set(ASTRALA_WINDOWS OFF)
if(APPLE)
  set(ASTRALA_MACOS ON)
elseif(WIN32)
  set(ASTRALA_WINDOWS ON)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(ASTRALA_LINUX ON)
else()
  message(FATAL_ERROR "Astrala builds on macOS, Linux and Windows; ${CMAKE_SYSTEM_NAME} is not supported.")
endif()

add_library(astrala_platform_libs INTERFACE)
foreach(_t openssl icu curl xml2)
  add_library(astrala_${_t} INTERFACE)
  add_library(astrala::${_t} ALIAS astrala_${_t})
endforeach()

if(NOT ASTRALA_MACOS)
  find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto SSL)
  target_link_libraries(astrala_openssl INTERFACE OpenSSL::SSL OpenSSL::Crypto)
  find_package(ICU 70 REQUIRED COMPONENTS uc i18n data)
  target_link_libraries(astrala_icu INTERFACE ICU::i18n ICU::uc ICU::data)
  find_package(CURL REQUIRED)
  target_link_libraries(astrala_curl INTERFACE CURL::libcurl)
  find_package(LibXml2 REQUIRED)
  target_link_libraries(astrala_xml2 INTERFACE LibXml2::LibXml2)
  find_package(Threads REQUIRED)
  target_link_libraries(astrala_platform_libs INTERFACE Threads::Threads ${CMAKE_DL_LIBS})
endif()

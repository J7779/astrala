# astrala-license: the company's licence generator. Built OUTSIDE the app (never shipped), with the same compiler
# hardening as the app (cpp/cmake/Hardening.cmake, reused by path) and the app's own verification library
# (cpp/src/license), so a licence the generator accepts is exactly a licence the app accepts.
#
#   cmake -S licensing -B licensing/build -DCMAKE_BUILD_TYPE=Release && cmake --build licensing/build -j4
#   ctest --test-dir licensing/build --output-on-failure
cmake_minimum_required(VERSION 3.28)
project(astrala_licensing VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_DEPLOYMENT_TARGET 27.0)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
option(ASTRALA_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer (test builds)" OFF)

set(ASTRALA_CPP ${CMAKE_CURRENT_SOURCE_DIR}/../cpp)
include(${ASTRALA_CPP}/cmake/Platform.cmake)    # ASTRALA_MACOS / _LINUX / _WINDOWS, as in the app build
include(${ASTRALA_CPP}/cmake/Hardening.cmake)
# Hardening.cmake points the include path at ${CMAKE_SOURCE_DIR}/include; add the app's headers explicitly.
target_include_directories(astrala_flags INTERFACE ${ASTRALA_CPP}/include ${ASTRALA_CPP}/tests)
enable_testing()

# The verification library, exactly as the app builds it (also registers its own tests).
add_subdirectory(${ASTRALA_CPP}/src/license ${CMAKE_BINARY_DIR}/astrala_license)

add_library(astrala_licensing_core STATIC
  src/crypto.cpp src/keystore.cpp src/keychain.cpp src/system.cpp src/ledger.cpp src/cli.cpp src/selftest.cpp)
target_include_directories(astrala_licensing_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(astrala_licensing_core PUBLIC astrala_license astrala_flags "-framework Security" "-framework CoreFoundation")
# Release builds refuse debugger attachment (PT_DENY_ATTACH).
target_compile_definitions(astrala_licensing_core PRIVATE $<$<CONFIG:Release>:ASTRALA_LICENSE_DENY_ATTACH=1>)

add_executable(astrala-license src/main.cpp)
target_link_libraries(astrala-license PRIVATE astrala_licensing_core)

add_executable(test_licensing tests/main.cpp tests/unit_test.cpp)
target_link_libraries(test_licensing PRIVATE astrala_licensing_core)
add_test(NAME licensing_unit COMMAND test_licensing)
# The default test run never touches keychains: the opt-in keychain test is forced off under ctest.
set_tests_properties(licensing_unit PROPERTIES ENVIRONMENT_MODIFICATION "ASTRALA_LICENSE_KEYCHAIN_TEST=unset:")

# End-to-end and cross-implementation tests (C++, no Python): the generator as a child process, its output checked by
# an independent implementation (Security.framework ECDSA) and Security-signed licences checked by the generator.
add_executable(test_licensing_e2e tests/e2e_test.cpp)
target_link_libraries(test_licensing_e2e PRIVATE astrala_license astrala_flags "-framework Security" "-framework CoreFoundation")
target_compile_definitions(test_licensing_e2e PRIVATE ASTRALA_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
add_test(NAME licensing_e2e COMMAND test_licensing_e2e $<TARGET_FILE:astrala-license>)
set_tests_properties(licensing_e2e PROPERTIES TIMEOUT 900)
target_compile_definitions(test_licensing PRIVATE ASTRALA_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/../.test-data/cpp-license")

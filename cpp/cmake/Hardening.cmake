# One interface target carries the language level, the warnings and the hardening for every Astrala target:
#   target_link_libraries(astrala_<lib> PUBLIC astrala_flags)
# and helpers:
#   astrala_library(<lib> SOURCES a.cpp b.cpp [DEPS base db] [FRAMEWORKS Security] [LIBS sqlite3])
#   astrala_test(<lib> SOURCES t1.cpp t2.cpp)          -> executable test_<lib>, registered with ctest
add_library(astrala_flags INTERFACE)
target_include_directories(astrala_flags INTERFACE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/tests)
target_compile_options(astrala_flags INTERFACE
  -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wformat=2 -Wimplicit-fallthrough
  -Wnon-virtual-dtor -Wold-style-cast -Wcast-align -Wnull-dereference -Wdouble-promotion -Werror
  -fstack-protector-strong          # stack canaries
  -ftrivial-auto-var-init=zero      # no uninitialised stack memory
  -fvisibility=hidden -fvisibility-inlines-hidden
  -fno-common -fno-strict-aliasing -fno-delete-null-pointer-checks
  $<$<NOT:$<BOOL:${ASTRALA_WINDOWS}>>:-fPIE>)   # Windows: images are relocatable (ASLR) through the linker flags below
target_compile_definitions(astrala_flags INTERFACE
  $<$<BOOL:${ASTRALA_MACOS}>:ASTRALA_MACOS=1> $<$<BOOL:${ASTRALA_LINUX}>:ASTRALA_LINUX=1> $<$<BOOL:${ASTRALA_WINDOWS}>:ASTRALA_WINDOWS=1>)
include(CheckCXXCompilerFlag)
# Control-flow protection for the CPU being built for: pointer-authenticated returns and branch-target checks on ARM,
# shadow stack and indirect-branch tracking (CET) on x86-64.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" OR CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
  target_compile_options(astrala_flags INTERFACE -mbranch-protection=standard)
elseif(NOT ASTRALA_WINDOWS)
  target_compile_options(astrala_flags INTERFACE -fcf-protection=full)
endif()
# Newer Clang (22) warns about designated initializers that leave fields to their defaults; the code relies on those
# defaults on purpose (Apple Clang 21 has no such warning).
check_cxx_compiler_flag(-Wmissing-designated-field-initializers ASTRALA_HAS_WMDFI)
if(ASTRALA_HAS_WMDFI)
  target_compile_options(astrala_flags INTERFACE -Wno-missing-designated-field-initializers)
endif()
if(NOT ASTRALA_MACOS)
  target_link_libraries(astrala_flags INTERFACE astrala_platform_libs)
endif()
# libc++ hardening: bounds-checked operator[], front/back, span, string_view, iterators' validity, in every build.
target_compile_definitions(astrala_flags INTERFACE
  $<$<CONFIG:Debug>:_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_DEBUG>
  $<$<NOT:$<CONFIG:Debug>>:_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE>)
if(ASTRALA_SANITIZE)
  target_compile_options(astrala_flags INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -O1)
  target_link_options(astrala_flags INTERFACE -fsanitize=address,undefined)
elseif(ASTRALA_SANITIZE_THREAD)
  target_compile_options(astrala_flags INTERFACE -fsanitize=thread -fno-omit-frame-pointer -O1)
  target_link_options(astrala_flags INTERFACE -fsanitize=thread)
else()
  # In shipped builds, signed overflow and out-of-bounds indexing of built-in arrays stop the process instead of
  # continuing with a wrong value (trap, no runtime library). Use unsigned types for arithmetic that must wrap.
  target_compile_options(astrala_flags INTERFACE
    -fsanitize=signed-integer-overflow,bounds -fsanitize-trap=signed-integer-overflow,bounds
    $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>)
endif()
if(ASTRALA_MACOS)
  target_link_options(astrala_flags INTERFACE -Wl,-dead_strip -Wl,-pie
    $<$<CONFIG:Release>:-Wl,-x>)     # Release: no local symbol names in the binary
elseif(ASTRALA_LINUX)
  # Unused code dropped; read-only relocations bound at start (full RELRO); no executable stack; position independent.
  target_compile_options(astrala_flags INTERFACE -ffunction-sections -fdata-sections)
  target_link_options(astrala_flags INTERFACE -Wl,--gc-sections -pie -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack
    $<$<CONFIG:Release>:-Wl,--strip-all>)
elseif(ASTRALA_WINDOWS)
  # ASLR with 64-bit entropy, DEP, Control Flow Guard (checked indirect calls), unused code dropped. Windows 10 1809+.
  # Stack reserve 8 MB, as the main thread gets on Linux and macOS (the PE default is 1 MB, too little for the
  # recursive parsers); threads created without a size take the same reserve. Only address space is reserved.
  target_compile_definitions(astrala_flags INTERFACE _WIN32_WINNT=0x0A00 WINVER=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
  target_compile_options(astrala_flags INTERFACE -mguard=cf -ffunction-sections -fdata-sections)
  target_link_options(astrala_flags INTERFACE -mguard=cf -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va
    -Wl,--gc-sections -Wl,--stack,8388608 $<$<CONFIG:Release>:-Wl,--strip-all>)
  # Every executable carries the application manifest: UTF-8 as the process code page (narrow paths and argv are
  # UTF-8, as on the other systems), long paths, asInvoker, Windows 10+. Libraries do not get it.
  enable_language(RC)
  target_sources(astrala_flags INTERFACE
    $<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:${CMAKE_CURRENT_LIST_DIR}/windows/astrala_manifest.rc>)
endif()
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()

function(astrala_library name)
  cmake_parse_arguments(A "" "" "SOURCES;DEPS;FRAMEWORKS;LIBS" ${ARGN})
  add_library(astrala_${name} STATIC ${A_SOURCES})
  target_link_libraries(astrala_${name} PUBLIC astrala_flags)
  foreach(d IN LISTS A_DEPS)
    target_link_libraries(astrala_${name} PUBLIC astrala_${d})
  endforeach()
  if(ASTRALA_MACOS)   # elsewhere the library lists its stand-ins (astrala::openssl, astrala::icu, ...) with LIBS
    foreach(f IN LISTS A_FRAMEWORKS)
      target_link_libraries(astrala_${name} PUBLIC "-framework ${f}")
    endforeach()
  endif()
  foreach(l IN LISTS A_LIBS)
    target_link_libraries(astrala_${name} PUBLIC ${l})
  endforeach()
endfunction()

function(astrala_test name)
  cmake_parse_arguments(A "" "" "SOURCES;DEPS" ${ARGN})
  add_executable(test_${name} ${A_SOURCES})
  target_link_libraries(test_${name} PRIVATE astrala_${name})
  foreach(d IN LISTS A_DEPS)
    target_link_libraries(test_${name} PRIVATE astrala_${d})
  endforeach()
  add_test(NAME ${name} COMMAND test_${name})
endfunction()

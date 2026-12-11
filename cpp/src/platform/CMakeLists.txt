# astrala_platform: where Astrala keeps data, models and engines (paths.hpp: data_dir, models_dir,
# the audited engine_command lookup of astrala-engine and the one-time Hugging Face cache import). pdf_text.mm in this folder is
# compiled by the docs library, not here. paths.cpp is macOS and Linux, paths_windows.cpp Windows.
if(ASTRALA_WINDOWS)
  astrala_library(platform SOURCES paths_windows.cpp DEPS base LIBS shell32 ole32 advapi32)
else()
  astrala_library(platform SOURCES paths.cpp DEPS base)
endif()
file(GLOB _platform_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/platform/*.cpp)
# paths_test.cpp checks the POSIX rules (modes, uids, symlinks); paths_windows_test.cpp the Windows ones.
if(ASTRALA_WINDOWS)
  list(FILTER _platform_tests EXCLUDE REGEX "/paths_test\\.cpp$")
else()
  list(FILTER _platform_tests EXCLUDE REGEX "/paths_windows_test\\.cpp$")
endif()
astrala_test(platform SOURCES ${_platform_tests})
get_filename_component(_platform_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_platform_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_platform PRIVATE
  ASTRALA_PLATFORM_SCRATCH="${_platform_root}/.test-data/paths/${_platform_build_name}")
target_include_directories(test_platform PRIVATE ${CMAKE_SOURCE_DIR}/tests)

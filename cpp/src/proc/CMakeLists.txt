# astrala_proc: child processes, guardian, system information, helper-process protocol, job gate and file locks, and
# the sandbox of untrusted programs (sandbox.hpp: Seatbelt on macOS, bubblewrap on Linux, AppContainer / restricted
# tokens with job objects on Windows).
# Operating-system pieces: platform_<os>.cpp, sysinfo_<os>.cpp, sandbox_<os>.cpp; Windows has its own process,
# guardian and pipe files (process_windows.cpp, guardian_windows.cpp, pipe_io_windows.cpp, win_util.cpp).
if(ASTRALA_MACOS)
  set(_proc_os process.cpp guardian.cpp sandbox.cpp platform_apple.cpp sysinfo_apple.cpp sandbox_apple.cpp)
  set(_proc_libs)
elseif(ASTRALA_WINDOWS)
  set(_proc_os process_windows.cpp guardian_windows.cpp pipe_io_windows.cpp win_util.cpp sysinfo_windows.cpp
               sandbox_windows.cpp)
  set(_proc_libs advapi32 userenv ole32 kernel32)
else()
  set(_proc_os process.cpp guardian.cpp sandbox.cpp platform_linux.cpp sysinfo_linux.cpp sandbox_linux.cpp)
  set(_proc_libs)
endif()
astrala_library(proc
  SOURCES environment.cpp line_reader.cpp sysinfo.cpp memguard.cpp helper.cpp locks.cpp ${_proc_os}
  DEPS base
  FRAMEWORKS IOKit CoreFoundation
  LIBS ${_proc_libs})
if(ASTRALA_WINDOWS)
  # Windows: the POSIX tests (signals, fork, descriptors, bubblewrap) are replaced by windows_test.cpp; the portable
  # ones (locks, memguard, sysinfo, helper) run as they are. The child fixture is child_windows.cpp.
  astrala_test(proc SOURCES
    ${CMAKE_SOURCE_DIR}/tests/proc/main.cpp
    ${CMAKE_SOURCE_DIR}/tests/proc/windows_test.cpp
    ${CMAKE_SOURCE_DIR}/tests/proc/memguard_test.cpp
    ${CMAKE_SOURCE_DIR}/tests/proc/locks_test.cpp)
  add_executable(astrala-test-proc-child ${CMAKE_SOURCE_DIR}/tests/proc/fixtures/child_windows.cpp)
  target_link_libraries(astrala-test-proc-child PRIVATE ws2_32)
  target_link_options(astrala-test-proc-child PRIVATE -municode)
  add_dependencies(test_proc astrala-test-proc-child)
  target_compile_definitions(test_proc PRIVATE
    ASTRALA_PROC_CHILD="$<TARGET_FILE:astrala-test-proc-child>"
    ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_PROC_TEST_DIR="${CMAKE_SOURCE_DIR}/tests/proc")
  set_tests_properties(proc PROPERTIES TIMEOUT 600)
  return()
endif()
astrala_test(proc SOURCES
  ${CMAKE_SOURCE_DIR}/tests/proc/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/process_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/guardian_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/sysinfo_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/memguard_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/helper_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/locks_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/proc/sandbox_test.cpp)
# The tests run real children: the C++ fixture programs of tests/proc/fixtures (they replaced scripts/child.py and
# fixtures/demo_helper.py on 2026-12-10). The demo helper speaks protocol v1 through astrala_helperkit.
add_executable(astrala-test-proc-child ${CMAKE_SOURCE_DIR}/tests/proc/fixtures/child.cpp)
add_executable(astrala-test-proc-demo-helper ${CMAKE_SOURCE_DIR}/tests/proc/fixtures/demo_helper.cpp)
target_link_libraries(astrala-test-proc-demo-helper PRIVATE astrala_helperkit astrala_base)
add_dependencies(test_proc astrala-test-proc-child astrala-test-proc-demo-helper)
target_compile_definitions(test_proc PRIVATE
  ASTRALA_PROC_CHILD="$<TARGET_FILE:astrala-test-proc-child>"
  ASTRALA_PROC_DEMO_HELPER="$<TARGET_FILE:astrala-test-proc-demo-helper>"
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_PROC_TEST_DIR="${CMAKE_SOURCE_DIR}/tests/proc")
set_tests_properties(proc PROPERTIES TIMEOUT 600)

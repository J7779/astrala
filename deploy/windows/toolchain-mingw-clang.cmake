# CMake toolchain for cross-compiling Astrala for Windows x86-64 with llvm-mingw (Clang, libc++, UCRT) against the
# MSYS2 CLANG64 libraries in /clang64 (deploy/windows/Dockerfile.cross). A native Windows build in MSYS2's CLANG64
# shell needs no toolchain file.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER x86_64-w64-mingw32-clang)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-clang++)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_AR llvm-ar)
set(CMAKE_RANLIB llvm-ranlib)
set(CMAKE_FIND_ROOT_PATH /clang64)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
# No C++ modules in Astrala; the module dependency scan would run clang-scan-deps for the build machine, not Windows.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
# Bare library names (-lz, -larchive, -lsqlite3) must resolve in the MSYS2 sysroot, as they do in a native CLANG64
# shell. The headers there are found through pkg-config and find_package.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-L/clang64/lib")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-L/clang64/lib")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-L/clang64/lib")

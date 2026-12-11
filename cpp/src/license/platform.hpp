// Private: which system this file is compiled for. The app's build defines ASTRALA_MACOS / ASTRALA_LINUX /
// ASTRALA_WINDOWS (cmake/Platform.cmake); the standalone licence generator (licensing/CMakeLists.txt) builds this
// library without Platform.cmake, so on Apple systems it gets the macOS implementation here.
#pragma once

#if !defined(ASTRALA_MACOS) && !defined(ASTRALA_LINUX) && !defined(ASTRALA_WINDOWS) && defined(__APPLE__)
#define ASTRALA_MACOS 1
#endif

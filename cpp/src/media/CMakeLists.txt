# Decoding and encoding: ImageIO/CoreGraphics and AudioToolbox on macOS; FFmpeg's C libraries (libavformat,
# libavcodec, libswresample, libswscale) elsewhere. Probing, WAV, WebM, GLB and the signal utilities are our own code.
if(ASTRALA_MACOS)
  set(_media_codecs image_codec.cpp audio_codec.cpp)
  set(_media_libs)
else()
  set(_media_codecs image_codec_ffmpeg.cpp audio_codec_ffmpeg.cpp)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(ASTRALA_FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswresample libswscale libavutil)
  set(_media_libs PkgConfig::ASTRALA_FFMPEG)
endif()
astrala_library(media
  SOURCES sniff.cpp image_probe.cpp image_common.cpp wav.cpp signal.cpp pipelines.cpp webm.cpp glb.cpp ${_media_codecs}
  LIBS ${_media_libs}
  FRAMEWORKS CoreFoundation CoreGraphics ImageIO AudioToolbox CoreAudio)

astrala_test(media SOURCES
  ${CMAKE_SOURCE_DIR}/tests/media/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/media/sniff_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/media/image_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/media/audio_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/media/webm_glb_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/media/mutation_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/media/probe_args_test.cpp)
target_compile_definitions(test_media PRIVATE
  ASTRALA_MEDIA_FIXTURES="${CMAKE_SOURCE_DIR}/tests/media/fixtures"
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/..")

# Short-lived child for decoding untrusted media outside the server process (see probe_main.cpp).
add_executable(astrala-media-probe probe_main.cpp)
target_link_libraries(astrala-media-probe PRIVATE astrala_media)
target_compile_definitions(test_media PRIVATE ASTRALA_MEDIA_PROBE="$<TARGET_FILE:astrala-media-probe>")
add_dependencies(test_media astrala-media-probe)

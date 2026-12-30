# astrala-engine on Linux: the same four engines (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp) from the
# same pinned, verified sources, built with the same hardening, but packaged differently from macOS.
#
# On macOS isolate.cmake merges each project into one object whose only global symbols are its entry points (ld64
# private externs), so all four link into one executable. ELF has no safe equivalent: the projects' C++ template
# instances live in COMDAT groups that the final link would fold across projects even after their symbols are made
# local. So here every upstream program stays its own executable, installed as
#   <bin>/astrala-engine.d/<tool>
# and astrala-engine (engine_main.cpp) runs `astrala-engine <tool> args...` by exec'ing that program with argv[0] =
# <tool>: the same command line, output and exit codes as on macOS. The core and its sandbox only ever start
# astrala-engine; the sandbox lets it execute the files in astrala-engine.d/ and nothing else from that folder.
#
# GPU backend (ASTRALA_ENGINE_GPU): cpu (default; portable x86-64-v2 / armv8 code), vulkan or cuda.
# libc++ and libc++abi are linked statically, so the programs only need the C runtime (and the GPU driver libraries).
set(ASTRALA_ENGINE_GPU "cpu" CACHE STRING "GPU backend of astrala-engine on Linux: cpu, vulkan or cuda")
set_property(CACHE ASTRALA_ENGINE_GPU PROPERTY STRINGS cpu vulkan cuda)

set(_eng_bash /bin/bash)
if(CMAKE_HOST_WIN32)   # MSYS2's bash, whose folder is on the PATH there; Windows starts programs by their Windows path
  find_program(ASTRALA_BASH bash REQUIRED)
  set(_eng_bash "${ASTRALA_BASH}")
endif()
add_custom_target(engine_sources_verified
  COMMAND "${_eng_bash}" "${_eng_repo}/engines/build.sh" verify
  COMMENT "engine: verifying engines/src against the pinned commits"
  VERBATIM)

set(_eng_bin "${CMAKE_CURRENT_BINARY_DIR}")
set(_eng_harden
  -fstack-protector-strong -ftrivial-auto-var-init=zero -fno-common -fno-strict-aliasing -fno-delete-null-pointer-checks
  -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3
  -fsanitize=signed-integer-overflow,bounds -fsanitize-trap=signed-integer-overflow,bounds
  -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE
  "-ffile-prefix-map=${_eng_src}/=engines/src/" "-ffile-prefix-map=${_eng_bin}/=engines/obj/")
if(ASTRALA_WINDOWS)
  list(APPEND _eng_harden -mguard=cf -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00)   # Control Flow Guard; Windows 10 APIs
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  list(APPEND _eng_harden -fPIE -mbranch-protection=standard)
else()
  list(APPEND _eng_harden -fPIE -fcf-protection=full)
endif()
list(JOIN _eng_harden " " _eng_flags)
set(_eng_cxx_flags "${_eng_flags} -stdlib=libc++")
if(ASTRALA_WINDOWS)
  # llvm-mingw: libc++, libunwind and the mingw runtime linked statically (each program needs only Windows' own DLLs);
  # ASLR (64-bit), DEP, Control Flow Guard.
  set(_eng_link "-static -mguard=cf -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -Wl,--gc-sections -Wl,--stack,8388608")
else()
  set(_eng_link "-stdlib=libc++ -static-libstdc++ -fuse-ld=lld -pie -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,--gc-sections")
endif()
set(_eng_toolchain "")
if(CMAKE_TOOLCHAIN_FILE)
  set(_eng_toolchain "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")   # cross builds (Windows from Linux)
endif()

set(_eng_gpu -DGGML_METAL=OFF -DGGML_BLAS=OFF)
set(_eng_sd_gpu "")
if(ASTRALA_ENGINE_GPU STREQUAL "vulkan")
  list(APPEND _eng_gpu -DGGML_VULKAN=ON)
  set(_eng_sd_gpu -DSD_VULKAN=ON)
elseif(ASTRALA_ENGINE_GPU STREQUAL "cuda")
  list(APPEND _eng_gpu -DGGML_CUDA=ON)
  set(_eng_sd_gpu -DSD_CUDA=ON)
elseif(NOT ASTRALA_ENGINE_GPU STREQUAL "cpu")
  message(FATAL_ERROR "ASTRALA_ENGINE_GPU must be cpu, vulkan or cuda (is ${ASTRALA_ENGINE_GPU})")
endif()

set(_eng_common
  -DCMAKE_BUILD_TYPE=Release
  ${_eng_toolchain} -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER} -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
  "-DCMAKE_C_FLAGS=${_eng_flags}" "-DCMAKE_CXX_FLAGS=${_eng_cxx_flags}"
  "-DCMAKE_EXE_LINKER_FLAGS=${_eng_link}"
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  ${_eng_gpu}
  -DGGML_NATIVE=OFF                                 # portable code: the same binary on every machine of this CPU family
  -DGGML_OPENMP=OFF -DGGML_CCACHE=OFF
  -DGGML_BUILD_TESTS=OFF -DGGML_BUILD_EXAMPLES=OFF)

# name | extra cmake args (comma separated) | folder of the programs in the build tree | programs (space separated)
set(_eng_projects
  "llama|-DLLAMA_OPENSSL=OFF,-DLLAMA_CONNECT=OFF,-DLLAMA_LLGUIDANCE=OFF,-DLLAMA_BUILD_UI=OFF,-DLLAMA_USE_PREBUILT_UI=OFF,-DLLAMA_BUILD_TESTS=OFF,-DLLAMA_BUILD_EXAMPLES=OFF,-DLLAMA_BUILD_TOOLS=ON,-DLLAMA_BUILD_SERVER=ON|bin|llama-server llama-bench llama-fit-params"
  "whisper|-DWHISPER_CURL=OFF,-DWHISPER_SDL2=OFF,-DWHISPER_BUILD_TESTS=OFF,-DWHISPER_BUILD_EXAMPLES=ON,-DWHISPER_BUILD_SERVER=ON,-DWHISPER_COREML=OFF,-DWHISPER_COMMON_FFMPEG=OFF|bin|whisper-cli whisper-server"
  "sd|-DSD_BUILD_SHARED_LIBS=OFF,-DSD_BUILD_SHARED_GGML_LIB=OFF,-DSD_BUILD_EXAMPLES=ON,-DSD_OPENSSL=OFF,-DSD_BUILD_BORINGSSL=OFF,-DSD_SERVER_BUILD_FRONTEND=OFF,-DSD_BUILD_TESTS=OFF|bin|sd-cli sd-server"
  "acestep||.|ace-lm ace-synth ace-server ace-understand")

set(_eng_tool_dir "${CMAKE_BINARY_DIR}/bin/astrala-engine.d")
set(_eng_installs "")
foreach(spec IN LISTS _eng_projects)
  string(REPLACE "|" ";" parts "${spec}")
  list(GET parts 0 name)
  list(GET parts 1 extra)
  list(GET parts 2 outdir)
  list(GET parts 3 programs)
  string(REPLACE "," ";" extra "${extra}")
  string(REPLACE " " ";" programs "${programs}")
  set(gpu_extra "")
  if(name STREQUAL "sd")
    set(gpu_extra ${_eng_sd_gpu})
  endif()
  ExternalProject_Add(engine_${name}
    SOURCE_DIR "${_eng_src}/${name}"
    BINARY_DIR "${_eng_bin}/${name}"
    PREFIX "${_eng_bin}/${name}-ep"
    DOWNLOAD_COMMAND "" UPDATE_COMMAND "" PATCH_COMMAND "" INSTALL_COMMAND ""
    CMAKE_GENERATOR "Ninja"
    CMAKE_ARGS ${_eng_common} ${gpu_extra} ${extra}
    BUILD_COMMAND ${CMAKE_COMMAND} --build "${_eng_bin}/${name}" --target ${programs} -j ${ASTRALA_ENGINE_JOBS}
    BUILD_ALWAYS ON
    EXCLUDE_FROM_ALL ON
    DEPENDS engine_sources_verified
    LOG_CONFIGURE ON LOG_BUILD ON LOG_OUTPUT_ON_FAILURE ON)
  # The programs, copied (not linked) under their tool names into astrala-engine.d/.
  set(copies "")
  foreach(p IN LISTS programs)
    list(APPEND copies COMMAND ${CMAKE_COMMAND} -E copy "${_eng_bin}/${name}/${outdir}/${p}${CMAKE_EXECUTABLE_SUFFIX}" "${_eng_tool_dir}/${p}${CMAKE_EXECUTABLE_SUFFIX}")
  endforeach()
  add_custom_target(engine_${name}_installed
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_eng_tool_dir}"
    ${copies}
    DEPENDS engine_${name}
    COMMENT "engine: ${name} programs -> astrala-engine.d/"
    VERBATIM)
  list(APPEND _eng_installs engine_${name}_installed)
endforeach()

add_executable(astrala-engine EXCLUDE_FROM_ALL engine_main.cpp)
add_dependencies(astrala-engine ${_eng_installs})
target_link_libraries(astrala-engine PRIVATE astrala_flags)
if(ASTRALA_WINDOWS)
  target_link_options(astrala-engine PRIVATE -static)
else()
  target_link_options(astrala-engine PRIVATE -static-libstdc++)
endif()
set_target_properties(astrala-engine PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

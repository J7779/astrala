# astrala-engine: llama.cpp, whisper.cpp, stable-diffusion.cpp and acestep.cpp compiled from source into ONE program,
#   astrala-engine <tool> [args...]     tool: llama-server llama-bench llama-fit-params whisper-cli whisper-server sd-cli sd-server
#                                             ace-lm ace-synth ace-server ace-understand
# The core starts it as a separate, sandboxed child process (platform::engine_command); it is never linked into
# astrala-server. Sources: engines/src/<project>, fetched at the commits pinned in engines/build.sh and verified
# before every build (`engines/build.sh verify`). Pins and licences: engines/MANIFEST.md.
#
# Why each project is a separate sub-build (ExternalProject with SOURCE_DIR, no download step): the four projects
# define the same CMake target names (ggml, ggml-base, ggml-cpu, ggml-metal, common), so they cannot be configured in
# one CMake tree, and each needs its own ggml: stable-diffusion.cpp builds leejet/ggml with extensions
# (GGML_MAX_NAME=160, which changes struct ggml_tensor; GGML_TYPE_F8_E5M2; GGML_GLU_OP_SITU; scheduler callbacks;
# extra Metal kernels), acestep.cpp builds the ServeurpersoCom/ggml fork with GGML_MAX_NAME=128 and an older API,
# whisper.cpp v1.9.6 vendors an older ggml than llama.cpp v1.1.1. isolate.cmake then makes every project one object
# whose only global symbols are its <tool>_main entry points (all of its ggml and code local), and the executable
# below links the four objects with the dispatcher. Each ggml copy keeps its Metal shader library embedded.
#
# Third-party flags: the upstream code is compiled with Astrala's hardening (the code-generation part of
# cmake/Hardening.cmake: stack protector, zero-initialised stack, no strict aliasing, null checks kept, branch
# protection, PIE, _FORTIFY_SOURCE=3, libc++ extensive hardening, trapping signed-overflow and bounds checks) but
# WITHOUT Astrala's warning flags and -Werror: those apply to Astrala's own code, the third-party code is not ours to
# fix. This exception is scoped to the four sub-builds below; the dispatcher (engine_main.cpp) uses astrala_flags.
#
# Built only when ASTRALA_ENGINE is ON (default: Release builds without sanitizers, i.e. the shipped configuration).
# The engines are always compiled in their Release configuration (-O3). The target is not part of `all` (a full engine
# build takes a long time; other Release trees should not start one by accident): build it by name,
#   cmake --build <build> --target astrala-engine
# as engines/build.sh and deploy/macos/build_app.sh do. Output: <build>/bin/astrala-engine, ad-hoc signed.
include(ExternalProject)

if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT ASTRALA_SANITIZE AND NOT ASTRALA_SANITIZE_THREAD)
  set(_engine_default ON)
else()
  set(_engine_default OFF)
endif()
option(ASTRALA_ENGINE "Build astrala-engine (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp)" ${_engine_default})
set(ASTRALA_ENGINE_JOBS 6 CACHE STRING "Parallel jobs of each engine sub-build")
if(NOT ASTRALA_ENGINE)
  message(STATUS "engine: astrala-engine not built (ASTRALA_ENGINE=OFF; ON by default in Release)")
  return()
endif()

get_filename_component(_eng_repo "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
set(_eng_src "${_eng_repo}/engines/src")
foreach(p llama whisper sd acestep)
  if(NOT EXISTS "${_eng_src}/${p}/CMakeLists.txt")
    message(WARNING "engine: ${_eng_src}/${p} is missing, astrala-engine is not configured. Run engines/build.sh fetch "
                    "(pinned, verified sources) and configure again.")
    return()
  endif()
endforeach()
if(NOT ASTRALA_MACOS)
  # Linux (and later Windows): each upstream program is its own executable, run by astrala-engine (engine_other.cmake).
  include(${CMAKE_CURRENT_SOURCE_DIR}/engine_other.cmake)
  return()
endif()
find_program(ASTRALA_LD ld PATHS /usr/bin NO_DEFAULT_PATH REQUIRED)
find_program(ASTRALA_NM nm PATHS /usr/bin NO_DEFAULT_PATH REQUIRED)

# The sources must be exactly the pinned commits (clean trees, submodules at their recorded commits) at every build.
add_custom_target(engine_sources_verified
  COMMAND /bin/bash "${_eng_repo}/engines/build.sh" verify
  COMMENT "engine: verifying engines/src against the pinned commits"
  VERBATIM)

set(_eng_bin "${CMAKE_CURRENT_BINARY_DIR}")
set(_eng_harden
  -fstack-protector-strong -ftrivial-auto-var-init=zero -fno-common -fno-strict-aliasing -fno-delete-null-pointer-checks
  -mbranch-protection=standard -fPIE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3
  -fsanitize=signed-integer-overflow,bounds -fsanitize-trap=signed-integer-overflow,bounds
  -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE
  "-ffile-prefix-map=${_eng_src}/=engines/src/" "-ffile-prefix-map=${_eng_bin}/=engines/obj/")
list(JOIN _eng_harden " " _eng_flags)
set(_eng_common
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++
  -DCMAKE_OBJC_COMPILER=/usr/bin/clang -DCMAKE_OBJCXX_COMPILER=/usr/bin/clang++
  "-DCMAKE_C_FLAGS=${_eng_flags}" "-DCMAKE_CXX_FLAGS=${_eng_flags}"
  "-DCMAKE_OBJC_FLAGS=${_eng_flags}" "-DCMAKE_OBJCXX_FLAGS=${_eng_flags}"
  "-DCMAKE_EXE_LINKER_FLAGS=-Wl,-pie -Wl,-dead_strip"
  -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF          # plain Mach-O objects for `ld -r` (no LLVM bitcode)
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}
  -DGGML_METAL=ON -DGGML_METAL_EMBED_LIBRARY=ON    # shaders compiled into the binary: no .metallib to replace
  -DGGML_NATIVE=OFF                                 # generic arm64: the same binary on every Apple-silicon Mac
  -DGGML_BLAS=ON -DGGML_BLAS_VENDOR=Apple -DGGML_OPENMP=OFF -DGGML_CCACHE=OFF
  -DGGML_BUILD_TESTS=OFF -DGGML_BUILD_EXAMPLES=OFF)

# name | extra cmake args (comma separated) | "<link dir>|<target>|<symbol>" programs (space separated)
set(_eng_projects
  "llama|-DLLAMA_OPENSSL=OFF,-DLLAMA_CONNECT=OFF,-DLLAMA_LLGUIDANCE=OFF,-DLLAMA_BUILD_UI=OFF,-DLLAMA_USE_PREBUILT_UI=OFF,-DLLAMA_BUILD_TESTS=OFF,-DLLAMA_BUILD_EXAMPLES=OFF,-DLLAMA_BUILD_TOOLS=ON,-DLLAMA_BUILD_SERVER=ON|tools/server:llama-server:llama_server_main tools/llama-bench:llama-bench:llama_bench_main tools/fit-params:llama-fit-params:llama_fit_params_main"
  "whisper|-DWHISPER_CURL=OFF,-DWHISPER_SDL2=OFF,-DWHISPER_BUILD_TESTS=OFF,-DWHISPER_BUILD_EXAMPLES=ON,-DWHISPER_BUILD_SERVER=ON,-DWHISPER_COREML=OFF,-DWHISPER_COMMON_FFMPEG=OFF|examples/cli:whisper-cli:whisper_cli_main examples/server:whisper-server:whisper_server_main"
  "sd|-DSD_METAL=ON,-DSD_BUILD_SHARED_LIBS=OFF,-DSD_BUILD_SHARED_GGML_LIB=OFF,-DSD_BUILD_EXAMPLES=ON,-DSD_OPENSSL=OFF,-DSD_BUILD_BORINGSSL=OFF,-DSD_SERVER_BUILD_FRONTEND=OFF,-DSD_BUILD_TESTS=OFF|examples/cli:sd-cli:sd_cli_main examples/server:sd-server:sd_server_main"
  "acestep||.:ace-lm:ace_lm_main .:ace-synth:ace_synth_main .:ace-server:ace_server_main .:ace-understand:ace_understand_main")

set(_eng_objects "")
foreach(spec IN LISTS _eng_projects)
  string(REPLACE "|" ";" parts "${spec}")
  list(GET parts 0 name)
  list(GET parts 1 extra)
  list(GET parts 2 programs)
  string(REPLACE "," ";" extra "${extra}")
  string(REPLACE " " ";" programs "${programs}")
  set(targets "")
  set(tools "")
  foreach(p IN LISTS programs)
    string(REPLACE ":" ";" pp "${p}")
    list(GET pp 0 linkdir)
    list(GET pp 1 target)
    list(GET pp 2 symbol)
    list(APPEND targets ${target})
    list(APPEND tools "${linkdir}|${target}|${symbol}")
  endforeach()
  list(JOIN tools "," tools_arg)
  set(obj "${_eng_bin}/engine_${name}.o")
  ExternalProject_Add(engine_${name}
    SOURCE_DIR "${_eng_src}/${name}"
    BINARY_DIR "${_eng_bin}/${name}"
    PREFIX "${_eng_bin}/${name}-ep"
    DOWNLOAD_COMMAND "" UPDATE_COMMAND "" PATCH_COMMAND "" INSTALL_COMMAND ""
    CMAKE_GENERATOR "Unix Makefiles"
    CMAKE_ARGS ${_eng_common} ${extra}
    BUILD_COMMAND ${CMAKE_COMMAND} --build "${_eng_bin}/${name}" --target ${targets} -j ${ASTRALA_ENGINE_JOBS}
    BUILD_ALWAYS ON
    EXCLUDE_FROM_ALL ON
    DEPENDS engine_sources_verified
    LOG_CONFIGURE ON LOG_BUILD ON LOG_OUTPUT_ON_FAILURE ON)
  # Re-isolated after every sub-build (cheap next to the build; the object only changes when the programs do).
  add_custom_target(engine_${name}_isolated
    COMMAND ${CMAKE_COMMAND} "-DBUILD_DIR=${_eng_bin}/${name}" "-DOUT=${obj}" "-DLD=${ASTRALA_LD}" "-DNM=${ASTRALA_NM}"
            "-DTOOLS=${tools_arg}" -P "${CMAKE_CURRENT_SOURCE_DIR}/isolate.cmake"
    BYPRODUCTS "${obj}"
    DEPENDS engine_${name} "${CMAKE_CURRENT_SOURCE_DIR}/isolate.cmake"
    COMMENT "engine: ${name} -> one object exporting only its entry points"
    VERBATIM)
  list(APPEND _eng_objects "${obj}")
  set_source_files_properties("${obj}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
  list(APPEND _eng_isolated engine_${name}_isolated)
endforeach()

add_executable(astrala-engine EXCLUDE_FROM_ALL engine_main.cpp ${_eng_objects})
add_dependencies(astrala-engine ${_eng_isolated})
target_link_libraries(astrala-engine PRIVATE astrala_flags
  "-framework Foundation" "-framework Metal" "-framework MetalKit" "-framework Accelerate")
set_target_properties(astrala-engine PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
# Ad-hoc signature with the hardened runtime, as the app's packer signs it (it re-signs inside the bundle).
add_custom_command(TARGET astrala-engine POST_BUILD
  COMMAND /usr/bin/codesign --force --sign - --options runtime --timestamp=none --identifier org.astrala.engine
          "$<TARGET_FILE:astrala-engine>"
  VERBATIM)

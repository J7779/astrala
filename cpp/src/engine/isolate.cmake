# Turns the programs of one upstream engine build (llama.cpp, whisper.cpp, stable-diffusion.cpp or acestep.cpp) into
# ONE relocatable object whose only global symbols are the renamed entry points (<tool>_main). Everything else (that
# project's ggml copy, its libraries, the programs' own code) becomes local, so the four projects, each with its own
# ggml, can be linked into one executable without any symbol clash. Run with `cmake -P`:
#
#   cmake -DBUILD_DIR=<upstream build dir> -DOUT=<result .o> -DLD=<ld> -DNM=<nm>
#         -DTOOLS="<link dir>|<target>|<symbol>,..." -P isolate.cmake
#
#   <link dir>  folder of the target, relative to BUILD_DIR, holding CMakeFiles/<target>.dir/link.txt
#   <target>    the upstream program target (llama-server, sd-cli, ...)
#   <symbol>    the C symbol its main() is renamed to (llama_server_main, ...)
#
# How (ld64 semantics, Apple ld): `ld -r` merges objects into one; symbols left out of -exported_symbol(s_list) or
# named by -unexported_symbol(s_list) become private externs, and `ld -r` turns private externs into non-external
# (local) symbols. Steps:
#   1. per program: its own objects + the archives only it uses, `-alias _main _<symbol>`, `_main` made local, and the
#      non-weak symbols another program of the same project also defines (e.g. stable-diffusion.cpp compiles
#      examples/common/*.cpp into both sd-cli and sd-server) made local. Weak definitions stay global so that inline
#      variables and templates shared with the libraries keep one instance (the One Definition Rule of that project).
#   2. per project: the program objects + the shared archives (only the members that are referenced are loaded, as in
#      a normal link), every symbol but the <symbol>s made local.
# The script then checks with nm that the result exports exactly the <symbol>s and leaves no `_main`.
cmake_minimum_required(VERSION 3.28)

foreach(v BUILD_DIR OUT LD NM TOOLS)
  if(NOT DEFINED ${v} OR "${${v}}" STREQUAL "")
    message(FATAL_ERROR "isolate.cmake: ${v} is required")
  endif()
endforeach()

set(work "${OUT}.work")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")

# ---- parse every program's link line
set(all_archives "")
set(tool_names "")
string(REPLACE "," ";" TOOLS "${TOOLS}")
foreach(spec IN LISTS TOOLS)
  string(REPLACE "|" ";" parts "${spec}")
  list(GET parts 0 linkdir)
  list(GET parts 1 target)
  list(GET parts 2 symbol)
  set(dir "${BUILD_DIR}/${linkdir}")
  set(link_txt "${dir}/CMakeFiles/${target}.dir/link.txt")
  if(NOT EXISTS "${link_txt}")
    message(FATAL_ERROR "isolate.cmake: ${link_txt} not found (was ${target} built?)")
  endif()
  file(READ "${link_txt}" line)
  string(STRIP "${line}" line)
  separate_arguments(tokens UNIX_COMMAND "${line}")
  set(objs "")
  set(archives "")
  set(skip_next FALSE)
  foreach(t IN LISTS tokens)
    if(skip_next)
      set(skip_next FALSE)
      continue()
    endif()
    if(t STREQUAL "-o" OR t STREQUAL "-framework")
      set(skip_next TRUE)
      continue()
    endif()
    if(t MATCHES "^-")
      continue()
    endif()
    if(t MATCHES "\\.o$")
      cmake_path(ABSOLUTE_PATH t BASE_DIRECTORY "${dir}" NORMALIZE OUTPUT_VARIABLE p)
      list(APPEND objs "${p}")
    elseif(t MATCHES "\\.a$")
      cmake_path(ABSOLUTE_PATH t BASE_DIRECTORY "${dir}" NORMALIZE OUTPUT_VARIABLE p)
      list(APPEND archives "${p}")
    endif()
  endforeach()
  if(objs STREQUAL "")
    message(FATAL_ERROR "isolate.cmake: no objects in ${link_txt}")
  endif()
  list(REMOVE_DUPLICATES archives)
  set(objs_${symbol} "${objs}")
  set(archives_${symbol} "${archives}")
  list(APPEND tool_names "${symbol}")
  list(APPEND all_archives ${archives})
endforeach()

# Archives used by more than one program are shared (linked once, in step 2); the others belong to their program.
set(shared_archives "")
foreach(a IN LISTS all_archives)
  list(FIND shared_archives "${a}" seen)
  if(NOT seen EQUAL -1)
    continue()
  endif()
  set(users 0)
  foreach(s IN LISTS tool_names)
    list(FIND archives_${s} "${a}" i)
    if(NOT i EQUAL -1)
      math(EXPR users "${users} + 1")
    endif()
  endforeach()
  list(LENGTH tool_names ntools)
  if(users GREATER 1 OR ntools EQUAL 1)
    list(APPEND shared_archives "${a}")
  endif()
endforeach()

function(run_checked)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0)
    string(REPLACE ";" " " cmd "${ARGN}")
    message(FATAL_ERROR "isolate.cmake: failed (${rc}): ${cmd}\n${out}\n${err}")
  endif()
  # ld warnings about upstream objects are not errors, but are shown
  if(NOT err STREQUAL "")
    message(STATUS "${err}")
  endif()
endfunction()

# Defined, non-weak, external symbols of an object (nm -m: "(__TEXT,__text) external _foo").
function(strong_globals obj out)
  execute_process(COMMAND "${NM}" -m "${obj}" RESULT_VARIABLE rc OUTPUT_VARIABLE text)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "isolate.cmake: nm failed on ${obj}")
  endif()
  string(REPLACE "\n" ";" lines "${text}")
  set(names "")
  foreach(l IN LISTS lines)
    if(l MATCHES "\\(undefined\\)" OR l MATCHES "weak" OR l MATCHES "non-external")
      continue()
    endif()
    if(l MATCHES " external ([^ ]+)$")
      list(APPEND names "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  set(${out} "${names}" PARENT_SCOPE)
endfunction()

# ---- step 1a: each program alone, main renamed
foreach(s IN LISTS tool_names)
  set(own "")
  foreach(a IN LISTS archives_${s})
    list(FIND shared_archives "${a}" i)
    if(i EQUAL -1)
      list(APPEND own "${a}")
    endif()
  endforeach()
  set(own_${s} "${own}")
  run_checked("${LD}" -r -arch arm64 -o "${work}/${s}.pass1.o" ${objs_${s}} ${own}
              -alias _main "_${s}" -unexported_symbol _main)
  strong_globals("${work}/${s}.pass1.o" strong_${s})
endforeach()

# ---- step 1b: strong symbols defined by more than one program of this project are made local in each
foreach(s IN LISTS tool_names)
  set(clash "")
  foreach(name IN LISTS strong_${s})
    if(name STREQUAL "_${s}")
      continue()
    endif()
    foreach(o IN LISTS tool_names)
      if(o STREQUAL s)
        continue()
      endif()
      list(FIND strong_${o} "${name}" i)
      if(NOT i EQUAL -1)
        list(APPEND clash "${name}")
        break()
      endif()
    endforeach()
  endforeach()
  list(JOIN clash "\n" clash_text)
  file(WRITE "${work}/${s}.local.txt" "_main\n${clash_text}\n")
  run_checked("${LD}" -r -arch arm64 -o "${work}/${s}.o" ${objs_${s}} ${own_${s}}
              -alias _main "_${s}" -unexported_symbols_list "${work}/${s}.local.txt")
  list(LENGTH clash n)
  message(STATUS "isolate: ${s}: ${n} symbol(s) shared with another program made local")
endforeach()

# ---- step 2: the project as one object, only the entry points global
set(exports "")
set(tool_objs "")
foreach(s IN LISTS tool_names)
  string(APPEND exports "_${s}\n")
  list(APPEND tool_objs "${work}/${s}.o")
endforeach()
file(WRITE "${work}/exports.txt" "${exports}")
run_checked("${LD}" -r -arch arm64 -o "${OUT}.tmp" ${tool_objs} ${shared_archives}
            -exported_symbols_list "${work}/exports.txt")

# ---- check: defined globals are exactly the entry points; no main left
execute_process(COMMAND "${NM}" -gUj "${OUT}.tmp" RESULT_VARIABLE rc OUTPUT_VARIABLE text)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "isolate.cmake: nm failed on ${OUT}.tmp")
endif()
string(STRIP "${text}" text)
string(REPLACE "\n" ";" defined "${text}")
list(SORT defined)
set(expected "")
foreach(s IN LISTS tool_names)
  list(APPEND expected "_${s}")
endforeach()
list(SORT expected)
if(NOT defined STREQUAL expected)
  message(FATAL_ERROR "isolate.cmake: ${OUT} exports [${defined}], expected [${expected}]")
endif()
file(RENAME "${OUT}.tmp" "${OUT}")
file(REMOVE_RECURSE "${work}")
message(STATUS "isolate: ${OUT}: exports ${expected}")

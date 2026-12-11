# test_round5_exec calls product libraries in process where the Python file imported astrala modules:
# feat_actions (triggers storage and limits, guarded_request; private header engine.hpp), feat_agent (narrow_policy,
# run_builtin run_command), feat_flows (stricter_mode), feat_studiotest (command_blocked, rules; private header
# schema.hpp), feat_devtools (Review-mode line budget, gitops, interpreter profile), feat_workspace (terminal decide),
# app (HOST_TOOLS); zlib (the gzip bomb). The JavaScript interpreter helper (helperkit target `interpreter`) is used
# by the EXEC-3 probes when it is in the build.
if(TARGET http_security_test_round5_exec)
  foreach(_lib feat_actions feat_studiotest feat_devtools feat_flows feat_agent feat_workspace)
    if(TARGET astrala_${_lib})
      target_link_libraries(http_security_test_round5_exec PRIVATE astrala_${_lib})
    endif()
  endforeach()
  target_link_libraries(http_security_test_round5_exec PRIVATE z)
  target_include_directories(http_security_test_round5_exec PRIVATE ${CMAKE_SOURCE_DIR}/src/feat_actions ${CMAKE_SOURCE_DIR}/src)
  if(TARGET interpreter)
    add_dependencies(http_security_test_round5_exec interpreter)
    target_compile_definitions(http_security_test_round5_exec PRIVATE X3B_INTERPRETER="$<TARGET_FILE:interpreter>")
  endif()
endif()
if(TARGET http_security_test_round5_exec AND TARGET astrala_cdp)
  target_link_libraries(http_security_test_round5_exec PRIVATE astrala_cdp)
  target_compile_definitions(http_security_test_round5_exec PRIVATE X3B_HAVE_CDP=1)
endif()

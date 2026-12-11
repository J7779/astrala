# tests/security/test_findings.py -> http_security_test_findings: calls studio / tools (feat_agent), the knowledge
# store (feat_knowledge), rules (feat_studiotest), policy and selfcheck (app), netclient and http in process.
if(TARGET http_security_test_findings)
  get_target_property(_x1_libs http_security_test_findings LINK_LIBRARIES)
  foreach(_lib astrala_feat_studiotest)   # brings feat_agent, and feat_agent brings feat_knowledge when it is configured
    if(TARGET ${_lib} AND NOT "${_lib}" IN_LIST _x1_libs)
      target_link_libraries(http_security_test_findings PRIVATE ${_lib})
    endif()
  endforeach()
endif()

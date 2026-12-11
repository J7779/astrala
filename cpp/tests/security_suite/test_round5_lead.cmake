# test_round5_lead calls the rule engine in process (rules.evaluate, tools.command_blocked), as the Python file did.
if(TARGET http_security_test_round5_lead AND TARGET astrala_feat_studiotest)
  target_link_libraries(http_security_test_round5_lead PRIVATE astrala_feat_studiotest)
endif()

# tests/security/test_model_safety.py -> http_security_test_model_safety: calls modelsafety (feat_localmodels) and
# proc::Environment::harden_for_models in process.
if(TARGET http_security_test_model_safety AND TARGET astrala_feat_localmodels)
  get_target_property(_x1_libs http_security_test_model_safety LINK_LIBRARIES)
  if(NOT "astrala_feat_localmodels" IN_LIST _x1_libs)   # the parts may be included twice
    target_link_libraries(http_security_test_model_safety PRIVATE astrala_feat_localmodels)
  endif()
endif()

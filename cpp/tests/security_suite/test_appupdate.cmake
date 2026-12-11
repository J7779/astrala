# tests/security/test_appupdate.py -> http_security_test_appupdate: calls appupdate (feat_helpers) and the default
# settings (app) in process.
if(TARGET http_security_test_appupdate AND TARGET astrala_feat_helpers)
  get_target_property(_x1_libs http_security_test_appupdate LINK_LIBRARIES)
  if(NOT "astrala_feat_helpers" IN_LIST _x1_libs)   # the parts may be included twice
    target_link_libraries(http_security_test_appupdate PRIVATE astrala_feat_helpers)
  endif()
endif()

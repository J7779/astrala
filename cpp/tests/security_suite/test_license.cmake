# tests/security/test_license.py -> http_security_test_license: also calls the licence library and the licence
# feature (build_key_config, gate_allows; private header src/feat_appmgmt/license_feature.hpp) in process.
if(TARGET http_security_test_license AND TARGET astrala_feat_appmgmt)
  get_target_property(_x1_libs http_security_test_license LINK_LIBRARIES)
  if(NOT "astrala_feat_appmgmt" IN_LIST _x1_libs)   # the parts may be included twice
    target_link_libraries(http_security_test_license PRIVATE astrala_feat_appmgmt)
  endif()
endif()

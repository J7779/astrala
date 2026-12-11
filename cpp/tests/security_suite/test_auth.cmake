# tests/security/test_auth.py -> http_security_test_auth: the sign-in package in process (AuthCore, Users,
# RateLimiter, the feat_auth test app of cpp/tests/feat_auth/fakes.hpp with the private headers of src/feat_auth)
# and feat_authx::OIDC (private header src/feat_authx/oidc.hpp).
if(TARGET http_security_test_auth AND TARGET astrala_feat_authx)
  get_target_property(_x1_libs http_security_test_auth LINK_LIBRARIES)
  if(NOT "astrala_feat_authx" IN_LIST _x1_libs)
    target_link_libraries(http_security_test_auth PRIVATE astrala_feat_authx)
    target_include_directories(http_security_test_auth PRIVATE ${CMAKE_SOURCE_DIR}/src/feat_auth
                               ${CMAKE_SOURCE_DIR}/src/feat_authx ${CMAKE_SOURCE_DIR}/tests)
    target_compile_definitions(http_security_test_auth PRIVATE ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/..")
  endif()
endif()

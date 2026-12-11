# The kit-based port of test_v1_key_order.py (v1_key_order.cpp): drives the real astrala-server, so it is built only
# when the configure has the test kit (src/http_suite) and the server. Included, deferred to the end of the
# configure, by src/feat_imagegen/CMakeLists.txt:
#   cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL include ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/v1_key_order.cmake)
if(TARGET astrala_http_suite AND TARGET astrala-server AND NOT TARGET http_feat_imagegen_v1_key_order)
  add_executable(http_feat_imagegen_v1_key_order ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/v1_key_order.cpp)
  target_link_libraries(http_feat_imagegen_v1_key_order PRIVATE astrala_http_suite z)
  add_dependencies(http_feat_imagegen_v1_key_order astrala-server)
  add_test(NAME feat_imagegen.v1_key_order COMMAND http_feat_imagegen_v1_key_order)
  set_tests_properties(feat_imagegen.v1_key_order PROPERTIES LABELS "http_suite;feat_imagegen" SKIP_RETURN_CODE 77 TIMEOUT 1800)
endif()

# The real-model suite (test_real_*.cpp, cpp/tests/run_real_models.sh): label "real" (ctest -L real), never in
# parallel (RUN_SERIAL: one big model at a time), long timeouts. Every case skips (exit 77) unless ASTRALA_REAL_MODEL=1.
file(GLOB _real_srcs ${CMAKE_SOURCE_DIR}/tests/integration_suite/test_real_*.cpp)
foreach(_src IN LISTS _real_srcs)
  get_filename_component(_name ${_src} NAME_WE)
  if(TEST integration.${_name})
    set_tests_properties(integration.${_name} PROPERTIES LABELS "http_suite;integration;real" RUN_SERIAL TRUE TIMEOUT 5400)
  endif()
endforeach()

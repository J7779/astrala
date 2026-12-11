# tests/integration/test_imagegen_real.py -> http_integration_test_imagegen_real: finds the engine program through
# platform::engine_program(), as the server does.
if(TARGET http_integration_test_imagegen_real AND TARGET astrala_platform)
  get_target_property(_ig_libs http_integration_test_imagegen_real LINK_LIBRARIES)
  if(NOT "astrala_platform" IN_LIST _ig_libs)
    target_link_libraries(http_integration_test_imagegen_real PRIVATE astrala_platform)
  endif()
endif()

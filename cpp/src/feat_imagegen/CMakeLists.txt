# astrala_feat_imagegen (WP-21): image and video generation with stable-diffusion.cpp (sd-cli child per job), the
# Create page API, the galleries, the admin view of every generator's jobs, /v1/images/* and /v1/rerank
# (features "imagegen" 108 and "videogen" 120). Python: astrala/{imagegen,videogen}.py and
# astrala/features/{imagegen,videogen}.py.
astrala_library(feat_imagegen
  SOURCES common.cpp families.cpp requests.cpp engine.cpp service.cpp routes.cpp register.cpp
  DEPS app db media textlib proc crypto netclient platform feat_providers feat_localmodels)
target_include_directories(astrala_feat_imagegen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_imagegen PROPERTIES ASTRALA_FEATURE_SET ON)

# /v1/images/generations, /v1/images/edits and /v1/rerank need the /v1 gate of feat_apicompat (WP-10), which also
# serves /api/media/files/{fid}. feat_apicompat is configured before this folder, but check at the end of configure
# so the order of add_subdirectory never matters. Without it, this library serves /api/media/files/{fid} itself.
function(astrala_imagegen_apicompat)
  if(TARGET astrala_feat_apicompat)
    target_link_libraries(astrala_feat_imagegen PUBLIC astrala_feat_apicompat)
    target_compile_definitions(astrala_feat_imagegen PRIVATE ASTRALA_IMAGEGEN_APICOMPAT=1)
    message(STATUS "feat_imagegen: /v1 image routes through feat_apicompat")
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_imagegen_apicompat)

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/main.cpp)
  file(GLOB _ig_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/*_test.cpp)
  astrala_test(feat_imagegen SOURCES
    ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/main.cpp ${_ig_tests}
    ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
  target_include_directories(test_feat_imagegen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                        ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
  if(APPLE)   # as astrala-server: feature libraries in a dependency cycle are repeated; Apple ld warns about it
    target_link_options(test_feat_imagegen PRIVATE "LINKER:-no_warn_duplicate_libraries")
  endif()
  get_filename_component(_wp21_build ${CMAKE_BINARY_DIR} NAME)
  target_compile_definitions(test_feat_imagegen PRIVATE
    ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
    ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp21/${_wp21_build}"
    ASTRALA_IG_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_imagegen/fixtures")
  if(EXISTS ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/fake_sdcli.cpp)
    add_executable(astrala-fake-sdcli ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/fake_sdcli.cpp)
    target_link_libraries(astrala-fake-sdcli PRIVATE astrala_base)
    if(ASTRALA_WINDOWS)
      target_link_libraries(astrala-fake-sdcli PRIVATE ws2_32)   # the "network" probe (tests/http/tsock.hpp)
    endif()
    add_dependencies(test_feat_imagegen astrala-fake-sdcli)
    target_compile_definitions(test_feat_imagegen PRIVATE ASTRALA_IG_FAKE_SDCLI="$<TARGET_FILE:astrala-fake-sdcli>")
  endif()
endif()
# The kit-based port of test_v1_key_order.py: needs the test kit and astrala-server, which exist only at the end of
# the configure (tests/feat_imagegen/v1_key_order.cmake checks for them).
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL include ${CMAKE_SOURCE_DIR}/tests/feat_imagegen/v1_key_order.cmake)

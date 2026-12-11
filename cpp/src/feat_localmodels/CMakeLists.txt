# astrala_feat_localmodels (WP-05): llama.cpp provider (llama-server supervision), models.ini presets, the model
# library scan, the Hugging Face hub client and download manager, model safety checks, GGUF header reader.
astrala_library(feat_localmodels
  SOURCES modelsafety.cpp gguf.cpp presets.cpp library.cpp hfhub.cpp memfit.cpp llamacpp.cpp llama_transport.cpp routes.cpp register.cpp
  DEPS app netclient crypto textlib feat_providers feat_providers_parser)
set_target_properties(astrala_feat_localmodels PROPERTIES ASTRALA_FEATURE_SET ON)
target_include_directories(astrala_feat_localmodels PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

file(GLOB _wp05_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_localmodels/*.cpp)
list(FILTER _wp05_tests EXCLUDE REGEX "/fake_[a-z]+\\.cpp$")   # the fake programs below
astrala_test(feat_localmodels SOURCES ${_wp05_tests})
target_include_directories(test_feat_localmodels PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
get_filename_component(_wp05_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_wp05_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_localmodels PRIVATE
  ASTRALA_REPO_ROOT="${_wp05_root}"
  WP05_SCRATCH="${_wp05_root}/.test-data/cpp-wp05/${_wp05_build_name}"
  WP05_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_localmodels/fixtures"
  WP05_FAKE_LLAMA="$<TARGET_FILE:astrala-test-fake-llama>"
  WP05_FAKE_HUB="$<TARGET_FILE:astrala-test-fake-hub>")
# The fake llama-server and the fake Hugging Face Hub the tests start (C++; they replaced fake_llama.py / fake_hub.py).
foreach(_fake IN ITEMS llama hub)
  add_executable(astrala-test-fake-${_fake} ${CMAKE_SOURCE_DIR}/tests/feat_localmodels/fake_${_fake}.cpp)
  target_link_libraries(astrala-test-fake-${_fake} PRIVATE astrala_base)
  if(ASTRALA_WINDOWS)
    target_link_libraries(astrala-test-fake-${_fake} PRIVATE ws2_32)   # Winsock (tests/mini_http.hpp, tests/http/tsock.hpp)
  endif()
  add_dependencies(test_feat_localmodels astrala-test-fake-${_fake})
endforeach()
target_link_libraries(astrala-test-fake-hub PRIVATE astrala_crypto)   # SHA-256 / SHA-1 of the fake files

# The core's HTTP test client (tests/app/support.cpp) for the route tests.
add_library(test_feat_localmodels_support OBJECT ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_localmodels_support PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/tests)
target_include_directories(test_feat_localmodels_support PRIVATE $<TARGET_PROPERTY:astrala_app,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_options(test_feat_localmodels_support PRIVATE $<TARGET_PROPERTY:astrala_app,INTERFACE_COMPILE_OPTIONS>)
target_link_libraries(test_feat_localmodels_support PRIVATE astrala_flags)   # ASTRALA_<platform> definitions (tests/http/tsock.hpp)
target_compile_definitions(test_feat_localmodels_support PRIVATE
  ASTRALA_APP_ROOT="${_wp05_root}"
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${_wp05_root}/.test-data/cpp-wp05/${_wp05_build_name}/core")
target_link_libraries(test_feat_localmodels PRIVATE test_feat_localmodels_support)
target_include_directories(test_feat_localmodels PRIVATE ${CMAKE_SOURCE_DIR}/tests/app)

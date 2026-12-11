# astrala_app (WP-01): configuration, Services, the request pipeline, the policy table, run registry / SSE, core
# routes and the Application that owns the http server. Feature packages (cpp/src/feat_*) link it.
astrala_library(app
  SOURCES config.cpp security.cpp selfcheck.cpp policy.cpp pattern.cpp store.cpp services.cpp events.cpp
          context.cpp templates.cpp pipeline.cpp core_routes.cpp app.cpp dispatch.cpp listeners.cpp
  DEPS base http db proc textlib platform
  LIBS $<$<BOOL:${ASTRALA_WINDOWS}>:iphlpapi> $<$<BOOL:${ASTRALA_WINDOWS}>:advapi32>)   # Windows: listeners.cpp TCP tables, selfcheck token
target_include_directories(astrala_app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/http)   # src/http: fileio.hpp / netsock.hpp
# Item 35: the guarded clients' own-listener registry lives in netclient. Optional (folders are configured in sorted
# order, netclient after app); without it no guarded client exists in the build, so there is nothing to protect.
target_link_libraries(astrala_app PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_netclient>)
target_compile_definitions(astrala_app PRIVATE $<IF:$<TARGET_EXISTS:astrala_netclient>,ASTRALA_HAVE_NETCLIENT=1,ASTRALA_HAVE_NETCLIENT=0>)
# Item 30: the stream writer's framing checks (NDJSON one-line chunks) run in every build but Release. The default
# build type, RelWithDebInfo, defines NDEBUG, so a plain assert() would never fire.
target_compile_definitions(astrala_app PRIVATE ASTRALA_STREAM_CHECKS=$<IF:$<CONFIG:Release>,0,1>)

file(GLOB _app_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/app/*.cpp)
astrala_test(app SOURCES ${_app_tests})
target_compile_definitions(test_app PRIVATE ASTRALA_STREAM_CHECKS=$<IF:$<CONFIG:Release>,0,1>)
target_link_libraries(test_app PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_netclient>)   # item 35: real guarded clients
target_compile_definitions(test_app PRIVATE $<IF:$<TARGET_EXISTS:astrala_netclient>,ASTRALA_HAVE_NETCLIENT=1,ASTRALA_HAVE_NETCLIENT=0>)
target_include_directories(test_app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
get_filename_component(_app_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_app PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-core/${_app_build_name}")

# The log-redaction test needs the dataops package's Redactor when it is part of this configure (decided at the
# end of the configure: feat_* folders are added after this one).
function(astrala_app_tests_finish)
  if(TARGET astrala_feat_chats)
    target_link_libraries(test_app PRIVATE astrala_feat_chats)
    target_compile_definitions(test_app PRIVATE ASTRALA_HAVE_CHATS=1)
  else()
    target_compile_definitions(test_app PRIVATE ASTRALA_HAVE_CHATS=0)
  endif()
  if(TARGET astrala_feat_dataops)
    target_link_libraries(test_app PRIVATE astrala_feat_dataops)
    if(APPLE)   # feat_dataops links astrala_app again; Apple ld warns about the repeated static archive
      target_link_options(test_app PRIVATE "LINKER:-no_warn_duplicate_libraries")
    endif()
    target_compile_definitions(test_app PRIVATE ASTRALA_HAVE_DATAOPS=1)
  else()
    target_compile_definitions(test_app PRIVATE ASTRALA_HAVE_DATAOPS=0)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_app_tests_finish)

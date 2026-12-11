# astrala_db: SQLite access, schema registry and migrations (system libsqlite3 only).
set(_db_sources value.cpp identifier.cpp database.cpp schema.cpp vectors.cpp backup.cpp history.cpp)
set(_db_deps "")
# The Json bridge (to_json(Row), binding from Json, kv_get/kv_set with JSON) needs the base library's Json.
if(TARGET astrala_base)
  list(APPEND _db_sources json.cpp)
  set(_db_deps base)
endif()
# Windows: SQLite from the toolchain's prefix through CMake's FindSQLite3 (headers and import library); advapi32 for
# the owner-only DACL of new database and backup files.
set(_db_libs sqlite3)
if(ASTRALA_WINDOWS)
  find_package(SQLite3 REQUIRED)
  set(_db_libs SQLite::SQLite3 advapi32)
endif()
astrala_library(db SOURCES ${_db_sources} DEPS ${_db_deps} LIBS ${_db_libs})

set(_db_tests
  ${CMAKE_SOURCE_DIR}/tests/db/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/value_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/database_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/injection_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/schema_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/history_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/backup_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/concurrency_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/db/corrupt_test.cpp)
if(TARGET astrala_base)
  list(APPEND _db_tests ${CMAKE_SOURCE_DIR}/tests/db/json_test.cpp)
endif()
astrala_test(db SOURCES ${_db_tests})

# Helper program for the crash test (killed mid-transaction) and the Python interop script.
add_executable(db_tool ${CMAKE_SOURCE_DIR}/tests/db/db_tool.cpp)
target_link_libraries(db_tool PRIVATE astrala_db)

get_filename_component(_db_build_name ${CMAKE_BINARY_DIR} NAME)
set(_db_scratch ${CMAKE_SOURCE_DIR}/../.test-data/cpp-db/${_db_build_name})
target_compile_definitions(test_db PRIVATE
  ASTRALA_DB_TOOL="$<TARGET_FILE:db_tool>"
  ASTRALA_DB_FIXTURES="${CMAKE_SOURCE_DIR}/tests/db/fixtures"
  ASTRALA_DB_SCRATCH="${_db_scratch}")
add_dependencies(test_db db_tool)

# C++ <-> Python database interop against goldens the Python reference made once (tests/db/fixtures; no Python run).
if(NOT ASTRALA_WINDOWS)   # a zsh script
  add_test(NAME db_interop COMMAND /bin/zsh ${CMAKE_SOURCE_DIR}/tests/db/interop.zsh $<TARGET_FILE:db_tool> ${_db_scratch}/interop)
endif()

cmake_minimum_required(VERSION 3.5...3.29)

project(SqliteScannerExtension)

# The sqlite_scanner extension is written against DuckDB's stable C++ API only
# (tools/cpp/duckdb_cpp.hpp): it includes nothing of the engine. It is built
# twice from the same sources: sqlite_scanner_extension, a static archive linked
# into the DuckDB binaries, and sqlite_scanner_loadable_extension
# (sqlite_scanner.duckdb_extension), which routes every engine call through the
# extension vtable.

set_extension_version_sources(sqlite_scanner)

set(SQLITE_SCANNER_INCLUDE_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/src/include ${CMAKE_CURRENT_LIST_DIR}/src/sqlite
    ${DUCKDB_MODULE_BASE_DIR}/tools/cpp)

add_library(sqlite_scanner_sqlite3 OBJECT src/sqlite/sqlite3.c)
target_compile_definitions(
  sqlite_scanner_sqlite3
  PRIVATE SQLITE_ENABLE_FTS5 SQLITE_ENABLE_FTS4 SQLITE_ENABLE_FTS3_PARENTHESIS
          SQLITE_ENABLE_RTREE HAVE_USLEEP)
set_target_properties(sqlite_scanner_sqlite3
                      PROPERTIES POSITION_INDEPENDENT_CODE ON)
disable_target_warnings(sqlite_scanner_sqlite3)

set(SQLITE_SCANNER_EXTENSION_FILES
    src/sqlite_catalog.cpp src/sqlite_db.cpp src/sqlite_extension.cpp
    src/sqlite_functions.cpp src/sqlite_scan.cpp src/sqlite_vfs.cpp src/sqlite_pushdown.cpp
    $<TARGET_OBJECTS:sqlite_scanner_sqlite3>)

build_static_extension_capi_unstable(sqlite_scanner ""
                                     ${SQLITE_SCANNER_EXTENSION_FILES})
target_include_directories(sqlite_scanner_extension
                           PRIVATE ${SQLITE_SCANNER_INCLUDE_DIRS})
target_link_libraries(sqlite_scanner_extension duckdb_cpp_api)

if(EMSCRIPTEN OR WASM_LOADABLE_EXTENSIONS)
  # The wasm side module is linked from the loadable target's own objects, so it
  # compiles the C++ API itself instead of linking its archive
  build_loadable_extension_capi_unstable(
    sqlite_scanner "" ${SQLITE_SCANNER_EXTENSION_FILES}
    ${DUCKDB_MODULE_BASE_DIR}/tools/cpp/duckdb_cpp.cpp)
else()
  build_loadable_extension_capi_unstable(sqlite_scanner ""
                                         ${SQLITE_SCANNER_EXTENSION_FILES})
  target_link_libraries(sqlite_scanner_loadable_extension
                        duckdb_cpp_api_loadable)
endif()
target_compile_definitions(sqlite_scanner_loadable_extension
                           PRIVATE DUCKDB_CPP_API_LOADABLE)
target_include_directories(sqlite_scanner_loadable_extension
                           PRIVATE ${SQLITE_SCANNER_INCLUDE_DIRS})

install(
  TARGETS sqlite_scanner_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

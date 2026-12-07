//===----------------------------------------------------------------------===//
//                         DuckDB
//
// sqlite_functions.hpp
//
// The table functions of the extension: sqlite_scan, sqlite_query and
// sqlite_attach.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"

namespace sqlite_scanner {

void RegisterSQLiteFunctions(duckdb::cxx::Extension &extension, duckdb::cxx::Factory &factory);

} // namespace sqlite_scanner

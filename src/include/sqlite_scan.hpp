//===----------------------------------------------------------------------===//
//                         DuckDB
//
// sqlite_scan.hpp
//
// The scan that reads SQLite tables and query results into DuckDB vectors:
// the tables of attached databases, sqlite_scan and sqlite_query.
//===----------------------------------------------------------------------===//

#pragma once

#include "sqlite_db.hpp"

#include <optional>

namespace sqlite_scanner {

using duckdb::cxx::Factory;
using duckdb::cxx::LogicalType;
using duckdb::cxx::TableFunction;

//! A parameter of sqlite_query
struct SQLiteParameter {
	int type = SQLITE_NULL;
	int64_t integer = 0;
	double real = 0;
	std::string text;
};

struct SQLiteScanBindData {
	enum class Mode : uint8_t {
		//! read the columns of a table, with projection and filter pushdown
		TABLE,
		//! sqlite_query without column_types: every column as VARCHAR
		QUERY_VARCHAR,
		//! sqlite_query with column_types
		QUERY_TYPED,
		//! sqlite_query of a statement without a result: the number of changed rows
		COMMAND,
	};
	Mode mode = Mode::TABLE;
	//! The attached database the scan runs in; empty for sqlite_scan, which opens the file itself
	std::string database_name;
	//! The file sqlite_scan reads
	std::string file_name;

	//! TABLE
	std::string table_name;
	std::vector<std::string> names;
	std::vector<SQLiteColumnKind> kinds;
	std::vector<bool> utf8_text_affinity;
	std::string rowid_name;
	bool all_varchar = false;
	//! The row id range of a parallel sqlite_scan, nothing if it scans the table at once
	std::optional<SQLiteRowIdRange> row_id_range;
	//! The WHERE conditions of the pushed down filters
	std::vector<std::string> conditions;

	//! QUERY_* and COMMAND
	std::string sql;
	std::vector<SQLiteParameter> params;
	std::vector<LogicalType> types;
	bool modifies_database = false;
	//! Statements executed in the transaction before the query
	std::vector<std::string> preliminary_queries;
	//! Whether the cached catalog entries of the transaction are dropped after the statement ran (e.g. after DDL)
	bool clear_catalog_cache = false;
};

//! The table function of the tables of attached databases and of sqlite_scan (bound by the caller)
TableFunction CreateSQLiteScanFunction(Factory &factory);
//! The callbacks shared with the table functions of the extension
void SQLiteScanInitGlobal(TableFunction::InitGlobalInput &input);
void SQLiteScanInitLocal(TableFunction::InitLocalInput &input);
void SQLiteScanExec(TableFunction::ExecInput &input);
void SQLiteScanPartitionData(TableFunction::PartitionDataInput &input);
void SQLiteScanToString(TableFunction::ToStringInput &input);

//! Reads a value of a column of a SQLite table into a vector, checking its storage class unless check_types is false
void ReadColumnValue(Factory &factory, sqlite3_stmt *stmt, int col, SQLiteColumnKind kind, bool check_types,
                     duckdb::cxx::Vector &vec, idx_t row);

//! Reads the declared type of a column: whether all columns are read as VARCHAR (sqlite_all_varchar)
bool AllVarcharSetting(duckdb::cxx::Context &context);
//! Reads a boolean setting of the extension, false if it is not set
bool BooleanSetting(duckdb::cxx::Context &context, const char *name);

} // namespace sqlite_scanner

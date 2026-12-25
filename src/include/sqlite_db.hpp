//===----------------------------------------------------------------------===//
//                         DuckDB
//
// sqlite_db.hpp
//
// A thin wrapper over a sqlite3 connection and its statements. It uses no
// DuckDB code: errors are thrown as duckdb::cxx::Exception.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"
#include "sqlite3.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sqlite_scanner {

using duckdb::cxx::idx_t;

//! The error codes of the C API (DUCKDB_V2_ERROR), which decide the kind of error DuckDB reports
enum class ErrorCode : int {
	IO = 1004,
	INVALID_INPUT = 2001,
	CONNECTION = 3003,
	CONVERSION = 4001,
	MISMATCH_TYPE = 4004,
	PARSER = 5001,
	BINDER = 5003,
	NOT_IMPLEMENTED = 5009,
	CATALOG = 6001,
	TRANSACTION = 6002,
	PERMISSION = 7003,
	INTERNAL = 8001,
};

[[noreturn]] void ThrowError(ErrorCode code, const std::string &message);

struct SQLiteOpenOptions {
	bool read_only = false;
	//! busy time-out in ms
	idx_t busy_timeout = 5000;
	//! PRAGMA journal_mode, validated against the SQLite keyword list
	std::string journal_mode;
	//! PRAGMA synchronous, validated against the SQLite keyword list
	std::string synchronous;
	//! keep one handle open for the lifetime of an attached on-disk database (sqlite_keep_database_open)
	bool keep_database_open = false;

	static std::string ParseJournalMode(const std::string &value);
	static std::string ParseSynchronous(const std::string &value);
};

//! How the values of a column are read from SQLite
enum class SQLiteColumnKind : uint8_t { BIGINT, DOUBLE, VARCHAR, BLOB, DATE, TIMESTAMP, TIME };

struct SQLiteColumnInfo {
	std::string name;
	SQLiteColumnKind kind = SQLiteColumnKind::VARCHAR;
	bool not_null = false;
	//! The default as SQLite stores it, empty if there is none
	std::string sqlite_default;
	//! The position of the column in the primary key (1-based), 0 if it is not part of it
	int primary_key = 0;
	//! Whether the column is declared INTEGER: as the only column of the primary key, it is the row id
	bool integer_primary_key = false;
	//! Whether the column has TEXT affinity in a UTF-8 database: SQLite compares its strings like DuckDB does
	bool utf8_text_affinity = false;
};

struct SQLiteTableInfo {
	std::string name;
	std::vector<SQLiteColumnInfo> columns;
	//! The name that addresses the row id: the first of rowid, _rowid_ and oid that no column hides, empty if none
	std::string rowid_name;
};

struct SQLiteRowIdRange {
	int64_t min_rowid = 0;
	int64_t max_rowid = 0;
};

class SQLiteStatement {
public:
	SQLiteStatement() = default;
	SQLiteStatement(sqlite3 *db, sqlite3_stmt *stmt) : db(db), stmt(stmt) {
	}
	~SQLiteStatement();
	SQLiteStatement(const SQLiteStatement &) = delete;
	SQLiteStatement &operator=(const SQLiteStatement &) = delete;
	SQLiteStatement(SQLiteStatement &&other) noexcept;
	SQLiteStatement &operator=(SQLiteStatement &&other) noexcept;

	sqlite3 *db = nullptr;
	sqlite3_stmt *stmt = nullptr;

public:
	//! Steps the statement, returns whether it produced a row
	bool Step();
	void Reset();
	void Close();
	bool IsOpen() const {
		return stmt != nullptr;
	}
	idx_t GetColumnCount();
	std::string GetName(idx_t col);
	int GetType(idx_t col);
	std::string GetText(idx_t col);
	int64_t GetInt64(idx_t col);

	void BindNull(idx_t col);
	void BindInt64(idx_t col, int64_t value);
	void BindDouble(idx_t col, double value);
	void BindText(idx_t col, std::string_view value);
	void BindBlob(idx_t col, std::string_view value);
	//! Binds a DuckDB value: BIGINT, DOUBLE, VARCHAR, BLOB or NULL
	void BindValue(idx_t col, const duckdb::cxx::Value &value);
};

class SQLiteDB {
public:
	SQLiteDB() = default;
	~SQLiteDB();
	SQLiteDB(const SQLiteDB &) = delete;
	SQLiteDB &operator=(const SQLiteDB &) = delete;
	SQLiteDB(SQLiteDB &&other) noexcept;
	SQLiteDB &operator=(SQLiteDB &&other) noexcept;

	sqlite3 *db = nullptr;

public:
	//! Opens a local SQLite database. A shared connection can be used from several threads at once.
	static SQLiteDB Open(const std::string &path, const SQLiteOpenOptions &options, bool is_shared);
	//! Opens a remote SQLite database (e.g. over https:// or s3://) read-only, through DuckDB's file system. A
	//! database opened through the file system of a context can be used for as long as the connection of the context.
	static SQLiteDB OpenRemote(const std::string &path, const duckdb::cxx::FileSystem &fs, bool is_shared);
	//! Opens the database through `fs` when it is remote, and as a local file otherwise
	static SQLiteDB Open(const std::string &path, const SQLiteOpenOptions &options, bool is_shared,
	                     const duckdb::cxx::FileSystem &fs);

	bool IsOpen() const {
		return db != nullptr;
	}
	void Close();

	bool TryPrepare(const std::string &query, SQLiteStatement &result);
	SQLiteStatement Prepare(const std::string &query);
	//! Runs one or more statements, returns the number of changed rows of the last one
	int64_t Execute(const std::string &query);
	//! The message of the last error of the connection
	std::string GetErrorMessage();
	int64_t Changes();

	//! The names of the entries of a type ("table", "view" or "index") in sqlite_master
	std::vector<std::string> GetEntries(const std::string &entry_type);
	//! The type ("table", "view" or "index") and the stored name of the entry of the given name, matched
	//! case-insensitively; false if there is none
	bool GetEntry(const std::string &name, std::string &type, std::string &stored_name);
	bool IsUTF8();
	SQLiteTableInfo GetTableInfo(const std::string &table_name, bool utf8, bool all_varchar);
	std::string GetViewSQL(const std::string &view_name);
	//! The CREATE INDEX statement and the table of an index; the statement is empty for automatic indexes
	void GetIndexInfo(const std::string &index_name, std::string &sql, std::string &table_name);
	//! The min and max row id of a table, false if the row ids are unsuitable for a parallel scan
	bool GetRowIdRange(const std::string &table_name, const std::string &rowid_name, SQLiteRowIdRange &range);
	bool ColumnExists(const std::string &table_name, const std::string &column_name);
	int64_t RunPragma(const std::string &pragma_name);

	static void SetPrintQueries(bool print);
	static bool PrintQueries();
};

namespace utils {
std::string Lower(std::string text);
bool CIEquals(std::string_view a, std::string_view b);
bool Contains(const std::string &haystack, const char *needle);
std::string Replace(const std::string &text, const std::string &from, const std::string &to);
//! Escapes single quotes for a SQL string literal
std::string SanitizeString(const std::string &text);
//! Escapes double quotes for a quoted identifier
std::string SanitizeIdentifier(const std::string &text);
//! A name as an identifier SQLite accepts, quoted where DuckDB or SQLite need it to be
std::string WriteOptionallyQuoted(const std::string &name);
//! A name as a quoted identifier
std::string Quote(const std::string &name);
//! A string as a SQL string literal
std::string Literal(const std::string &text);
//! How a column of a declared type (lower case) is read
SQLiteColumnKind TypeToKind(const std::string &sqlite_type);
bool HasTextAffinity(const std::string &sqlite_type);
const char *KindToTypeName(SQLiteColumnKind kind);
//! The type DuckDB writes values of a type to SQLite in: BIGINT, DOUBLE, BLOB or VARCHAR
std::string ToSQLiteTypeName(const duckdb::cxx::LogicalType &type);
std::string StorageClassName(int sqlite_type);
} // namespace utils

} // namespace sqlite_scanner

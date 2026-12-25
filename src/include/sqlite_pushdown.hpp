//===----------------------------------------------------------------------===//
//                         DuckDB
//
// sqlite_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"

#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace sqlite_scanner {

class SQLiteTransaction;

//! A parsed JSON value
struct JSONValue {
	enum class Kind : uint8_t { NUL, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

	Kind kind = Kind::NUL;
	bool boolean = false;
	//! The text of a string, or of a number as written
	std::string text;
	std::vector<JSONValue> items;
	std::vector<std::pair<std::string, JSONValue>> members;

	//! The member of an object, null when there is none
	const JSONValue *Get(std::string_view key) const;
	//! The text of a string member, empty when there is none
	std::string GetString(std::string_view key) const;
	//! The items of an array member, empty when there is none
	const std::vector<JSONValue> &GetItems(std::string_view key) const;

	static JSONValue Parse(std::string_view json);
};

//! A query or a modification DuckDB offered for pushdown, in SQLite's dialect
struct PushdownTranslation {
	std::string sql;
	//! Whether it is an INSERT, UPDATE or DELETE
	bool modifies = false;
	//! The names and DuckDB types of the columns of a modification's RETURNING clause, empty without one
	std::vector<std::string> returning_names;
	std::vector<std::string> returning_types;
};

//! Translates a query or a modification DuckDB offers for pushdown (as the JSON of its query node) to SQLite's
//! dialect. Returns false, with the reason, when it uses something that cannot be translated faithfully.
bool TranslatePushdownQuery(duckdb::cxx::Context &context, SQLiteTransaction &transaction, std::string_view json,
                            PushdownTranslation &result, std::string &reason);

//! Registers the functions the translated queries call on a connection
void RegisterPushdownFunctions(sqlite3 *db);

} // namespace sqlite_scanner

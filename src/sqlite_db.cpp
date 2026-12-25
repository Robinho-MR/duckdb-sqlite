#include "sqlite_db.hpp"
#include "sqlite_pushdown.hpp"
#include "sqlite_vfs.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <limits>

namespace sqlite_scanner {

namespace {
std::atomic<bool> print_queries {false};

void PrintQuery(const std::string &query) {
	if (print_queries.load(std::memory_order_relaxed)) {
		fprintf(stdout, "%s\n", query.c_str());
		fflush(stdout);
	}
}

void Check(int rc, sqlite3 *db) {
	if (rc != SQLITE_OK) {
		ThrowError(ErrorCode::IO, sqlite3_errmsg(db));
	}
}

std::string ParseKeyword(const std::string &option, const std::string &value,
                         const std::vector<std::string> &accepted) {
	auto begin = value.find_first_not_of(" \t\n\r");
	auto end = value.find_last_not_of(" \t\n\r");
	std::string trimmed = begin == std::string::npos ? std::string() : value.substr(begin, end - begin + 1);
	std::string upper = trimmed;
	std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return std::toupper(c); });
	for (auto &candidate : accepted) {
		if (upper == candidate) {
			return candidate;
		}
	}
	// SQLite also accepts the numeric spellings of PRAGMA synchronous (0..3)
	if (option == "synchronous" && upper.size() == 1 && upper[0] >= '0' && upper[0] <= '3') {
		return accepted[upper[0] - '0'];
	}
	std::string joined;
	for (auto &candidate : accepted) {
		joined += (joined.empty() ? "" : ", ") + candidate;
	}
	ThrowError(ErrorCode::BINDER,
	           "Invalid value \"" + value + "\" for SQLite option " + option + ": expected one of " + joined);
}

bool FindRowIdName(const std::vector<std::string> &column_names, std::string &rowid_name) {
	for (auto candidate : {"rowid", "_rowid_", "oid"}) {
		bool hidden = false;
		for (auto &column_name : column_names) {
			if (utils::CIEquals(column_name, candidate)) {
				hidden = true;
				break;
			}
		}
		if (!hidden) {
			rowid_name = candidate;
			return true;
		}
	}
	return false;
}
} // namespace

void ThrowError(ErrorCode code, const std::string &message) {
	throw duckdb::cxx::Exception(static_cast<int>(code), message, message);
}

std::string SQLiteOpenOptions::ParseJournalMode(const std::string &value) {
	return ParseKeyword("journal_mode", value, {"DELETE", "TRUNCATE", "PERSIST", "MEMORY", "WAL", "OFF"});
}

std::string SQLiteOpenOptions::ParseSynchronous(const std::string &value) {
	// the index is the numeric PRAGMA value
	return ParseKeyword("synchronous", value, {"OFF", "NORMAL", "FULL", "EXTRA"});
}

//===--------------------------------------------------------------------===//
// SQLiteStatement
//===--------------------------------------------------------------------===//
SQLiteStatement::~SQLiteStatement() {
	Close();
}

SQLiteStatement::SQLiteStatement(SQLiteStatement &&other) noexcept {
	std::swap(db, other.db);
	std::swap(stmt, other.stmt);
}

SQLiteStatement &SQLiteStatement::operator=(SQLiteStatement &&other) noexcept {
	std::swap(db, other.db);
	std::swap(stmt, other.stmt);
	return *this;
}

void SQLiteStatement::Close() {
	if (!stmt) {
		return;
	}
	sqlite3_finalize(stmt);
	stmt = nullptr;
	db = nullptr;
}

bool SQLiteStatement::Step() {
	if (!stmt) {
		ThrowError(ErrorCode::INTERNAL, "SQLiteStatement::Step called on a closed statement");
	}
	auto rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) {
		return true;
	}
	if (rc == SQLITE_DONE) {
		return false;
	}
	ThrowError(ErrorCode::IO, sqlite3_errmsg(db));
}

void SQLiteStatement::Reset() {
	Check(sqlite3_reset(stmt), db);
}

idx_t SQLiteStatement::GetColumnCount() {
	return static_cast<idx_t>(sqlite3_column_count(stmt));
}

std::string SQLiteStatement::GetName(idx_t col) {
	auto name = sqlite3_column_name(stmt, static_cast<int>(col));
	return name ? std::string(name) : std::string();
}

int SQLiteStatement::GetType(idx_t col) {
	return sqlite3_column_type(stmt, static_cast<int>(col));
}

std::string SQLiteStatement::GetText(idx_t col) {
	auto ptr = sqlite3_column_text(stmt, static_cast<int>(col));
	if (!ptr) {
		return std::string();
	}
	return std::string(reinterpret_cast<const char *>(ptr),
	                   static_cast<size_t>(sqlite3_column_bytes(stmt, static_cast<int>(col))));
}

int64_t SQLiteStatement::GetInt64(idx_t col) {
	return sqlite3_column_int64(stmt, static_cast<int>(col));
}

void SQLiteStatement::BindNull(idx_t col) {
	Check(sqlite3_bind_null(stmt, static_cast<int>(col + 1)), db);
}

void SQLiteStatement::BindInt64(idx_t col, int64_t value) {
	Check(sqlite3_bind_int64(stmt, static_cast<int>(col + 1), value), db);
}

void SQLiteStatement::BindDouble(idx_t col, double value) {
	Check(sqlite3_bind_double(stmt, static_cast<int>(col + 1), value), db);
}

void SQLiteStatement::BindText(idx_t col, std::string_view value) {
	Check(
	    sqlite3_bind_text64(stmt, static_cast<int>(col + 1), value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8),
	    db);
}

void SQLiteStatement::BindBlob(idx_t col, std::string_view value) {
	Check(sqlite3_bind_blob64(stmt, static_cast<int>(col + 1), value.data(), value.size(), SQLITE_TRANSIENT), db);
}

void SQLiteStatement::BindValue(idx_t col, const duckdb::cxx::Value &value) {
	using duckdb::cxx::LogicalTypeId;
	if (value.IsNull()) {
		BindNull(col);
		return;
	}
	auto type = value.GetLogicalType();
	switch (type.GetTypeId()) {
	case LogicalTypeId::BIGINT:
		BindInt64(col, value.Get<int64_t>());
		break;
	case LogicalTypeId::DOUBLE:
		BindDouble(col, value.Get<double>());
		break;
	case LogicalTypeId::BLOB:
		BindBlob(col, value.Get<duckdb::cxx::blob_t>().view());
		break;
	case LogicalTypeId::VARCHAR:
		BindText(col, value.Get<duckdb::cxx::varchar_t>().view());
		break;
	default:
		ThrowError(ErrorCode::BINDER,
		           "Unsupported parameter type \"" + type.ToText() + "\", index: " + std::to_string(col));
	}
}

//===--------------------------------------------------------------------===//
// SQLiteDB
//===--------------------------------------------------------------------===//
SQLiteDB::~SQLiteDB() {
	Close();
}

SQLiteDB::SQLiteDB(SQLiteDB &&other) noexcept {
	std::swap(db, other.db);
}

SQLiteDB &SQLiteDB::operator=(SQLiteDB &&other) noexcept {
	std::swap(db, other.db);
	return *this;
}

void SQLiteDB::Close() {
	if (!db) {
		return;
	}
	sqlite3_close_v2(db);
	db = nullptr;
}

SQLiteDB SQLiteDB::Open(const std::string &path, const SQLiteOpenOptions &options, bool is_shared) {
	SQLiteDB result;
	int flags = SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_EXRESCODE;
	if (options.read_only) {
		flags |= SQLITE_OPEN_READONLY;
	} else {
		flags |= SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
	}
	if (!is_shared) {
		flags |= SQLITE_OPEN_NOMUTEX;
	}
	auto rc = sqlite3_open_v2(path.c_str(), &result.db, flags, nullptr);
	if (rc != SQLITE_OK) {
		ThrowError(ErrorCode::IO, "Unable to open database \"" + path + "\": " + std::string(sqlite3_errstr(rc)));
	}
	if (options.busy_timeout > 0) {
		if (options.busy_timeout > static_cast<idx_t>(std::numeric_limits<int>::max())) {
			ThrowError(ErrorCode::INVALID_INPUT, "busy_timeout out of range - must be within valid range for type int");
		}
		if (sqlite3_busy_timeout(result.db, static_cast<int>(options.busy_timeout)) != SQLITE_OK) {
			ThrowError(ErrorCode::IO, "Failed to set busy timeout");
		}
	}
	// both were validated against SQLite's keyword lists, so they are spliced in as bare keywords
	if (!options.journal_mode.empty()) {
		result.Execute("PRAGMA journal_mode=" + options.journal_mode);
	}
	if (!options.synchronous.empty()) {
		result.Execute("PRAGMA synchronous=" + options.synchronous);
	}
	RegisterPushdownFunctions(result.db);
	return result;
}

SQLiteDB SQLiteDB::OpenRemote(const std::string &path, const duckdb::cxx::FileSystem &fs, bool is_shared) {
	SQLiteDB result;
	int flags = SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_EXRESCODE | SQLITE_OPEN_READONLY;
	if (!is_shared) {
		flags |= SQLITE_OPEN_NOMUTEX;
	}
	auto rc = SQLiteRemoteVFS::Open(fs, path, flags, &result.db);
	if (rc != SQLITE_OK) {
		auto detail = SQLiteRemoteVFS::LastError();
		ThrowError(rc == SQLITE_PERM ? ErrorCode::PERMISSION : ErrorCode::IO,
		           "Unable to open database \"" + path + "\": " + std::string(sqlite3_errstr(rc)) +
		               (detail.empty() ? "" : ": " + detail));
	}
	// the temporary B-trees of sorts and materializations stay in memory: the VFS has no files to spill to
	result.Execute("PRAGMA temp_store=MEMORY");
	RegisterPushdownFunctions(result.db);
	return result;
}

SQLiteDB SQLiteDB::Open(const std::string &path, const SQLiteOpenOptions &options, bool is_shared,
                        const duckdb::cxx::FileSystem &fs) {
	if (fs.IsRemote(path)) {
		return OpenRemote(path, fs, is_shared);
	}
	return Open(path, options, is_shared);
}

bool SQLiteDB::TryPrepare(const std::string &query, SQLiteStatement &stmt) {
	stmt.Close();
	stmt.db = db;
	PrintQuery(query);
	return sqlite3_prepare_v2(db, query.c_str(), -1, &stmt.stmt, nullptr) == SQLITE_OK;
}

SQLiteStatement SQLiteDB::Prepare(const std::string &query) {
	SQLiteStatement stmt;
	if (!TryPrepare(query, stmt)) {
		// the query can contain the values of pushed down filters: sqlite_debug_show_queries shows it
		ThrowError(ErrorCode::IO, "Failed to prepare query: " + std::string(sqlite3_errmsg(db)));
	}
	return stmt;
}

int64_t SQLiteDB::Execute(const std::string &query) {
	PrintQuery(query);
	if (sqlite3_exec(db, query.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
		ThrowError(ErrorCode::IO, "Failed to execute query: " + std::string(sqlite3_errmsg(db)));
	}
	return Changes();
}

std::string SQLiteDB::GetErrorMessage() {
	return sqlite3_errmsg(db);
}

int64_t SQLiteDB::Changes() {
	return static_cast<int64_t>(sqlite3_changes64(db));
}

std::vector<std::string> SQLiteDB::GetEntries(const std::string &entry_type) {
	std::vector<std::string> result;
	auto stmt = Prepare("SELECT name FROM sqlite_master WHERE length(sql) > 0 AND type=" + utils::Literal(entry_type));
	while (stmt.Step()) {
		result.push_back(stmt.GetText(0));
	}
	return result;
}

bool SQLiteDB::GetEntry(const std::string &name, std::string &type, std::string &stored_name) {
	auto stmt = Prepare("SELECT type, name FROM sqlite_master WHERE lower(name)=lower(" + utils::Literal(name) +
	                    ") AND type IN ('table', 'view', 'index')");
	if (!stmt.Step()) {
		return false;
	}
	type = stmt.GetText(0);
	stored_name = stmt.GetText(1);
	return true;
}

bool SQLiteDB::IsUTF8() {
	auto stmt = Prepare("PRAGMA encoding");
	return stmt.Step() && stmt.GetText(0) == "UTF-8";
}

SQLiteTableInfo SQLiteDB::GetTableInfo(const std::string &table_name, bool utf8, bool all_varchar) {
	SQLiteTableInfo result;
	result.name = table_name;
	std::vector<std::string> all_column_names;
	// table_xinfo also lists the hidden (e.g. generated) columns: they are not read, but they hide row id names
	auto stmt = Prepare("PRAGMA table_xinfo(" + utils::Literal(table_name) + ")");
	while (stmt.Step()) {
		// cid, name, type, notnull, dflt_value, pk, hidden
		auto column_name = stmt.GetText(1);
		all_column_names.push_back(column_name);
		if (stmt.GetInt64(6) != 0) {
			continue;
		}
		SQLiteColumnInfo column;
		column.name = std::move(column_name);
		auto sqlite_type = utils::Lower(stmt.GetText(2));
		auto begin = sqlite_type.find_first_not_of(" \t\n\r");
		auto end = sqlite_type.find_last_not_of(" \t\n\r");
		sqlite_type = begin == std::string::npos ? std::string() : sqlite_type.substr(begin, end - begin + 1);
		column.kind = all_varchar ? SQLiteColumnKind::VARCHAR : utils::TypeToKind(sqlite_type);
		column.utf8_text_affinity = utf8 && utils::HasTextAffinity(sqlite_type);
		column.not_null = stmt.GetInt64(3) != 0;
		if (stmt.GetType(4) != SQLITE_NULL) {
			column.sqlite_default = stmt.GetText(4);
		}
		column.primary_key = static_cast<int>(stmt.GetInt64(5));
		column.integer_primary_key = column.primary_key > 0 && sqlite_type == "integer";
		result.columns.push_back(std::move(column));
	}
	if (result.columns.empty()) {
		ThrowError(ErrorCode::CATALOG, "SQLite table \"" + table_name + "\" not found or has no columns");
	}
	FindRowIdName(all_column_names, result.rowid_name);
	return result;
}

std::string SQLiteDB::GetViewSQL(const std::string &view_name) {
	auto stmt = Prepare("SELECT sql FROM sqlite_master WHERE type='view' AND lower(name)=lower(" +
	                    utils::Literal(view_name) + ")");
	if (!stmt.Step()) {
		ThrowError(ErrorCode::CATALOG, "SQLite view \"" + view_name + "\" not found");
	}
	return stmt.GetText(0);
}

void SQLiteDB::GetIndexInfo(const std::string &index_name, std::string &sql, std::string &table_name) {
	auto stmt = Prepare("SELECT tbl_name, sql FROM sqlite_master WHERE type='index' AND lower(name)=lower(" +
	                    utils::Literal(index_name) + ")");
	if (!stmt.Step()) {
		ThrowError(ErrorCode::CATALOG, "SQLite index \"" + index_name + "\" not found");
	}
	table_name = stmt.GetText(0);
	sql = stmt.GetType(1) == SQLITE_NULL ? std::string() : stmt.GetText(1);
}

bool SQLiteDB::GetRowIdRange(const std::string &table_name, const std::string &rowid_name, SQLiteRowIdRange &range) {
	if (rowid_name.empty()) {
		return false;
	}
	auto table = utils::Quote(table_name);
	SQLiteStatement stmt;
	if (!TryPrepare("SELECT (SELECT MIN(" + rowid_name + ") FROM " + table + "), (SELECT MAX(" + rowid_name +
	                    ") FROM " + table + ")",
	                stmt)) {
		return false;
	}
	if (!stmt.Step()) {
		return false;
	}
	auto min_val = stmt.GetInt64(0);
	auto max_val = stmt.GetInt64(1);
	if (min_val < 0 || max_val <= min_val) {
		return false;
	}
	constexpr int64_t MAX_ROWS = 20000000000000;
	if (max_val - min_val >= MAX_ROWS) {
		// too sparse for the slices to be of a useful size
		return false;
	}
	range.min_rowid = min_val;
	range.max_rowid = max_val;
	return true;
}

bool SQLiteDB::ColumnExists(const std::string &table_name, const std::string &column_name) {
	auto stmt = Prepare("PRAGMA table_info(" + utils::Literal(table_name) + ")");
	while (stmt.Step()) {
		if (stmt.GetText(1) == column_name) {
			return true;
		}
	}
	return false;
}

int64_t SQLiteDB::RunPragma(const std::string &pragma_name) {
	auto stmt = Prepare("PRAGMA " + pragma_name);
	if (!stmt.Step()) {
		ThrowError(ErrorCode::INTERNAL, "No result returned from pragma " + pragma_name);
	}
	return stmt.GetInt64(0);
}

void SQLiteDB::SetPrintQueries(bool print) {
	print_queries.store(print, std::memory_order_relaxed);
}

bool SQLiteDB::PrintQueries() {
	return print_queries.load(std::memory_order_relaxed);
}

//===--------------------------------------------------------------------===//
// Utilities
//===--------------------------------------------------------------------===//
namespace utils {

std::string Lower(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
	return text;
}

bool CIEquals(std::string_view a, std::string_view b) {
	if (a.size() != b.size()) {
		return false;
	}
	for (size_t i = 0; i < a.size(); i++) {
		if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
			return false;
		}
	}
	return true;
}

bool Contains(const std::string &haystack, const char *needle) {
	return haystack.find(needle) != std::string::npos;
}

std::string Replace(const std::string &text, const std::string &from, const std::string &to) {
	std::string result;
	size_t position = 0;
	while (true) {
		auto next = text.find(from, position);
		if (next == std::string::npos) {
			result += text.substr(position);
			return result;
		}
		result += text.substr(position, next - position);
		result += to;
		position = next + from.size();
	}
}

std::string SanitizeString(const std::string &text) {
	return Replace(text, "'", "''");
}

std::string SanitizeIdentifier(const std::string &text) {
	return Replace(text, "\"", "\"\"");
}

std::string Quote(const std::string &name) {
	return "\"" + SanitizeIdentifier(name) + "\"";
}

std::string Literal(const std::string &text) {
	return "'" + SanitizeString(text) + "'";
}

std::string WriteOptionallyQuoted(const std::string &name) {
	// SQLite has keywords that DuckDB does not, such as autoincrement
	auto rendered = duckdb::cxx::RenderQuotedIdentifier(name);
	if (rendered != name || sqlite3_keyword_check(name.c_str(), static_cast<int>(name.size()))) {
		return Quote(name);
	}
	return name;
}

//! Whether the (lower case) declared type is TIME or TIME(p)
static bool IsTimeType(const std::string &sqlite_type) {
	if (sqlite_type.compare(0, 4, "time") != 0) {
		return false;
	}
	auto precision = sqlite_type.substr(4);
	auto begin = precision.find_first_not_of(" \t\n\r");
	if (begin == std::string::npos) {
		return true;
	}
	precision = precision.substr(begin, precision.find_last_not_of(" \t\n\r") - begin + 1);
	return precision.front() == '(' && precision.back() == ')';
}

SQLiteColumnKind TypeToKind(const std::string &sqlite_type) {
	// https://www.sqlite.org/datatype3.html#determination_of_column_affinity
	if (Contains(sqlite_type, "int") || Contains(sqlite_type, "bool")) {
		return SQLiteColumnKind::BIGINT;
	}
	if (Contains(sqlite_type, "char") || Contains(sqlite_type, "clob") || Contains(sqlite_type, "text")) {
		return SQLiteColumnKind::VARCHAR;
	}
	if (Contains(sqlite_type, "blob") || sqlite_type.empty()) {
		return SQLiteColumnKind::BLOB;
	}
	if (Contains(sqlite_type, "real") || Contains(sqlite_type, "floa") || Contains(sqlite_type, "doub")) {
		return SQLiteColumnKind::DOUBLE;
	}
	// NUMERIC affinity can hold every storage class: a few extra rules keep the common types typed
	if (sqlite_type == "date") {
		return SQLiteColumnKind::DATE;
	}
	if (IsTimeType(sqlite_type)) {
		return SQLiteColumnKind::TIME;
	}
	if (Contains(sqlite_type, "time")) {
		return SQLiteColumnKind::TIMESTAMP;
	}
	if (Contains(sqlite_type, "dec") || Contains(sqlite_type, "num")) {
		return SQLiteColumnKind::DOUBLE;
	}
	return SQLiteColumnKind::VARCHAR;
}

bool HasTextAffinity(const std::string &sqlite_type) {
	// the INT rule is applied before the TEXT rule
	if (Contains(sqlite_type, "int")) {
		return false;
	}
	return Contains(sqlite_type, "char") || Contains(sqlite_type, "clob") || Contains(sqlite_type, "text");
}

const char *KindToTypeName(SQLiteColumnKind kind) {
	switch (kind) {
	case SQLiteColumnKind::BIGINT:
		return "BIGINT";
	case SQLiteColumnKind::DOUBLE:
		return "DOUBLE";
	case SQLiteColumnKind::BLOB:
		return "BLOB";
	case SQLiteColumnKind::DATE:
		return "DATE";
	case SQLiteColumnKind::TIMESTAMP:
		return "TIMESTAMP";
	case SQLiteColumnKind::TIME:
		return "TIME";
	default:
		return "VARCHAR";
	}
}

std::string ToSQLiteTypeName(const duckdb::cxx::LogicalType &type) {
	using duckdb::cxx::LogicalTypeId;
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return "BIGINT";
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return "DOUBLE";
	case LogicalTypeId::BLOB:
		return "BLOB";
	default:
		return "VARCHAR";
	}
}

std::string StorageClassName(int sqlite_type) {
	switch (sqlite_type) {
	case SQLITE_INTEGER:
		return "integer";
	case SQLITE_TEXT:
		return "text";
	case SQLITE_BLOB:
		return "blob";
	case SQLITE_FLOAT:
		return "float";
	default:
		return "unknown";
	}
}

} // namespace utils

} // namespace sqlite_scanner

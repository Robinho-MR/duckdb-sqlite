#include "sqlite_scan.hpp"

#include "sqlite_catalog.hpp"

#include <cmath>
#include <limits>

namespace sqlite_scanner {

using duckdb::cxx::Context;
using duckdb::cxx::DataChunk;
using duckdb::cxx::Expression;
using duckdb::cxx::ExpressionType;
using duckdb::cxx::LogicalTypeId;
using duckdb::cxx::Value;
using duckdb::cxx::Vector;

namespace {

constexpr int64_t ROWS_PER_GROUP = 122880;
constexpr int64_t MICROS_PER_SECOND = 1000000;
constexpr int64_t MICROS_PER_DAY = 86400LL * MICROS_PER_SECOND;
constexpr const char *ALL_VARCHAR_HINT =
    "\n* SET sqlite_all_varchar=true to load all columns as VARCHAR and skip type conversions";

struct SQLiteScanGlobal {
	SQLiteScanGlobal(SQLiteTransaction *transaction, std::vector<idx_t> column_ids, int64_t position,
	                 std::optional<SQLiteRowIdRange> row_id_range, std::string file_name, SQLiteOpenOptions options)
	    : transaction(transaction), column_ids(std::move(column_ids)), position(position), row_id_range(row_id_range),
	      file_name(std::move(file_name)), options(options) {
	}

	std::mutex lock;
	//! The transaction whose connection runs the scan; null when each thread opens its own connection
	SQLiteTransaction *transaction = nullptr;
	std::vector<idx_t> column_ids;
	//! The next row id of a parallel scan, whether the whole table was claimed otherwise
	int64_t position = 0;
	int64_t rows_per_group = ROWS_PER_GROUP;
	bool claimed = false;
	idx_t next_batch = 0;
	//! The row id range of a parallel scan, nothing if it scans the table at once
	std::optional<SQLiteRowIdRange> row_id_range;
	//! The database the threads of a scan without a transaction open
	std::string file_name;
	SQLiteOpenOptions options;
};

struct SQLiteScanLocal {
	SQLiteDB owned_db;
	SQLiteDB *db = nullptr;
	SQLiteStatement stmt;
	std::string stmt_sql;
	bool done = true;
	bool finished = false;
	//! The rows read from the current slice
	idx_t scan_count = 1;
	idx_t batch_index = 0;
};

std::string ColumnSQL(const SQLiteScanBindData &bind, idx_t column) {
	if (TableFunction::IsVirtualColumn(column)) {
		if (bind.rowid_name.empty()) {
			ThrowError(ErrorCode::BINDER, "Cannot read the row id of SQLite table \"" + bind.table_name +
			                                  "\": columns named rowid, _rowid_ and oid hide it");
		}
		return bind.rowid_name;
	}
	return utils::Quote(bind.names[column]);
}

std::string ScanSQL(const SQLiteScanBindData &bind, const std::vector<idx_t> &column_ids, bool ranged) {
	if (bind.mode != SQLiteScanBindData::Mode::TABLE) {
		return bind.sql;
	}
	std::string columns;
	for (auto column : column_ids) {
		columns += (columns.empty() ? "" : ", ") + ColumnSQL(bind, column);
	}
	if (columns.empty()) {
		// no column is read (e.g. COUNT(*)): only the rows are counted
		columns = "1";
	}
	auto sql = "SELECT " + columns + " FROM " + utils::Quote(bind.table_name);
	std::vector<std::string> conditions;
	if (ranged) {
		conditions.push_back(bind.rowid_name + " BETWEEN ? AND ?");
	}
	for (auto &condition : bind.conditions) {
		conditions.push_back(condition);
	}
	for (idx_t i = 0; i < conditions.size(); i++) {
		sql += (i == 0 ? " WHERE " : " AND ") + conditions[i];
	}
	return sql;
}

void BindParameters(const SQLiteScanBindData &bind, SQLiteStatement &stmt) {
	for (idx_t i = 0; i < bind.params.size(); i++) {
		auto &param = bind.params[i];
		switch (param.type) {
		case SQLITE_INTEGER:
			stmt.BindInt64(i, param.integer);
			break;
		case SQLITE_FLOAT:
			stmt.BindDouble(i, param.real);
			break;
		case SQLITE_TEXT:
			stmt.BindText(i, param.text);
			break;
		case SQLITE_BLOB:
			stmt.BindBlob(i, param.text);
			break;
		default:
			stmt.BindNull(i);
			break;
		}
	}
}

//! Claims the next slice of rows for a thread and prepares its statement, false if there are none left
bool ClaimNextSlice(Context &context, const SQLiteScanBindData &bind, SQLiteScanGlobal &global,
                    SQLiteScanLocal &local) {
	int64_t rowid_min = 0;
	int64_t rowid_max = 0;
	{
		std::lock_guard<std::mutex> guard(global.lock);
		if (!global.row_id_range) {
			if (global.claimed) {
				return false;
			}
			global.claimed = true;
		} else {
			auto max_rowid = global.row_id_range->max_rowid;
			if (global.position > max_rowid) {
				return false;
			}
			if (local.scan_count == 0 && global.rows_per_group < max_rowid) {
				// the previous slice had no rows: the row ids are sparse
				global.rows_per_group *= 2;
			}
			rowid_min = global.position;
			rowid_max = std::min(max_rowid, rowid_min + global.rows_per_group - 1);
			global.position = rowid_max + 1;
		}
		local.batch_index = global.next_batch++;
	}
	local.scan_count = 0;
	local.done = false;
	if (!local.db) {
		if (global.transaction) {
			local.db = &global.transaction->GetDB();
		} else {
			local.owned_db = SQLiteDB::Open(global.file_name, global.options, false, context.GetFileSystem());
			local.db = &local.owned_db;
		}
	}
	auto sql = ScanSQL(bind, global.column_ids, global.row_id_range.has_value());
	if (!local.stmt.IsOpen() || local.stmt_sql != sql) {
		local.stmt = local.db->Prepare(sql);
		local.stmt_sql = sql;
	} else {
		local.stmt.Reset();
		sqlite3_clear_bindings(local.stmt.stmt);
	}
	if (!local.stmt.IsOpen()) {
		ThrowError(ErrorCode::BINDER, "Failed to prepare query: the query is empty");
	}
	if (bind.mode == SQLiteScanBindData::Mode::QUERY_TYPED && local.stmt.GetColumnCount() != bind.types.size()) {
		// sqlite_query with column_types does not prepare the query when it is bound
		ThrowError(ErrorCode::INVALID_INPUT, "The query returns " + std::to_string(local.stmt.GetColumnCount()) +
		                                         " columns, but " + std::to_string(bind.types.size()) +
		                                         " column_types were specified");
	}
	BindParameters(bind, local.stmt);
	if (global.row_id_range) {
		local.stmt.BindInt64(bind.params.size(), rowid_min);
		local.stmt.BindInt64(bind.params.size() + 1, rowid_max);
	}
	return true;
}

std::string ColumnValueText(sqlite3_stmt *stmt, int col) {
	auto text = sqlite3_column_text(stmt, col);
	return text ? std::string(reinterpret_cast<const char *>(text), sqlite3_column_bytes(stmt, col)) : std::string();
}

[[noreturn]] void ThrowTypeMismatch(sqlite3_stmt *stmt, int col, const std::string &expected, int found) {
	auto column_name = std::string(sqlite3_column_name(stmt, col));
	ThrowError(ErrorCode::MISMATCH_TYPE, "Invalid type in column \"" + column_name + "\": " + expected + ", found \"" +
	                                         ColumnValueText(stmt, col) + "\" of type \"" +
	                                         utils::StorageClassName(found) + "\" instead." + ALL_VARCHAR_HINT);
}

int64_t EpochMicros(sqlite3_stmt *stmt, int col, int storage_class) {
	if (storage_class == SQLITE_INTEGER) {
		auto seconds = sqlite3_column_int64(stmt, col);
		if (seconds > std::numeric_limits<int64_t>::max() / MICROS_PER_SECOND ||
		    seconds < std::numeric_limits<int64_t>::min() / MICROS_PER_SECOND) {
			ThrowError(ErrorCode::CONVERSION,
			           "Could not convert epoch seconds " + std::to_string(seconds) + " to a timestamp: out of range");
		}
		return seconds * MICROS_PER_SECOND;
	}
	auto micros = sqlite3_column_double(stmt, col) * static_cast<double>(MICROS_PER_SECOND);
	if (!std::isfinite(micros) || micros >= 9223372036854775807.0 || micros <= -9223372036854775808.0) {
		ThrowError(ErrorCode::CONVERSION, "Could not convert epoch seconds " +
		                                      std::to_string(sqlite3_column_double(stmt, col)) +
		                                      " to a timestamp: out of range");
	}
	return static_cast<int64_t>(std::nearbyint(micros));
}

int32_t MicrosToDays(int64_t micros) {
	auto days = micros / MICROS_PER_DAY;
	if (micros % MICROS_PER_DAY < 0) {
		days--;
	}
	return static_cast<int32_t>(days);
}

//! A DATE or TIMESTAMP stored as text (ISO-8601), integer or float (unix epoch seconds)
Value ReadTemporal(Factory &factory, sqlite3_stmt *stmt, int col, int storage_class, bool is_date) {
	switch (storage_class) {
	case SQLITE_INTEGER:
	case SQLITE_FLOAT: {
		auto micros = EpochMicros(stmt, col, storage_class);
		if (is_date) {
			return Value::Create(factory, duckdb::cxx::date_t {MicrosToDays(micros)});
		}
		return Value::Create(factory, duckdb::cxx::timestamp_t {micros});
	}
	case SQLITE_TEXT: {
		auto text = ColumnValueText(stmt, col);
		auto source = Value::Create(factory, duckdb::cxx::varchar_t(text));
		return source.Cast(factory, factory.ParseType(is_date ? "DATE" : "TIMESTAMP"));
	}
	default:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, std::string("Unimplemented SQLite type for column of type ") +
		                                           (is_date ? "DATE" : "TIMESTAMP") + ALL_VARCHAR_HINT);
	}
}

//! The text of a value as sqlite_query of a typed VARCHAR column reads it
std::string TypedValueText(Factory &factory, sqlite3_stmt *stmt, int col, int storage_class);

//! A TIME stored as text (HH:MM[:SS[.SSS]], of a text with a date its time of day), integer or float (seconds since
//! midnight)
duckdb::cxx::dtime_t ReadTime(Factory &factory, sqlite3_stmt *stmt, int col, int storage_class) {
	switch (storage_class) {
	case SQLITE_INTEGER:
	case SQLITE_FLOAT: {
		auto seconds = sqlite3_column_double(stmt, col);
		if (!(seconds >= 0 && seconds <= 86400.0)) {
			ThrowError(ErrorCode::CONVERSION,
			           "time field value out of range: " + TypedValueText(factory, stmt, col, storage_class) +
			               " seconds, expected a value between 0 and 86400");
		}
		return duckdb::cxx::dtime_t {
		    static_cast<int64_t>(std::nearbyint(seconds * static_cast<double>(MICROS_PER_SECOND)))};
	}
	case SQLITE_TEXT: {
		auto source = Value::Create(factory, duckdb::cxx::varchar_t(ColumnValueText(stmt, col)));
		return source.Cast(factory, factory.ParseType("TIME")).Get<duckdb::cxx::dtime_t>();
	}
	default:
		ThrowError(ErrorCode::CONVERSION, "Cannot convert a SQLite BLOB value to TIME");
	}
}

std::string TypedValueText(Factory &factory, sqlite3_stmt *stmt, int col, int storage_class) {
	switch (storage_class) {
	case SQLITE_INTEGER:
		return std::to_string(sqlite3_column_int64(stmt, col));
	case SQLITE_FLOAT:
		return Value::Create(factory, sqlite3_column_double(stmt, col)).ToText();
	case SQLITE_BLOB: {
		auto data = static_cast<const char *>(sqlite3_column_blob(stmt, col));
		return std::string(data ? data : "", sqlite3_column_bytes(stmt, col));
	}
	default:
		return ColumnValueText(stmt, col);
	}
}

//! A value of a sqlite_query with column_types: values of other storage classes are cast to the column type
void ReadTypedValue(Factory &factory, sqlite3_stmt *stmt, int col, int storage_class, const LogicalType &type,
                    Vector &vec, idx_t row) {
	auto id = type.GetTypeId();
	switch (id) {
	case LogicalTypeId::BIGINT:
		if (storage_class == SQLITE_INTEGER) {
			vec.GetDataMutable<int64_t>()[row] = sqlite3_column_int64(stmt, col);
			return;
		}
		break;
	case LogicalTypeId::DOUBLE:
		if (storage_class == SQLITE_INTEGER || storage_class == SQLITE_FLOAT) {
			vec.GetDataMutable<double>()[row] = sqlite3_column_double(stmt, col);
			return;
		}
		break;
	case LogicalTypeId::BOOLEAN:
		if (storage_class == SQLITE_INTEGER) {
			vec.GetDataMutable<bool>()[row] = sqlite3_column_int64(stmt, col) != 0;
			return;
		}
		break;
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
		if (storage_class == SQLITE_BLOB) {
			ThrowError(ErrorCode::CONVERSION, "Cannot convert a SQLite BLOB value to " + type.ToText());
		}
		vec.SetValue(row, ReadTemporal(factory, stmt, col, storage_class, id == LogicalTypeId::DATE));
		return;
	case LogicalTypeId::TIME:
		vec.GetDataMutable<duckdb::cxx::dtime_t>()[row] = ReadTime(factory, stmt, col, storage_class);
		return;
	case LogicalTypeId::VARCHAR:
		vec.AssignString(row, TypedValueText(factory, stmt, col, storage_class));
		return;
	case LogicalTypeId::BLOB:
		vec.AssignString(row, TypedValueText(factory, stmt, col, storage_class));
		return;
	default:
		break;
	}
	Value source = [&]() {
		switch (storage_class) {
		case SQLITE_INTEGER:
			return Value::Create(factory, static_cast<int64_t>(sqlite3_column_int64(stmt, col)));
		case SQLITE_FLOAT:
			return Value::Create(factory, sqlite3_column_double(stmt, col));
		case SQLITE_TEXT:
			return Value::Create(factory, duckdb::cxx::varchar_t(ColumnValueText(stmt, col)));
		default: {
			auto text = TypedValueText(factory, stmt, col, storage_class);
			return Value::Create(factory, duckdb::cxx::blob_t(text));
		}
		}
	}();
	vec.SetValue(row, source.Cast(factory, type));
}

void ReadValue(Factory &factory, const SQLiteScanBindData &bind, sqlite3_stmt *stmt, int col, SQLiteColumnKind kind,
               Vector &vec, idx_t row) {
	if (bind.mode == SQLiteScanBindData::Mode::QUERY_TYPED) {
		auto storage_class = sqlite3_column_type(stmt, col);
		if (storage_class == SQLITE_NULL) {
			vec.SetNull(row);
			return;
		}
		ReadTypedValue(factory, stmt, col, storage_class, bind.types[col], vec, row);
		return;
	}
	bool check_types = !bind.all_varchar && bind.mode == SQLiteScanBindData::Mode::TABLE;
	ReadColumnValue(factory, stmt, col, kind, check_types, vec, row);
}

} // namespace

void ReadColumnValue(Factory &factory, sqlite3_stmt *stmt, int col, SQLiteColumnKind kind, bool check_types,
                     Vector &vec, idx_t row) {
	auto storage_class = sqlite3_column_type(stmt, col);
	if (storage_class == SQLITE_NULL) {
		vec.SetNull(row);
		return;
	}
	switch (kind) {
	case SQLiteColumnKind::BIGINT:
		if (check_types && storage_class != SQLITE_INTEGER) {
			ThrowTypeMismatch(stmt, col, "column was declared as integer", storage_class);
		}
		vec.GetDataMutable<int64_t>()[row] = sqlite3_column_int64(stmt, col);
		break;
	case SQLiteColumnKind::DOUBLE:
		if (storage_class != SQLITE_FLOAT && storage_class != SQLITE_INTEGER) {
			ThrowTypeMismatch(stmt, col, "expected float or integer", storage_class);
		}
		vec.GetDataMutable<double>()[row] = sqlite3_column_double(stmt, col);
		break;
	case SQLiteColumnKind::VARCHAR:
		if (check_types && storage_class != SQLITE_TEXT) {
			ThrowTypeMismatch(stmt, col, "column was declared as text", storage_class);
		}
		vec.AssignString(row, ColumnValueText(stmt, col));
		break;
	case SQLiteColumnKind::DATE: {
		if (storage_class == SQLITE_INTEGER || storage_class == SQLITE_FLOAT) {
			vec.GetDataMutable<duckdb::cxx::date_t>()[row] =
			    duckdb::cxx::date_t {MicrosToDays(EpochMicros(stmt, col, storage_class))};
		} else {
			vec.GetDataMutable<duckdb::cxx::date_t>()[row] =
			    ReadTemporal(factory, stmt, col, storage_class, true).Get<duckdb::cxx::date_t>();
		}
		break;
	}
	case SQLiteColumnKind::TIMESTAMP: {
		// SQLite has no timestamp type, but conventions: ISO-8601 text, or seconds since the unix epoch
		if (storage_class == SQLITE_INTEGER || storage_class == SQLITE_FLOAT) {
			vec.GetDataMutable<duckdb::cxx::timestamp_t>()[row] =
			    duckdb::cxx::timestamp_t {EpochMicros(stmt, col, storage_class)};
		} else {
			vec.GetDataMutable<duckdb::cxx::timestamp_t>()[row] =
			    ReadTemporal(factory, stmt, col, storage_class, false).Get<duckdb::cxx::timestamp_t>();
		}
		break;
	}
	case SQLiteColumnKind::TIME:
		vec.GetDataMutable<duckdb::cxx::dtime_t>()[row] = ReadTime(factory, stmt, col, storage_class);
		break;
	case SQLiteColumnKind::BLOB: {
		auto data = static_cast<const char *>(sqlite3_column_blob(stmt, col));
		vec.AssignString(row, std::string_view(data ? data : "", sqlite3_column_bytes(stmt, col)));
		break;
	}
	}
}

namespace {

//===--------------------------------------------------------------------===//
// Filter pushdown
//===--------------------------------------------------------------------===//
struct FilterContext {
	const SQLiteScanBindData &bind;
	TableFunction::FilterPushdownInput &input;
};

//! The column a filter can compare in SQLite as DuckDB compares it, nothing if there is none
std::optional<std::string> PushableColumn(FilterContext &filter, const Expression &expr, bool &is_text) {
	if (expr.GetType() != ExpressionType::BOUND_COLUMN_REF) {
		return std::nullopt;
	}
	auto column = filter.input.GetColumnIndex(expr.GetColumnIndex());
	auto &bind = filter.bind;
	is_text = false;
	if (TableFunction::IsVirtualColumn(column)) {
		if (TableFunction::GetVirtualColumn(column) != TableFunction::VirtualColumn::ROW_ID ||
		    bind.rowid_name.empty()) {
			return std::nullopt;
		}
		return bind.rowid_name;
	}
	if (bind.all_varchar || column >= bind.kinds.size()) {
		return std::nullopt;
	}
	switch (bind.kinds[column]) {
	case SQLiteColumnKind::BIGINT:
		return utils::Quote(bind.names[column]);
	case SQLiteColumnKind::VARCHAR:
		// other affinities compare a numeric string constant as a number, other encodings order by UTF-16 bytes
		if (!bind.utf8_text_affinity[column]) {
			return std::nullopt;
		}
		is_text = true;
		// DuckDB compares strings byte by byte, whatever collation the column has in SQLite
		return utils::Quote(bind.names[column]) + " COLLATE BINARY";
	default:
		// dates and timestamps are stored in several formats, and SQLite has no NaN
		return std::nullopt;
	}
}

std::optional<std::string> PushableConstant(const Expression &expr, bool is_text) {
	if (expr.GetType() != ExpressionType::VALUE_CONSTANT) {
		return std::nullopt;
	}
	auto value = expr.GetConstantValue();
	if (value.IsNull()) {
		return std::string("NULL");
	}
	auto id = value.GetLogicalType().GetTypeId();
	if (is_text) {
		if (id != LogicalTypeId::VARCHAR) {
			return std::nullopt;
		}
		auto text = std::string(value.Get<duckdb::cxx::varchar_t>().view());
		if (text.find('\0') != std::string::npos) {
			// SQLite reads a statement up to its first NUL byte
			return std::nullopt;
		}
		return utils::Literal(text);
	}
	switch (id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return std::to_string(value.Get<int64_t>());
	default:
		return std::nullopt;
	}
}

const char *ComparisonOperator(ExpressionType type, bool flip) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "<>";
	case ExpressionType::COMPARE_LESSTHAN:
		return flip ? ">" : "<";
	case ExpressionType::COMPARE_GREATERTHAN:
		return flip ? "<" : ">";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return flip ? ">=" : "<=";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return flip ? "<=" : ">=";
	case ExpressionType::COMPARE_DISTINCT_FROM:
		// IS [NOT] DISTINCT FROM needs SQLite 3.39, IS and IS NOT compare in the same way
		return "IS NOT";
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		return "IS";
	default:
		return nullptr;
	}
}

//! The exact SQLite condition of a filter, nothing if SQLite cannot evaluate it as DuckDB does
std::optional<std::string> TransformFilter(FilterContext &filter, const Expression &expr) {
	auto type = expr.GetType();
	switch (type) {
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR: {
		std::string result;
		for (idx_t i = 0; i < expr.GetChildCount(); i++) {
			auto child = TransformFilter(filter, expr.GetChild(i));
			if (!child) {
				return std::nullopt;
			}
			result += (i == 0 ? "(" : (type == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ")) + *child;
		}
		return result + ")";
	}
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL: {
		bool is_text;
		auto column = PushableColumn(filter, expr.GetChild(0), is_text);
		if (!column) {
			return std::nullopt;
		}
		return "(" + *column + (type == ExpressionType::OPERATOR_IS_NULL ? " IS NULL)" : " IS NOT NULL)");
	}
	case ExpressionType::COMPARE_IN:
	case ExpressionType::COMPARE_NOT_IN: {
		bool is_text;
		auto column = PushableColumn(filter, expr.GetChild(0), is_text);
		if (!column) {
			return std::nullopt;
		}
		std::string list;
		for (idx_t i = 1; i < expr.GetChildCount(); i++) {
			auto constant = PushableConstant(expr.GetChild(i), is_text);
			if (!constant) {
				return std::nullopt;
			}
			list += (i == 1 ? "" : ", ") + *constant;
		}
		return "(" + *column + (type == ExpressionType::COMPARE_IN ? " IN (" : " NOT IN (") + list + "))";
	}
	case ExpressionType::COMPARE_BETWEEN: {
		bool is_text;
		auto column = PushableColumn(filter, expr.GetChild(0), is_text);
		if (!column) {
			return std::nullopt;
		}
		auto lower = PushableConstant(expr.GetChild(1), is_text);
		auto upper = PushableConstant(expr.GetChild(2), is_text);
		if (!lower || !upper) {
			return std::nullopt;
		}
		return "(" + *column + " BETWEEN " + *lower + " AND " + *upper + ")";
	}
	case ExpressionType::OPERATOR_NOT: {
		auto child = TransformFilter(filter, expr.GetChild(0));
		if (!child) {
			return std::nullopt;
		}
		return "(NOT " + *child + ")";
	}
	default:
		break;
	}
	if (expr.GetChildCount() != 2) {
		return std::nullopt;
	}
	bool flip = false;
	bool is_text;
	auto column = PushableColumn(filter, expr.GetChild(0), is_text);
	auto constant_expr = expr.GetChild(1);
	if (!column) {
		column = PushableColumn(filter, expr.GetChild(1), is_text);
		constant_expr = expr.GetChild(0);
		flip = true;
	}
	auto op = ComparisonOperator(type, flip);
	if (!column || !op) {
		return std::nullopt;
	}
	auto constant = PushableConstant(constant_expr, is_text);
	if (!constant) {
		return std::nullopt;
	}
	return "(" + *column + " " + op + " " + *constant + ")";
}

void SQLiteScanFilterPushdown(TableFunction::FilterPushdownInput &input) {
	auto &bind = input.GetBindData<SQLiteScanBindData>();
	if (bind.mode != SQLiteScanBindData::Mode::TABLE ||
	    !BooleanSetting(input.GetContext(), "sqlite_enable_filter_pushdown")) {
		return;
	}
	FilterContext filter {bind, input};
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto expr = input.GetFilter(i);
		// a part of a conjunction narrows the rows as well: DuckDB applies the whole filter to the rows anyway
		if (expr.GetType() == ExpressionType::CONJUNCTION_AND) {
			for (idx_t c = 0; c < expr.GetChildCount(); c++) {
				auto condition = TransformFilter(filter, expr.GetChild(c));
				if (condition) {
					bind.conditions.push_back(std::move(*condition));
				}
			}
			continue;
		}
		auto condition = TransformFilter(filter, expr);
		if (condition) {
			bind.conditions.push_back(std::move(*condition));
		}
	}
}

} // namespace

bool BooleanSetting(Context &context, const char *name) {
	auto option = context.GetConfig().TryGetOption(name);
	if (!option || option->value.IsNull()) {
		return false;
	}
	return option->value.Get<bool>();
}

bool AllVarcharSetting(Context &context) {
	return BooleanSetting(context, "sqlite_all_varchar");
}

//! Whether the threads of a scan of an attached database read it through connections of their own, rather than the
//! one connection of the transaction
static bool ScanInOwnConnections(Context &context, SQLiteDatabase &database) {
	if (database.InMemory() || BooleanSetting(context, "sqlite_disable_multithreaded_scans")) {
		// an in-memory database has no other connection
		return false;
	}
	auto threads = context.GetConfig().TryGetOption("threads");
	if (threads && !threads->value.IsNull() && threads->value.Get<int64_t>() <= 1) {
		return false;
	}
	// other connections do not see what the transaction wrote, and their snapshot can differ from the one an
	// earlier statement of the transaction took
	return context.IsAutoCommit() && !database.TransactionModifies(context);
}

void SQLiteScanInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &bind = input.GetBindData<SQLiteScanBindData>();
	auto &context = input.GetContext();
	SQLiteTransaction *transaction = nullptr;
	if (!bind.database_name.empty()) {
		if (bind.mode != SQLiteScanBindData::Mode::TABLE &&
		    !VirtualCatalog::FindDatabase(context, SQLITE_CATALOG_TYPE, bind.database_name)) {
			// e.g. a prepared statement that runs after the database was detached
			ThrowError(ErrorCode::BINDER,
			           "Failed to find attached database \"" + bind.database_name + "\" referenced in sqlite_query");
		}
		transaction = &SQLiteDatabase::GetTransaction(context, bind.database_name, bind.modifies_database);
		if (!bind.preliminary_queries.empty()) {
			for (auto &query : bind.preliminary_queries) {
				transaction->GetDB().Execute(query);
			}
			if (bind.clear_catalog_cache) {
				transaction->ClearEntries();
			}
		}
	}
	std::vector<idx_t> column_ids;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		column_ids.push_back(input.GetColumnIndex(i));
	}
	auto row_id_range = bind.row_id_range;
	auto file_name = bind.file_name;
	SQLiteOpenOptions options;
	if (transaction && row_id_range) {
		auto &database = *VirtualCatalog::FindDatabase(context, SQLITE_CATALOG_TYPE, bind.database_name);
		auto &sqlite_database = database.Cast<SQLiteDatabase>();
		if (ScanInOwnConnections(context, sqlite_database)) {
			transaction = nullptr;
			file_name = sqlite_database.GetPath();
			options = sqlite_database.GetOptions();
		} else {
			row_id_range.reset();
		}
	}
	options.read_only = true;
	int64_t position = 0;
	if (row_id_range) {
		auto &range = *row_id_range;
		position = range.min_rowid > 0 ? range.min_rowid - 1 : 0;
		auto threads = (range.max_rowid - range.min_rowid) / ROWS_PER_GROUP;
		input.SetMaxThreads(threads > 1 ? static_cast<idx_t>(threads) : 1);
	}
	input.SetGlobalState<SQLiteScanGlobal>(transaction, std::move(column_ids), position, row_id_range,
	                                       std::move(file_name), options);
}

void SQLiteScanInitLocal(TableFunction::InitLocalInput &input) {
	input.SetLocalState<SQLiteScanLocal>();
}

void SQLiteScanExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<SQLiteScanBindData>();
	auto &global = input.GetGlobalState<SQLiteScanGlobal>();
	auto &local = input.GetLocalState<SQLiteScanLocal>();
	auto chunk = input.GetOutputChunk();
	auto column_count = chunk.GetVectorCount();
	std::vector<Vector> vectors;
	for (idx_t c = 0; c < column_count; c++) {
		vectors.push_back(chunk.GetVector(c));
	}
	if (local.finished) {
		return;
	}
	if (bind.mode == SQLiteScanBindData::Mode::COMMAND) {
		local.finished = true;
		{
			std::lock_guard<std::mutex> guard(global.lock);
			if (global.claimed) {
				return;
			}
			global.claimed = true;
		}
		auto &db = global.transaction->GetDB();
		int64_t changes;
		if (bind.params.empty()) {
			changes = db.Execute(bind.sql);
		} else {
			auto stmt = db.Prepare(bind.sql);
			BindParameters(bind, stmt);
			while (stmt.Step()) {
			}
			changes = db.Changes();
		}
		if (bind.clear_catalog_cache) {
			global.transaction->ClearEntries();
		}
		vectors[0].SetSize(1);
		vectors[0].GetDataMutable<int64_t>()[0] = changes;
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	auto capacity = chunk.GetCapacity();
	for (auto &vec : vectors) {
		vec.SetSize(capacity);
	}
	// with no column read (e.g. COUNT(*)) the chunk still has a vector, which carries the row count
	auto read_count = bind.mode == SQLiteScanBindData::Mode::TABLE ? global.column_ids.size() : column_count;
	idx_t out = 0;
	while (out == 0) {
		if (local.done && !ClaimNextSlice(input.GetContext(), bind, global, local)) {
			local.finished = true;
			break;
		}
		auto stmt = local.stmt.stmt;
		while (out < capacity) {
			if (!local.stmt.Step()) {
				local.done = true;
				break;
			}
			local.scan_count++;
			for (idx_t c = 0; c < read_count; c++) {
				auto kind = SQLiteColumnKind::VARCHAR;
				if (bind.mode == SQLiteScanBindData::Mode::TABLE) {
					auto column = global.column_ids[c];
					kind = TableFunction::IsVirtualColumn(column) ? SQLiteColumnKind::BIGINT : bind.kinds[column];
				}
				ReadValue(factory, bind, stmt, static_cast<int>(c), kind, vectors[c], out);
			}
			out++;
		}
	}
	for (auto &vec : vectors) {
		vec.SetSize(out);
	}
}

void SQLiteScanPartitionData(TableFunction::PartitionDataInput &input) {
	input.SetBatchIndex(input.GetLocalState<SQLiteScanLocal>().batch_index);
}

void SQLiteScanToString(TableFunction::ToStringInput &input) {
	auto &bind = input.GetBindData<SQLiteScanBindData>();
	if (bind.mode == SQLiteScanBindData::Mode::TABLE) {
		input.Set("Table", bind.table_name);
		if (!bind.file_name.empty()) {
			input.Set("File", bind.file_name);
		}
		std::string pushed;
		for (auto &condition : bind.conditions) {
			pushed += (pushed.empty() ? "" : " AND ") + condition;
		}
		if (!pushed.empty()) {
			input.Set("SQLite Filters", pushed);
		}
		return;
	}
	input.Set("SQL", bind.sql);
	if (!bind.preliminary_queries.empty()) {
		std::string queries;
		for (auto &query : bind.preliminary_queries) {
			queries += (queries.empty() ? "" : "\n") + query;
		}
		input.Set("Preliminary Queries", queries);
	}
}

TableFunction CreateSQLiteScanFunction(Factory &factory) {
	auto function = TableFunction::Create(factory);
	function.SetProjectionPushdown(true)
	    .SetInitGlobalCallback(SQLiteScanInitGlobal)
	    .SetInitLocalCallback(SQLiteScanInitLocal)
	    .SetExecCallback(SQLiteScanExec)
	    .SetFilterPushdownCallback(SQLiteScanFilterPushdown)
	    .SetPartitionDataCallback(SQLiteScanPartitionData)
	    .SetToStringCallback(SQLiteScanToString);
	return function;
}

} // namespace sqlite_scanner

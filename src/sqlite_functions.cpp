#include "sqlite_functions.hpp"

#include "sqlite_catalog.hpp"
#include "sqlite_scan.hpp"

namespace sqlite_scanner {

namespace {

std::string TextArgument(FunctionBindInput &input, idx_t index, const char *function_name) {
	auto value = input.GetConstantArgument(index);
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, std::string("Parameters to ") + function_name + " cannot be NULL");
	}
	return std::string(value.Get<varchar_t>().view());
}

void CheckExternalAccess(Context &context, const std::string &path) {
	auto fs = context.GetFileSystem();
	if (!fs.IsRemote(path)) {
		// native SQLite opens a local file itself: DuckDB's file system checks the file access settings (a remote
		// file is read through it)
		fs.Exists(path);
	}
}

//===--------------------------------------------------------------------===//
// sqlite_scan
//===--------------------------------------------------------------------===//
void SQLiteScanBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	SQLiteScanBindData bind;
	bind.mode = SQLiteScanBindData::Mode::TABLE;
	bind.file_name = TextArgument(input, 0, "sqlite_scan");
	bind.table_name = TextArgument(input, 1, "sqlite_scan");
	CheckExternalAccess(context, bind.file_name);

	SQLiteOpenOptions options;
	options.read_only = true;
	auto db = SQLiteDB::Open(bind.file_name, options, false, context.GetFileSystem());
	bind.all_varchar = AllVarcharSetting(context);
	auto info = db.GetTableInfo(bind.table_name, db.IsUTF8(), bind.all_varchar);
	for (auto &column : info.columns) {
		input.AddResultColumn(column.name, factory.ParseType(utils::KindToTypeName(column.kind)));
		bind.names.push_back(column.name);
		bind.kinds.push_back(column.kind);
		bind.utf8_text_affinity.push_back(column.utf8_text_affinity);
	}
	bind.rowid_name = info.rowid_name;
	SQLiteRowIdRange range;
	if (db.GetRowIdRange(bind.table_name, bind.rowid_name, range)) {
		input.SetCardinality(static_cast<idx_t>(range.max_rowid - range.min_rowid), false);
		if (!BooleanSetting(context, "sqlite_disable_multithreaded_scans")) {
			bind.row_id_range = range;
		}
	}
	input.SetBindData<SQLiteScanBindData>(std::move(bind));
}

//===--------------------------------------------------------------------===//
// sqlite_query
//===--------------------------------------------------------------------===//
SQLiteParameter ToParameter(const Value &value, idx_t index) {
	SQLiteParameter result;
	if (value.IsNull()) {
		return result;
	}
	auto type = value.GetLogicalType();
	switch (type.GetTypeId()) {
	case LogicalTypeId::BIGINT:
		result.type = SQLITE_INTEGER;
		result.integer = value.Get<int64_t>();
		break;
	case LogicalTypeId::DOUBLE:
		result.type = SQLITE_FLOAT;
		result.real = value.Get<double>();
		break;
	case LogicalTypeId::BLOB:
		result.type = SQLITE_BLOB;
		result.text = std::string(value.Get<blob_t>().view());
		break;
	case LogicalTypeId::VARCHAR:
		result.type = SQLITE_TEXT;
		result.text = std::string(value.Get<varchar_t>().view());
		break;
	default:
		ThrowError(ErrorCode::BINDER,
		           "Unsupported parameter type \"" + type.ToText() + "\", index: " + std::to_string(index));
	}
	return result;
}

std::vector<std::string> StringList(const Value &value, const char *name) {
	std::vector<std::string> result;
	if (value.IsNull()) {
		return result;
	}
	for (idx_t i = 0; i < value.GetChildCount(); i++) {
		auto child = value.GetChild(i);
		if (child.IsNull()) {
			ThrowError(ErrorCode::BINDER, std::string("The ") + name + " of sqlite_query cannot contain NULL");
		}
		result.push_back(child.ToText());
	}
	return result;
}

//! The query, without trailing semicolons
std::string TrimQuery(std::string sql) {
	while (!sql.empty() && (std::isspace(static_cast<unsigned char>(sql.back())) || sql.back() == ';')) {
		sql.pop_back();
	}
	return sql;
}

void SQLiteQueryBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	SQLiteScanBindData bind;
	bind.database_name = TextArgument(input, 0, "sqlite_query");
	bind.sql = TrimQuery(TextArgument(input, 1, "sqlite_query"));
	std::vector<std::string> column_names;
	bool has_column_types = false;
	bool has_column_names = false;
	bool suppress_output = false;
	bool return_changed_rows = false;
	auto flag = [](const Value &value) {
		return !value.IsNull() && value.Get<bool>();
	};
	auto counts = input.GetArgumentCounts();
	for (auto index = counts.NamedOffset() + counts.named_fixed; index < counts.Total(); index++) {
		auto name = utils::Lower(input.GetArgName(index));
		auto value = input.GetConstantArgument(index);
		if (name == "params") {
			if (value.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Parameters to sqlite_query cannot be NULL");
			}
			auto type_id = value.GetLogicalType().GetTypeId();
			if (type_id != LogicalTypeId::STRUCT && type_id != LogicalTypeId::TUPLE) {
				ThrowError(ErrorCode::BINDER, "Query parameters must be specified in a STRUCT");
			}
			for (idx_t i = 0; i < value.GetChildCount(); i++) {
				bind.params.push_back(ToParameter(value.GetChild(i), i));
			}
		} else if (name == "column_types") {
			has_column_types = !value.IsNull();
			for (auto &type_name : StringList(value, "column_types")) {
				bind.types.push_back(factory.ParseType(type_name));
			}
			if (has_column_types && bind.types.empty()) {
				ThrowError(ErrorCode::BINDER, "The column_types of sqlite_query cannot be empty");
			}
		} else if (name == "column_names") {
			has_column_names = !value.IsNull();
			column_names = StringList(value, "column_names");
		} else if (name == "preliminary_queries") {
			bind.preliminary_queries = StringList(value, "preliminary_queries");
		} else if (name == "clear_catalog_cache") {
			bind.clear_catalog_cache = flag(value);
		} else if (name == "suppress_output") {
			suppress_output = flag(value);
		} else if (name == "return_changed_rows") {
			return_changed_rows = flag(value);
		} else if (name == "modifies_database") {
			bind.modifies_database = flag(value);
		} else {
			ThrowError(ErrorCode::BINDER, "sqlite_query: unknown named parameter \"" + name + "\"");
		}
	}
	if (has_column_names) {
		if (!has_column_types) {
			ThrowError(ErrorCode::BINDER, "column_names can only be specified together with column_types");
		}
		if (column_names.size() != bind.types.size()) {
			ThrowError(ErrorCode::BINDER, std::to_string(column_names.size()) + " column_names were specified, but " +
			                                  std::to_string(bind.types.size()) + " column_types");
		}
	}
	if (!VirtualCatalog::FindDatabase(context, SQLITE_CATALOG_TYPE, bind.database_name)) {
		ThrowError(ErrorCode::BINDER,
		           "Failed to find attached database \"" + bind.database_name + "\" referenced in sqlite_query");
	}
	auto &transaction = SQLiteDatabase::GetTransaction(context, bind.database_name, false);
	if (!bind.preliminary_queries.empty()) {
		bind.modifies_database = true;
	}
	if (suppress_output && has_column_types) {
		ThrowError(ErrorCode::BINDER, "column_types cannot be combined with suppress_output");
	}
	if (has_column_types) {
		// the result is described by the column types: the query is not prepared before it runs (it can also depend
		// on the preliminary queries, e.g. on a table they create)
		bind.mode = SQLiteScanBindData::Mode::QUERY_TYPED;
		for (idx_t c = 0; c < bind.types.size(); c++) {
			input.AddResultColumn(c < column_names.size() ? column_names[c] : "c" + std::to_string(c), bind.types[c]);
		}
	} else if (suppress_output || !bind.preliminary_queries.empty()) {
		// the statement replaces a DuckDB statement without a result, or depends on the preliminary queries: it
		// cannot be prepared yet, and runs as a command
		bind.mode = SQLiteScanBindData::Mode::COMMAND;
		bind.modifies_database = true;
		input.AddResultColumn("rowcount", factory.ParseType("BIGINT"));
	} else {
		auto stmt = transaction.GetDB().Prepare(bind.sql);
		if (!stmt.IsOpen()) {
			ThrowError(ErrorCode::BINDER, "Failed to prepare query: the query is empty");
		}
		bind.modifies_database = bind.modifies_database || !sqlite3_stmt_readonly(stmt.stmt);
		if (stmt.GetColumnCount() > 0) {
			bind.mode = SQLiteScanBindData::Mode::QUERY_VARCHAR;
			for (idx_t c = 0; c < stmt.GetColumnCount(); c++) {
				input.AddResultColumn(stmt.GetName(c), factory.ParseType("VARCHAR"));
			}
		} else {
			bind.mode = SQLiteScanBindData::Mode::COMMAND;
			bind.modifies_database = true;
			input.AddResultColumn("rowcount", factory.ParseType("BIGINT"));
		}
	}
	if (bind.mode == SQLiteScanBindData::Mode::COMMAND) {
		if (suppress_output) {
			input.SetStatementResult(duckdb::cxx::StatementResult::NOTHING);
		} else if (return_changed_rows) {
			// the statement replaces a DuckDB DML statement: it reports the changed rows like DuckDB does
			input.SetStatementResult(duckdb::cxx::StatementResult::CHANGED_ROWS);
		}
	}
	// DuckDB checks the transaction (e.g. that a read-only transaction does not write), and binds prepared statements
	// again when the catalog changed
	using duckdb::cxx::DatabaseAccess;
	input.RegisterDatabaseAccess(bind.database_name, !bind.modifies_database    ? DatabaseAccess::READ
	                                                 : bind.clear_catalog_cache ? DatabaseAccess::ALTER_CATALOG
	                                                                            : DatabaseAccess::MODIFY_DATA);
	if (bind.modifies_database) {
		// fails when the database or the transaction is read-only
		SQLiteDatabase::GetTransaction(context, bind.database_name, true);
	}
	input.SetBindData<SQLiteScanBindData>(std::move(bind));
}

//! The message of an error, without its "Catalog Error: "-like prefix
std::string WithoutErrorType(const std::string &message) {
	auto pos = message.find(" Error: ");
	if (pos == std::string::npos || message.find_first_of(":\n") < pos) {
		return message;
	}
	return message.substr(pos + std::string(" Error: ").size());
}

//===--------------------------------------------------------------------===//
// sqlite_attach
//===--------------------------------------------------------------------===//
struct SQLiteAttachBindData {
	std::string file_name;
	bool overwrite = false;
};

struct SQLiteAttachState {
	bool finished = false;
};

void SQLiteAttachBind(TableFunction::BindInput &input) {
	SQLiteAttachBindData bind;
	bind.file_name = TextArgument(input, 0, "sqlite_attach");
	auto overwrite = input.GetConstantArgument(*input.FindArg("overwrite"));
	bind.overwrite = !overwrite.IsNull() && overwrite.Get<bool>();
	CheckExternalAccess(input.GetContext(), bind.file_name);
	input.AddResultColumn("Success", input.GetContext().GetFactory().ParseType("BOOLEAN"));
	input.SetBindData<SQLiteAttachBindData>(std::move(bind));
}

void SQLiteAttachInit(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<SQLiteAttachState>();
}

void SQLiteAttachExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<SQLiteAttachBindData>();
	auto &state = input.GetGlobalState<SQLiteAttachState>();
	if (state.finished) {
		return;
	}
	state.finished = true;
	SQLiteOpenOptions options;
	options.read_only = true;
	auto db = SQLiteDB::Open(bind.file_name, options, false, input.GetContext().GetFileSystem());
	auto connection = input.GetContext().ConnectInTransaction();
	// the views are created in the default database, whatever database the caller uses
	connection.Execute("RESET search_path").Drain();
	for (auto &table_name : db.GetEntries("table")) {
		auto sql = std::string("CREATE ") + (bind.overwrite ? "OR REPLACE " : "") + "VIEW " +
		           RenderQuotedIdentifier(table_name) + " AS SELECT * FROM sqlite_scan(" +
		           utils::Literal(bind.file_name) + ", " + utils::Literal(table_name) + ")";
		try {
			connection.Execute(sql).Drain();
		} catch (std::exception &ex) {
			ThrowError(ErrorCode::CATALOG,
			           "Failed to create view '" + table_name + "': " + WithoutErrorType(ex.what()));
		}
	}
	auto stmt = db.Prepare("SELECT sql FROM sqlite_master WHERE type='view'");
	while (stmt.Step()) {
		try {
			connection.Execute(stmt.GetText(0)).Drain();
		} catch (std::exception &) {
			// a view in SQLite's dialect only
		}
	}
}

} // namespace

void RegisterSQLiteFunctions(Extension &extension, Factory &factory) {
	auto varchar = factory.ParseType("VARCHAR");
	auto any = factory.CreateType(LogicalTypeId::ANY);

	auto scan = CreateSQLiteScanFunction(factory);
	scan.SetName("sqlite_scan").SetBindCallback(SQLiteScanBind);
	scan.GetSignature()
	    .AddParameter("path", varchar, FunctionParameterKind::POSITIONAL_ONLY)
	    .AddParameter("table_name", varchar, FunctionParameterKind::POSITIONAL_ONLY);
	scan.GetDocs().SetDescription("Reads a table of a SQLite database file");
	extension.Register(scan);

	auto query = TableFunction::Create(factory);
	query.SetName("sqlite_query")
	    .SetBindCallback(SQLiteQueryBind)
	    .SetInitGlobalCallback(SQLiteScanInitGlobal)
	    .SetInitLocalCallback(SQLiteScanInitLocal)
	    .SetExecCallback(SQLiteScanExec)
	    .SetToStringCallback(SQLiteScanToString);
	query.GetSignature().AddParameter("database", varchar).AddParameter("sql", varchar).AddKwargs("options", any);
	query.GetDocs().SetDescription("Runs a query in an attached SQLite database");
	extension.Register(query);

	auto attach = TableFunction::Create(factory);
	attach.SetName("sqlite_attach")
	    .SetBindCallback(SQLiteAttachBind)
	    .SetInitGlobalCallback(SQLiteAttachInit)
	    .SetExecCallback(SQLiteAttachExec);
	attach.GetSignature()
	    .AddParameter("file_name", varchar)
	    .AddParameter("overwrite", factory.ParseType("BOOLEAN"), Value::Create(factory, false),
	                  FunctionParameterKind::NAMED_ONLY);
	attach.GetDocs().SetDescription("Creates a view for every table of a SQLite database file");
	extension.Register(attach);
}

} // namespace sqlite_scanner

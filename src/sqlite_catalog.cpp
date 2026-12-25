#include "sqlite_catalog.hpp"

#include "sqlite_pushdown.hpp"
#include "sqlite_scan.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <utility>

namespace sqlite_scanner {

namespace {

//! DuckDB writes LIKE and GLOB as operators that SQLite does not know
std::string RewriteOperators(const std::string &sql) {
	auto result = utils::Replace(sql, " !~~* ", " NOT LIKE ");
	result = utils::Replace(result, " !~~~ ", " NOT GLOB ");
	result = utils::Replace(result, " !~~ ", " NOT LIKE ");
	result = utils::Replace(result, " ~~* ", " LIKE ");
	result = utils::Replace(result, " ~~~ ", " GLOB ");
	result = utils::Replace(result, " ~~ ", " LIKE ");
	return result;
}

bool IsBareIdentifier(const std::string &text) {
	if (text.empty() || !(std::isalpha(static_cast<unsigned char>(text[0])) || text[0] == '_')) {
		return false;
	}
	for (auto c : text) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
			return false;
		}
	}
	for (auto keyword : {"null", "true", "false", "current_date", "current_time", "current_timestamp"}) {
		if (utils::CIEquals(text, keyword)) {
			return false;
		}
	}
	return true;
}

//! The default of a column in DuckDB's dialect, nothing if it has none DuckDB can use. SQLite reads an identifier in
//! a DEFAULT clause (e.g. DEFAULT "" or DEFAULT abc) as a string literal.
std::optional<std::string> ConvertDefault(Factory &factory, const std::string &sqlite_default,
                                          const LogicalType &type) {
	if (sqlite_default.empty()) {
		return std::nullopt;
	}
	std::optional<std::string> string_default;
	if (sqlite_default.size() >= 2 && sqlite_default.front() == '"' && sqlite_default.back() == '"') {
		string_default = utils::Replace(sqlite_default.substr(1, sqlite_default.size() - 2), "\"\"", "\"");
	} else if (IsBareIdentifier(sqlite_default)) {
		string_default = sqlite_default;
	}
	if (!string_default) {
		return sqlite_default;
	}
	try {
		Value::Create(factory, varchar_t(*string_default)).Cast(factory, type);
	} catch (std::exception &) {
		// e.g. DEFAULT "" in an INTEGER column, which SQLite stores as is: the column has no default for DuckDB
		return std::nullopt;
	}
	return utils::Literal(*string_default);
}

//! The query of a CREATE VIEW statement: what follows the first AS outside of quotes and parentheses
std::string ExtractViewQuery(const std::string &sql) {
	idx_t depth = 0;
	for (idx_t i = 0; i < sql.size(); i++) {
		auto c = sql[i];
		if (c == '\'' || c == '"' || c == '`' || c == '[') {
			auto close = c == '[' ? ']' : c;
			for (i++; i < sql.size() && sql[i] != close; i++) {
			}
			continue;
		}
		if (c == '(') {
			depth++;
		} else if (c == ')') {
			depth--;
		} else if (depth == 0 && (c == 'a' || c == 'A') && i + 2 < sql.size() &&
		           (sql[i + 1] == 's' || sql[i + 1] == 'S') && i > 0 &&
		           std::isspace(static_cast<unsigned char>(sql[i - 1])) &&
		           std::isspace(static_cast<unsigned char>(sql[i + 2]))) {
			return sql.substr(i + 3);
		}
	}
	ThrowError(ErrorCode::BINDER, "Failed to create view from SQL string - \"" + sql +
	                                  "\" - statement did not contain a single CREATE VIEW statement");
}

//! The names of a list of columns as DuckDB writes them, e.g. `a, "b c")`, up to the closing parenthesis
std::vector<std::string> ParseColumnList(const std::string &text) {
	std::vector<std::string> result;
	std::string current;
	for (idx_t i = 0; i < text.size(); i++) {
		auto c = text[i];
		if (c == '"') {
			for (i++; i < text.size(); i++) {
				if (text[i] == '"') {
					if (i + 1 < text.size() && text[i + 1] == '"') {
						current += '"';
						i++;
						continue;
					}
					break;
				}
				current += text[i];
			}
		} else if (c == ',' || c == ')') {
			result.push_back(current);
			current.clear();
			if (c == ')') {
				break;
			}
		} else if (!std::isspace(static_cast<unsigned char>(c))) {
			current += c;
		}
	}
	return result;
}

SQLiteTransaction &Transaction(detail::VirtualCatalogInput &input) {
	auto &transaction = input.GetTransaction().Cast<SQLiteTransaction>();
	transaction.Connect(input.GetContext());
	return transaction;
}

std::string LogicalTypeName(const LogicalType &type) {
	return type.ToText();
}

class SQLiteModification final : public VirtualTableModification {
public:
	SQLiteModification(SQLiteDB &db, const std::string &sql, VirtualTableEntry::Modification kind,
	                   std::vector<LogicalTypeId> types, std::vector<SQLiteColumnKind> returning_kinds,
	                   bool check_types)
	    : stmt(db.Prepare(sql)), kind(kind), types(std::move(types)), returning_kinds(std::move(returning_kinds)),
	      check_types(check_types) {
	}

	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		std::vector<VectorView> views;
		for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
			auto vec = chunk.GetVector(i);
			vec.Flatten();
			views.push_back(vec.GetView());
		}
		std::vector<Vector> returned;
		idx_t returned_count = 0;
		if (!returning_kinds.empty()) {
			auto returning = input.GetReturningChunk();
			for (idx_t c = 0; c < returning.GetVectorCount(); c++) {
				returned.push_back(returning.GetVector(c));
				returned.back().SetSize(returning.GetCapacity());
			}
		}
		auto &factory = input.GetContext().GetFactory();
		for (idx_t r = 0; r < chunk.GetRowCount(); r++) {
			for (idx_t c = 0; c < types.size(); c++) {
				BindColumn(views[c], c, r, types[c]);
			}
			if (kind != VirtualTableEntry::Modification::INSERT_ROWS) {
				// the row id follows the written columns
				BindColumn(views[types.size()], types.size(), r, LogicalTypeId::BIGINT);
			}
			while (stmt.Step()) {
				// the rows of RETURNING
				for (idx_t c = 0; c < returned.size(); c++) {
					ReadColumnValue(factory, stmt.stmt, static_cast<int>(c), returning_kinds[c], check_types,
					                returned[c], returned_count);
				}
				returned_count++;
			}
			stmt.Reset();
		}
		for (auto &vec : returned) {
			vec.SetSize(returned_count);
		}
	}

private:
	void BindColumn(const VectorView &view, idx_t c, idx_t r, LogicalTypeId type) {
		if (!view.IsValid(r)) {
			stmt.BindNull(c);
			return;
		}
		auto index = view.SelAt(r);
		switch (type) {
		case LogicalTypeId::BIGINT:
			stmt.BindInt64(c, view.Data<int64_t>()[index]);
			break;
		case LogicalTypeId::DOUBLE:
			stmt.BindDouble(c, view.Data<double>()[index]);
			break;
		case LogicalTypeId::BLOB:
			stmt.BindBlob(c, view.Data<blob_t>()[index].view());
			break;
		default:
			stmt.BindText(c, view.Data<varchar_t>()[index].view());
			break;
		}
	}

	SQLiteStatement stmt;
	VirtualTableEntry::Modification kind;
	std::vector<LogicalTypeId> types;
	//! The columns of the rows the statement returns, empty without RETURNING
	std::vector<SQLiteColumnKind> returning_kinds;
	bool check_types;
};

} // namespace

//===--------------------------------------------------------------------===//
// SQLiteTransaction
//===--------------------------------------------------------------------===//
SQLiteTransaction::SQLiteTransaction(SQLiteDatabase &database, bool read_only)
    : database(database), read_only(read_only) {
}

SQLiteTransaction::~SQLiteTransaction() {
	// the entries can refer to the connection: drop them first
	entries.clear();
	owned_entries.clear();
	if (db && database.InMemory()) {
		database.ReleaseInMemoryDatabase();
	}
}

void SQLiteTransaction::Connect(Context &context) {
	std::lock_guard<std::mutex> guard(lock);
	if (db) {
		return;
	}
	if (database.InMemory()) {
		db = &database.AcquireInMemoryDatabase();
	} else if (database.IsRemote()) {
		// the file system of the context reads the database for as long as the connection of the context
		owned_db = SQLiteDB::OpenRemote(database.GetPath(), context.GetFileSystem(), true);
		db = &owned_db;
	} else {
		owned_db = SQLiteDB::Open(database.GetPath(), database.GetOptions(), true);
		db = &owned_db;
	}
	db->Execute("BEGIN TRANSACTION");
	started = true;
}

SQLiteDB &SQLiteTransaction::GetDB() {
	{
		std::lock_guard<std::mutex> guard(lock);
		if (db) {
			return *db;
		}
	}
	if (database.IsRemote()) {
		ThrowError(ErrorCode::INTERNAL, "The transaction on remote SQLite database \"" + database.GetName() +
		                                    "\" is used before it connected");
	}
	// a local database needs no context to open
	std::lock_guard<std::mutex> guard(lock);
	if (!db) {
		if (database.InMemory()) {
			db = &database.AcquireInMemoryDatabase();
		} else {
			owned_db = SQLiteDB::Open(database.GetPath(), database.GetOptions(), true);
			db = &owned_db;
		}
		db->Execute("BEGIN TRANSACTION");
		started = true;
	}
	return *db;
}

void SQLiteTransaction::Commit(Context &) {
	if (started) {
		started = false;
		db->Execute("COMMIT");
	}
}

void SQLiteTransaction::Rollback(Context &) {
	if (started) {
		started = false;
		db->Execute("ROLLBACK");
	}
}

VirtualCatalogEntry &SQLiteTransaction::Keep(std::unique_ptr<VirtualCatalogEntry> entry) {
	std::lock_guard<std::mutex> guard(lock);
	owned_entries.push_back(std::move(entry));
	return *owned_entries.back();
}

void SQLiteTransaction::ClearEntry(const std::string &name) {
	std::lock_guard<std::mutex> guard(lock);
	entries.erase(utils::Lower(name));
}

void SQLiteTransaction::ClearEntries() {
	std::lock_guard<std::mutex> guard(lock);
	entries.clear();
}

namespace {

//! Marks an entry as being built on this thread. Binding the query of a view can look up its own entry again, e.g. to
//! list the tables for the error of a table it does not find: that nested lookup does not find the entry.
class EntryBuildGuard {
public:
	EntryBuildGuard(const SQLiteTransaction &transaction, const std::string &key)
	    : entry(&transaction, key), acquired(Building().insert(entry).second) {
	}
	~EntryBuildGuard() {
		if (acquired) {
			Building().erase(entry);
		}
	}
	EntryBuildGuard(const EntryBuildGuard &) = delete;
	EntryBuildGuard &operator=(const EntryBuildGuard &) = delete;

	bool Acquired() const {
		return acquired;
	}

private:
	using BuildingEntry = std::pair<const SQLiteTransaction *, std::string>;

	static std::set<BuildingEntry> &Building() {
		thread_local std::set<BuildingEntry> building;
		return building;
	}

private:
	BuildingEntry entry;
	bool acquired;
};

//! The cached entry, unless it is in the other namespace: tables and views share one, indexes have their own
VirtualCatalogEntry *InNamespace(VirtualCatalogEntry *entry, bool expect_index) {
	bool is_index = dynamic_cast<VirtualIndexEntry *>(entry) != nullptr;
	return is_index == expect_index ? entry : nullptr;
}

} // namespace

VirtualCatalogEntry *SQLiteTransaction::GetEntry(Context &context, const std::string &name, const char *expected_type) {
	Connect(context);
	auto key = utils::Lower(name);
	bool expect_index = std::string(expected_type) == "index";
	{
		std::lock_guard<std::mutex> guard(lock);
		auto entry = entries.find(key);
		if (entry != entries.end()) {
			return InNamespace(entry->second, expect_index);
		}
	}
	std::string type;
	std::string stored_name;
	if (!GetDB().GetEntry(name, type, stored_name)) {
		return nullptr;
	}
	bool is_index = type == "index";
	if (is_index != expect_index) {
		// tables and views share a namespace, indexes have their own
		return nullptr;
	}
	EntryBuildGuard build_guard(*this, key);
	if (!build_guard.Acquired()) {
		return nullptr;
	}
	auto built = BuildEntry(context, type, stored_name);
	std::lock_guard<std::mutex> guard(lock);
	auto entry = entries.find(key);
	if (entry != entries.end()) {
		// another thread built it in the meantime
		return InNamespace(entry->second, expect_index);
	}
	owned_entries.push_back(std::move(built));
	entries[key] = owned_entries.back().get();
	return owned_entries.back().get();
}

std::unique_ptr<VirtualCatalogEntry> SQLiteTransaction::BuildEntry(Context &context, const std::string &type,
                                                                   const std::string &name) {
	auto &factory = context.GetFactory();
	auto &schema = database.GetMainSchema();
	auto &sqlite_db = GetDB();
	if (type == "table") {
		bool all_varchar = AllVarcharSetting(context);
		auto info = sqlite_db.GetTableInfo(name, database.IsUTF8(sqlite_db), all_varchar);
		// an INTEGER PRIMARY KEY is the row id: SQLite assigns it when an INSERT leaves it out
		idx_t primary_key_count = 0;
		for (auto &column : info.columns) {
			primary_key_count += column.primary_key > 0 ? 1 : 0;
		}
		//! How the default of a column is handed to DuckDB
		enum class DefaultMode : uint8_t { DUCKDB, REMOTE, REMOTE_WITHOUT_TEXT };
		auto build = [&](const std::vector<DefaultMode> &modes) {
			VirtualTableInfo table_info(info.name);
			std::vector<std::pair<int, idx_t>> primary_key;
			for (idx_t i = 0; i < info.columns.size(); i++) {
				auto &column = info.columns[i];
				auto column_type = factory.ParseType(utils::KindToTypeName(column.kind));
				std::optional<std::string> column_default;
				if (modes[i] == DefaultMode::DUCKDB) {
					column_default = ConvertDefault(factory, column.sqlite_default, column_type);
				} else if (modes[i] == DefaultMode::REMOTE) {
					column_default = column.sqlite_default;
				}
				table_info.AddColumn(column.name, std::move(column_type));
				if (column.not_null) {
					table_info.SetColumnNotNull(i);
				}
				if (column_default) {
					table_info.SetColumnDefault(i, *column_default);
				}
				bool rowid_key = primary_key_count == 1 && column.integer_primary_key && column.primary_key > 0;
				if (rowid_key || modes[i] != DefaultMode::DUCKDB) {
					// SQLite fills in the column when an INSERT leaves it out
					table_info.SetColumnValue(i, VirtualTableInfo::ColumnValue::REMOTE_DEFAULT);
				}
				if (column.primary_key > 0) {
					primary_key.emplace_back(column.primary_key, i);
				}
			}
			std::sort(primary_key.begin(), primary_key.end());
			if (!primary_key.empty()) {
				std::string key_columns;
				for (auto &key : primary_key) {
					key_columns +=
					    (key_columns.empty() ? "" : ", ") + utils::WriteOptionallyQuoted(info.columns[key.second].name);
				}
				table_info.AddConstraint("PRIMARY KEY (" + key_columns + ")");
			}
			if (!info.rowid_name.empty()) {
				table_info.SetRowId();
			}
			table_info.SetScanFunction(database.GetScanFunction());
			return std::make_unique<SQLiteTable>(schema, table_info, info, all_varchar);
		};
		std::vector<DefaultMode> modes(info.columns.size(), DefaultMode::DUCKDB);
		try {
			return build(modes);
		} catch (std::exception &) {
		}
		// a default that DuckDB cannot parse, e.g. one written in SQLite's dialect only: SQLite fills in that column
		for (idx_t i = 0; i < info.columns.size(); i++) {
			if (info.columns[i].sqlite_default.empty()) {
				continue;
			}
			std::vector<DefaultMode> probe(info.columns.size(), DefaultMode::REMOTE_WITHOUT_TEXT);
			probe[i] = DefaultMode::DUCKDB;
			try {
				build(probe);
			} catch (std::exception &) {
				modes[i] = DefaultMode::REMOTE;
			}
		}
		try {
			return build(modes);
		} catch (std::exception &) {
		}
		for (auto &mode : modes) {
			mode = mode == DefaultMode::REMOTE ? DefaultMode::REMOTE_WITHOUT_TEXT : mode;
		}
		return build(modes);
	}
	if (type == "view") {
		auto sql = sqlite_db.GetViewSQL(name);
		try {
			auto view = std::make_unique<VirtualViewEntry>(schema, VirtualViewInfo::FromSQL(sql));
			// the view can use what only SQLite has, e.g. its functions: check that DuckDB can bind its query
			auto connection = context.ConnectInTransaction();
			connection
			    .Execute("SET search_path = " + utils::Literal(RenderQuotedIdentifier(database.GetName()) + ".main"))
			    .Drain();
			auto statements = connection.ParseSQL(ExtractViewQuery(sql));
			connection.Bind(statements.Next());
			return std::move(view);
		} catch (std::exception &) {
			// the view is not written in DuckDB's dialect: SQLite runs its query
			auto query = ExtractViewQuery(sql);
			VirtualViewInfo view_info(name, "SELECT * FROM sqlite_query(" + utils::Literal(database.GetName()) + ", " +
			                                    utils::Literal(query) + ")");
			return std::make_unique<VirtualViewEntry>(schema, view_info);
		}
	}
	std::string sql;
	std::string table_name;
	sqlite_db.GetIndexInfo(name, sql, table_name);
	if (sql.empty()) {
		ThrowError(ErrorCode::CATALOG, "SQLite index \"" + name + "\" is an automatic index without SQL");
	}
	auto table = GetEntry(context, table_name, "table");
	if (!table) {
		ThrowError(ErrorCode::CATALOG, "Table \"" + table_name + "\" of SQLite index \"" + name + "\" not found");
	}
	return std::make_unique<VirtualIndexEntry>(table->Cast<SQLiteTable>(), sql);
}

//===--------------------------------------------------------------------===//
// SQLiteSchema
//===--------------------------------------------------------------------===//
SQLiteSchema::SQLiteSchema(SQLiteDatabase &database) : VirtualSchemaEntry(database, "main") {
}

VirtualCatalogEntry *SQLiteSchema::FindTable(TableFindInput &input) {
	auto &transaction = Transaction(input);
	return transaction.GetEntry(input.GetContext(), std::string(input.GetName()), "table");
}

void SQLiteSchema::ListTables(TableListInput &input) {
	auto &transaction = Transaction(input);
	for (auto type : {"table", "view"}) {
		for (auto &name : transaction.GetDB().GetEntries(type)) {
			auto entry = transaction.GetEntry(input.GetContext(), name, type);
			if (entry) {
				input.Add(*entry);
			}
		}
	}
}

//! A constraint, with the columns of a PRIMARY KEY or UNIQUE quoted for SQLite
static std::string QuoteKeyColumns(const std::string &constraint) {
	for (auto prefix : {"PRIMARY KEY(", "UNIQUE("}) {
		std::string key(prefix);
		if (constraint.rfind(key, 0) == 0) {
			std::string result = key;
			auto columns = ParseColumnList(constraint.substr(key.size()));
			for (idx_t i = 0; i < columns.size(); i++) {
				result += (i == 0 ? "" : ", ") + utils::WriteOptionallyQuoted(columns[i]);
			}
			return result + ")";
		}
	}
	return RewriteOperators(constraint);
}

namespace {

//! Executes a CREATE statement; one SQLite cannot prepare is declined, so that COPY FROM DATABASE can skip it
void ExecuteCreate(SQLiteDB &db, const std::string &sql) {
	SQLiteStatement stmt;
	if (!db.TryPrepare(sql, stmt)) {
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Failed to execute query: " + db.GetErrorMessage());
	}
	stmt.Close();
	db.Execute(sql);
}

} // namespace

VirtualTableEntry &SQLiteSchema::CreateTable(TableCreateInput &input) {
	auto &transaction = Transaction(input);
	auto name = std::string(input.GetName());
	// DuckDB makes the columns of a primary key NOT NULL; SQLite accepts NULL in them, as the original tables do
	std::vector<std::string> primary_key_columns;
	for (idx_t i = 0; i < input.GetConstraintCount(); i++) {
		auto constraint = std::string(input.GetConstraint(i));
		if (constraint.rfind("PRIMARY KEY(", 0) == 0) {
			primary_key_columns = ParseColumnList(constraint.substr(std::string("PRIMARY KEY(").size()));
		}
	}
	std::string sql = "CREATE TABLE " + utils::WriteOptionallyQuoted(name) + "(";
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto column_name = std::string(input.GetColumnName(i));
		bool in_primary_key =
		    std::find(primary_key_columns.begin(), primary_key_columns.end(), column_name) != primary_key_columns.end();
		sql += i == 0 ? "" : ", ";
		sql += utils::WriteOptionallyQuoted(std::string(input.GetColumnName(i)));
		auto column_type = input.GetColumnType(i);
		if (column_type.GetTypeId() != LogicalTypeId::ANY) {
			sql += " " + utils::ToSQLiteTypeName(column_type);
		}
		auto generated = input.GetColumnGenerated(i);
		if (generated) {
			sql += " GENERATED ALWAYS AS (" + RewriteOperators(std::string(*generated)) + ")";
		}
		auto column_default = input.GetColumnDefault(i);
		if (column_default) {
			sql += " DEFAULT (" + RewriteOperators(std::string(*column_default)) + ")";
		}
		if (input.IsColumnNotNull(i) && !in_primary_key) {
			sql += " NOT NULL";
		}
	}
	for (idx_t i = 0; i < input.GetConstraintCount(); i++) {
		sql += ", " + QuoteKeyColumns(std::string(input.GetConstraint(i)));
	}
	sql += ")";
	ExecuteCreate(transaction.GetDB(), sql);
	transaction.ClearEntry(name);
	auto entry = transaction.GetEntry(input.GetContext(), name, "table");
	return entry->Cast<SQLiteTable>();
}

VirtualViewEntry &SQLiteSchema::CreateView(ViewCreateInput &input) {
	auto &transaction = Transaction(input);
	auto name = std::string(input.GetName());
	std::string sql = "CREATE VIEW " + utils::WriteOptionallyQuoted(name) + " ";
	if (input.GetColumnAliasCount() > 0) {
		sql += "(";
		for (idx_t i = 0; i < input.GetColumnAliasCount(); i++) {
			sql += (i == 0 ? "" : ", ") + utils::WriteOptionallyQuoted(std::string(input.GetColumnAlias(i)));
		}
		sql += ") ";
	}
	sql += "AS " + RewriteOperators(std::string(input.GetQuery()));
	ExecuteCreate(transaction.GetDB(), sql);
	transaction.ClearEntry(name);
	auto entry = transaction.GetEntry(input.GetContext(), name, "view");
	return entry->Cast<VirtualViewEntry>();
}

void SQLiteSchema::DropTable(VirtualTableEntry &table, TableDropInput &input) {
	auto &transaction = Transaction(input);
	auto name = std::string(table.GetName());
	transaction.GetDB().Execute("DROP TABLE " + utils::WriteOptionallyQuoted(name));
	transaction.ClearEntry(name);
}

void SQLiteSchema::DropView(VirtualViewEntry &view, ViewDropInput &input) {
	auto &transaction = Transaction(input);
	auto name = std::string(view.GetName());
	transaction.GetDB().Execute("DROP VIEW " + utils::WriteOptionallyQuoted(name));
	transaction.ClearEntry(name);
}

VirtualIndexEntry *SQLiteSchema::FindIndex(IndexFindInput &input) {
	auto &transaction = Transaction(input);
	auto entry = transaction.GetEntry(input.GetContext(), std::string(input.GetName()), "index");
	return entry ? &entry->Cast<VirtualIndexEntry>() : nullptr;
}

void SQLiteSchema::ListIndexes(IndexListInput &input) {
	auto &transaction = Transaction(input);
	for (auto &name : transaction.GetDB().GetEntries("index")) {
		VirtualCatalogEntry *entry;
		try {
			entry = transaction.GetEntry(input.GetContext(), name, "index");
		} catch (std::exception &) {
			// an index DuckDB cannot represent, e.g. a partial index or one on a function SQLite has only
			continue;
		}
		if (entry) {
			input.Add(entry->Cast<VirtualIndexEntry>());
		}
	}
}

VirtualIndexEntry *SQLiteSchema::CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) {
	auto &transaction = Transaction(input);
	auto name = std::string(input.GetName());
	std::string sql = std::string("CREATE ") + (input.IsUnique() ? "UNIQUE " : "") + "INDEX " +
	                  utils::WriteOptionallyQuoted(name) + " ON " +
	                  utils::WriteOptionallyQuoted(std::string(table.GetName())) + "(";
	for (idx_t i = 0; i < input.GetExpressionCount(); i++) {
		sql += (i == 0 ? "" : ", ") + RewriteOperators(std::string(input.GetExpression(i)));
	}
	sql += ")";
	ExecuteCreate(transaction.GetDB(), sql);
	transaction.ClearEntry(name);
	try {
		auto entry = transaction.GetEntry(input.GetContext(), name, "index");
		return entry ? &entry->Cast<VirtualIndexEntry>() : nullptr;
	} catch (std::exception &) {
		return nullptr;
	}
}

void SQLiteSchema::DropIndex(VirtualIndexEntry &index, IndexDropInput &input) {
	auto &transaction = Transaction(input);
	auto name = std::string(index.GetName());
	transaction.GetDB().Execute("DROP INDEX " + utils::WriteOptionallyQuoted(name));
	transaction.ClearEntry(name);
}

//===--------------------------------------------------------------------===//
// SQLiteTable
//===--------------------------------------------------------------------===//
SQLiteTable::SQLiteTable(SQLiteSchema &schema, const VirtualTableInfo &info, SQLiteTableInfo table_info_p,
                         bool all_varchar)
    : VirtualTableEntry(schema, info), table_info(std::move(table_info_p)), all_varchar(all_varchar) {
}

void SQLiteTable::BindScan(ScanBindInput &input) {
	auto &transaction = Transaction(input);
	auto &database = transaction.GetDatabase();
	SQLiteScanBindData bind;
	bind.mode = SQLiteScanBindData::Mode::TABLE;
	bind.database_name = database.GetName();
	bind.table_name = table_info.name;
	for (auto &column : table_info.columns) {
		bind.names.push_back(column.name);
		bind.kinds.push_back(column.kind);
		bind.utf8_text_affinity.push_back(column.utf8_text_affinity);
	}
	bind.rowid_name = table_info.rowid_name;
	bind.all_varchar = all_varchar;
	SQLiteRowIdRange range;
	if (transaction.GetDB().GetRowIdRange(table_info.name, table_info.rowid_name, range)) {
		input.SetCardinality(static_cast<idx_t>(range.max_rowid - range.min_rowid), false);
		// the scan runs in parallel when it reads through connections of its own, decided when it starts
		bind.row_id_range = range;
	} else {
		input.SetCardinality(10000, false);
	}
	input.SetBindData<SQLiteScanBindData>(std::move(bind));
}

std::optional<idx_t> SQLiteTable::GetCardinality(CardinalityInput &input) {
	// the range of the row ids, read from the row id b-tree like the scan reads it
	auto &transaction = Transaction(input);
	SQLiteRowIdRange range;
	if (transaction.GetDB().GetRowIdRange(table_info.name, table_info.rowid_name, range)) {
		return static_cast<idx_t>(range.max_rowid - range.min_rowid);
	}
	return 10000;
}

std::unique_ptr<VirtualTableModification> SQLiteTable::BeginModification(ModifyBeginInput &input) {
	auto &transaction = Transaction(input);
	auto &factory = input.GetContext().GetFactory();
	auto kind = input.GetKind();
	auto table = utils::WriteOptionallyQuoted(table_info.name);
	std::vector<LogicalTypeId> types;
	std::vector<std::string> columns;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto column = input.GetColumnIndex(i);
		auto type = factory.ParseType(utils::ToSQLiteTypeName(GetColumnType(column)));
		types.push_back(type.GetTypeId());
		input.SetColumnType(i, type);
		columns.push_back(utils::WriteOptionallyQuoted(std::string(GetColumnName(column))));
	}
	if (kind != Modification::INSERT_ROWS && table_info.rowid_name.empty()) {
		ThrowError(ErrorCode::BINDER, "Cannot address the rows of SQLite table \"" + table_info.name +
		                                  "\": columns named rowid, _rowid_ and oid hide its row id");
	}
	if (kind != Modification::INSERT_ROWS) {
		auto current = transaction.GetDB().GetTableInfo(table_info.name, true, true);
		if (current.rowid_name != table_info.rowid_name) {
			ThrowError(ErrorCode::TRANSACTION,
			           "Cannot update or delete rows of SQLite table \"" + table_info.name +
			               "\": its columns were changed in SQLite directly in this transaction");
		}
	}
	std::string sql;
	switch (kind) {
	case Modification::INSERT_ROWS: {
		std::string values;
		sql = "INSERT INTO " + table + " (";
		for (idx_t i = 0; i < columns.size(); i++) {
			sql += (i == 0 ? "" : ", ") + columns[i];
			values += i == 0 ? "?" : ", ?";
		}
		sql += ") VALUES (" + values + ")";
		break;
	}
	case Modification::UPDATE_ROWS:
		sql = "UPDATE " + table + " SET ";
		for (idx_t i = 0; i < columns.size(); i++) {
			sql += (i == 0 ? "" : ", ") + columns[i] + " = ?";
		}
		sql += " WHERE " + table_info.rowid_name + " = ?";
		break;
	default:
		sql = "DELETE FROM " + table + " WHERE " + table_info.rowid_name + " = ?";
		break;
	}
	std::vector<SQLiteColumnKind> returning_kinds;
	if (input.IsReturning()) {
		std::string returning;
		for (auto &column : table_info.columns) {
			returning += (returning.empty() ? "" : ", ") + utils::WriteOptionallyQuoted(column.name);
			returning_kinds.push_back(column.kind);
		}
		if (kind == Modification::DELETE_ROWS && !table_info.rowid_name.empty()) {
			returning += ", " + table_info.rowid_name;
			returning_kinds.push_back(SQLiteColumnKind::BIGINT);
		}
		sql += " RETURNING " + returning;
	}
	return std::make_unique<SQLiteModification>(transaction.GetDB(), sql, kind, std::move(types),
	                                            std::move(returning_kinds), !all_varchar);
}

void SQLiteSchema::AlterTable(VirtualTableEntry &table_entry, TableAlterInput &input) {
	auto &transaction = Transaction(input);
	auto &table_info = table_entry.Cast<SQLiteTable>().GetInfo();
	auto table = utils::WriteOptionallyQuoted(table_info.name);
	auto kind = input.GetKind();
	if (kind != Alteration::RENAME_TABLE && kind != Alteration::RENAME_COLUMN && kind != Alteration::ADD_COLUMN &&
	    kind != Alteration::DROP_COLUMN) {
		ThrowError(ErrorCode::BINDER, "Unsupported ALTER TABLE type - SQLite tables only support RENAME TABLE, "
		                              "RENAME COLUMN, ADD COLUMN and DROP COLUMN");
	}
	auto new_name = kind == Alteration::DROP_COLUMN ? std::string() : std::string(input.GetNewName());
	std::string sql = "ALTER TABLE " + table;
	switch (kind) {
	case Alteration::RENAME_TABLE:
		sql += " RENAME TO " + utils::WriteOptionallyQuoted(new_name);
		break;
	case Alteration::RENAME_COLUMN:
		sql += " RENAME COLUMN " + utils::WriteOptionallyQuoted(std::string(input.GetColumnName())) + " TO " +
		       utils::WriteOptionallyQuoted(new_name);
		break;
	case Alteration::ADD_COLUMN:
		sql += " ADD COLUMN " + utils::WriteOptionallyQuoted(new_name) + " " + LogicalTypeName(input.GetColumnType());
		break;
	case Alteration::DROP_COLUMN:
		sql += " DROP COLUMN " + utils::WriteOptionallyQuoted(std::string(input.GetColumnName()));
		break;
	default:
		break;
	}
	transaction.GetDB().Execute(sql);
	transaction.ClearEntry(table_info.name);
	if (input.GetKind() == Alteration::RENAME_TABLE) {
		transaction.ClearEntry(new_name);
	}
}

//===--------------------------------------------------------------------===//
// SQLiteDatabase
//===--------------------------------------------------------------------===//
SQLiteDatabase::SQLiteDatabase(VirtualCatalog::AttachInput &input)
    : VirtualDatabase(input), name(input.GetName()), path(input.GetPath()), in_memory(path == ":memory:"),
      scan_function(*this, CreateSQLiteScanFunction(input.GetContext().GetFactory())), main_schema(*this) {
	options.read_only = input.IsReadOnly();
	auto busy_timeout = input.GetOption("busy_timeout");
	if (busy_timeout) {
		options.busy_timeout = busy_timeout->Get<uint64_t>();
	}
	auto journal_mode = input.GetOption("journal_mode");
	if (journal_mode) {
		options.journal_mode = SQLiteOpenOptions::ParseJournalMode(journal_mode->ToText());
	}
	auto synchronous = input.GetOption("synchronous");
	if (synchronous) {
		options.synchronous = SQLiteOpenOptions::ParseSynchronous(synchronous->ToText());
	}
	auto &context = input.GetContext();
	options.keep_database_open = BooleanSetting(context, "sqlite_keep_database_open");
	remote = !in_memory && context.GetFileSystem().IsRemote(path);
	if (remote) {
		// read through DuckDB's file system, which checks the file access settings itself
		options.read_only = true;
		options.keep_database_open = false;
	} else if (!in_memory) {
		// native SQLite opens the file itself: DuckDB's file system checks the file access settings
		context.GetFileSystem().Exists(path);
	}
	if (BooleanSetting(context, "sqlite_enable_remote_pushdown")) {
		// also offers INSERT, UPDATE and DELETE: those the extension does not take run through the catalog
		input.EnableStatementPushdown();
	}
	if (in_memory) {
		in_memory_db = SQLiteDB::Open(path, options, true);
	} else if (options.keep_database_open) {
		// a handle that has read from the database keeps the others from removing the WAL when they close
		anchor_db = SQLiteDB::Open(path, options, true);
		anchor_db.Execute("SELECT 1 FROM sqlite_master LIMIT 1");
	}
}

SQLiteDatabase::~SQLiteDatabase() {
}

std::unique_ptr<VirtualCatalogTransaction> SQLiteDatabase::BeginTransaction(BeginTransactionInput &input) {
	return std::make_unique<SQLiteTransaction>(*this, input.IsReadOnly());
}

VirtualSchemaEntry *SQLiteDatabase::FindSchema(SchemaFindInput &input) {
	if (utils::CIEquals(input.GetName(), "main")) {
		return &main_schema;
	}
	return nullptr;
}

void SQLiteDatabase::ListSchemas(SchemaListInput &input) {
	input.Add(main_schema);
}

VirtualSchemaEntry &SQLiteDatabase::CreateSchema(SchemaCreateInput &) {
	ThrowError(ErrorCode::NOT_IMPLEMENTED, "SQLite databases do not support creating new schemas");
}

void SQLiteDatabase::DropSchema(VirtualSchemaEntry &, SchemaDropInput &) {
	ThrowError(ErrorCode::BINDER, "SQLite databases do not support dropping schemas");
}

void SQLiteDatabase::PushdownQuery(QueryPushdownInput &input) {
	if (input.GetKind() != QueryPushdownInput::Kind::QUERY) {
		// CREATE, DROP and ALTER run through the catalog callbacks
		return;
	}
	auto &context = input.GetContext();
	if (AllVarcharSetting(context)) {
		// the columns are read as VARCHAR, while SQLite computes with the values as they are stored
		return;
	}
	auto &transaction = Transaction(input);
	auto &db = transaction.GetDB();
	if (!IsUTF8(db)) {
		// SQLite orders the strings of other encodings by their UTF-16 bytes
		return;
	}
	PushdownTranslation translation;
	std::string reason;
	if (!TranslatePushdownQuery(context, transaction, input.GetQuery(), translation, reason)) {
		if (SQLiteDB::PrintQueries()) {
			fprintf(stderr, "Remote pushdown: executing in DuckDB, %s\n", reason.c_str());
		}
		return;
	}
	auto &sql = translation.sql;
	if (translation.modifies && options.read_only) {
		// DuckDB reports that the database is read-only
		return;
	}
	if (!translation.modifies && input.GetColumnCount() == 0) {
		// a query DuckDB cannot bind: it reports the error
		return;
	}
	SQLiteStatement stmt;
	if (!db.TryPrepare(sql, stmt)) {
		if (SQLiteDB::PrintQueries()) {
			fprintf(stderr, "Remote pushdown: executing in DuckDB, SQLite cannot prepare %s\n", sql.c_str());
		}
		return;
	}
	stmt.Close();
	auto &factory = context.GetFactory();
	auto text = [&](const std::string &value) {
		return Value::Create(factory, duckdb::cxx::varchar_t(value));
	};
	input.SetFunctionName("sqlite_query");
	input.AddArgument(text(name));
	input.AddArgument(text(sql));
	if (!translation.modifies) {
		std::vector<Value> types;
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			types.push_back(text(input.GetColumnType(i).ToText()));
		}
		input.AddNamedArgument("column_types", Value::CreateList(factory, types));
		return;
	}
	if (translation.returning_types.empty()) {
		// the result is the number of changed rows, as for DuckDB's own INSERT, UPDATE and DELETE
		input.AddNamedArgument("return_changed_rows", Value::Create(factory, true));
		return;
	}
	std::vector<Value> types;
	std::vector<Value> names;
	for (idx_t i = 0; i < translation.returning_types.size(); i++) {
		types.push_back(text(translation.returning_types[i]));
		names.push_back(text(translation.returning_names[i]));
	}
	input.AddNamedArgument("column_types", Value::CreateList(factory, types));
	input.AddNamedArgument("column_names", Value::CreateList(factory, names));
	input.AddNamedArgument("modifies_database", Value::Create(factory, true));
}

SQLiteDB &SQLiteDatabase::AcquireInMemoryDatabase() {
	std::lock_guard<std::mutex> guard(lock);
	if (in_memory_active) {
		ThrowError(ErrorCode::TRANSACTION,
		           "Only a single transaction can be active on an in-memory SQLite database at a time");
	}
	in_memory_active = true;
	return in_memory_db;
}

void SQLiteDatabase::ReleaseInMemoryDatabase() {
	std::lock_guard<std::mutex> guard(lock);
	in_memory_active = false;
}

bool SQLiteDatabase::IsUTF8(SQLiteDB &db) {
	{
		std::lock_guard<std::mutex> guard(lock);
		if (utf8 >= 0) {
			return utf8 == 1;
		}
	}
	auto result = db.IsUTF8();
	std::lock_guard<std::mutex> guard(lock);
	utf8 = result ? 1 : 0;
	return result;
}

SQLiteTransaction &SQLiteDatabase::GetTransaction(Context &context, const std::string &database_name, bool modifies) {
	auto database = VirtualCatalog::FindDatabase(context, SQLITE_CATALOG_TYPE, database_name);
	if (!database) {
		ThrowError(ErrorCode::BINDER, "Attached SQLite database \"" + database_name + "\" not found");
	}
	auto &transaction = database->GetTransaction(context, modifies).Cast<SQLiteTransaction>();
	transaction.Connect(context);
	return transaction;
}

} // namespace sqlite_scanner

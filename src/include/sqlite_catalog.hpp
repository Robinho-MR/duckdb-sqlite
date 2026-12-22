//===----------------------------------------------------------------------===//
//                         DuckDB
//
// sqlite_catalog.hpp
//
// SQLite databases attached with ATTACH ... (TYPE sqlite), as a virtual
// catalog of the stable C++ API.
//===----------------------------------------------------------------------===//

#pragma once

#include "sqlite_db.hpp"

#include <map>
#include <memory>
#include <mutex>

namespace sqlite_scanner {

using namespace duckdb::cxx;

//! The name the virtual catalog is registered under, as ATTACH ... (TYPE sqlite) resolves it
constexpr const char *SQLITE_CATALOG_TYPE = "sqlite_scanner";

class SQLiteDatabase;
class SQLiteSchema;

class SQLiteTransaction final : public VirtualCatalogTransaction {
public:
	SQLiteTransaction(SQLiteDatabase &database, bool read_only);
	~SQLiteTransaction() override;

	void Commit(Context &context) override;
	void Rollback(Context &context) override;

	//! The connection of the transaction, opened and begun on first use
	//! Opens the connection of the transaction, unless it is open. A remote database is read through the file system
	//! of the context, which can read it for as long as the connection of the context
	void Connect(Context &context);
	//! The connection of the transaction, opened first for a local database
	SQLiteDB &GetDB();
	SQLiteDatabase &GetDatabase() {
		return database;
	}

	//! The table, view or index of the given name, built on first use and kept for the transaction
	VirtualCatalogEntry *GetEntry(Context &context, const std::string &name, const char *expected_type);
	//! Forgets the entry of a name: the next lookup builds it anew. The entry stays alive until the transaction ends.
	void ClearEntry(const std::string &name);
	//! Drops every cached entry: the entries are read from SQLite again
	void ClearEntries();
	//! Keeps an entry alive until the transaction ends
	VirtualCatalogEntry &Keep(std::unique_ptr<VirtualCatalogEntry> entry);

private:
	std::unique_ptr<VirtualCatalogEntry> BuildEntry(Context &context, const std::string &type, const std::string &name);

private:
	SQLiteDatabase &database;
	bool read_only;
	std::mutex lock;
	SQLiteDB owned_db;
	SQLiteDB *db = nullptr;
	bool started = false;
	//! By lower case name
	std::map<std::string, VirtualCatalogEntry *> entries;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> owned_entries;
};

class SQLiteSchema final : public VirtualSchemaEntry {
public:
	SQLiteSchema(SQLiteDatabase &database);

	VirtualCatalogEntry *FindTable(TableFindInput &input) override;
	void ListTables(TableListInput &input) override;
	VirtualTableEntry &CreateTable(TableCreateInput &input) override;
	VirtualViewEntry &CreateView(ViewCreateInput &input) override;
	void DropTable(VirtualTableEntry &table, TableDropInput &input) override;
	void DropView(VirtualViewEntry &view, ViewDropInput &input) override;
	VirtualIndexEntry *FindIndex(IndexFindInput &input) override;
	void ListIndexes(IndexListInput &input) override;
	VirtualIndexEntry *CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) override;
	void DropIndex(VirtualIndexEntry &index, IndexDropInput &input) override;
	void AlterTable(VirtualTableEntry &table, TableAlterInput &input) override;
};

class SQLiteTable final : public VirtualTableEntry {
public:
	SQLiteTable(SQLiteSchema &schema, const VirtualTableInfo &info, SQLiteTableInfo table_info, bool all_varchar);

	void BindScan(ScanBindInput &input) override;
	std::optional<idx_t> GetCardinality(CardinalityInput &input) override;
	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override;

	const SQLiteTableInfo &GetInfo() const {
		return table_info;
	}

private:
	SQLiteTableInfo table_info;
	bool all_varchar;
};

class SQLiteDatabase final : public VirtualDatabase {
public:
	explicit SQLiteDatabase(VirtualCatalog::AttachInput &input);
	~SQLiteDatabase() override;

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &input) override;
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override;
	void ListSchemas(SchemaListInput &input) override;
	VirtualSchemaEntry &CreateSchema(SchemaCreateInput &input) override;
	void DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) override;
	void PushdownQuery(QueryPushdownInput &input) override;

	const std::string &GetName() const {
		return name;
	}
	const std::string &GetPath() const {
		return path;
	}
	const SQLiteOpenOptions &GetOptions() const {
		return options;
	}
	bool InMemory() const {
		return in_memory;
	}
	//! Whether the database is read through DuckDB's file system, e.g. over https:// (always read-only)
	bool IsRemote() const {
		return remote;
	}
	const VirtualScanFunction &GetScanFunction() const {
		return scan_function;
	}
	SQLiteSchema &GetMainSchema() {
		return main_schema;
	}

	//! The connection of an in-memory database, which only one transaction can use at a time
	SQLiteDB &AcquireInMemoryDatabase();
	void ReleaseInMemoryDatabase();
	//! Whether the database uses the UTF-8 encoding, read once
	bool IsUTF8(SQLiteDB &db);

	//! The transaction the connection of the context runs on the attached SQLite database of that name
	static SQLiteTransaction &GetTransaction(Context &context, const std::string &database_name, bool modifies);

private:
	std::string name;
	std::string path;
	SQLiteOpenOptions options;
	bool in_memory;
	bool remote = false;
	VirtualScanFunction scan_function;
	SQLiteSchema main_schema;

	std::mutex lock;
	SQLiteDB in_memory_db;
	bool in_memory_active = false;
	//! Keeps the WAL of the database alive between transactions (sqlite_keep_database_open)
	SQLiteDB anchor_db;
	int utf8 = -1;
};

} // namespace sqlite_scanner

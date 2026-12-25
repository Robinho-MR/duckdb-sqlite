#include "duckdb_cpp_extension.hpp"

#include "sqlite_catalog.hpp"
#include "sqlite_functions.hpp"

using namespace duckdb::cxx;
using namespace sqlite_scanner;

namespace {

void SetPrintQueries(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	SQLiteDB::SetPrintQueries(!input.IsReset() && !value.IsNull() && value.Get<bool>());
}

void RegisterBooleanOption(Extension &extension, Factory &factory, const char *name, const char *description,
                           bool default_value, CustomOption::UpdateCallback update = nullptr) {
	auto option = CustomOption::Create(factory);
	option.SetName(name)
	    .SetType(factory.ParseType("BOOLEAN"))
	    .SetDefaultValue(Value::Create(factory, default_value))
	    .SetDescription(description);
	if (update) {
		option.SetUpdateCallback(update);
	}
	extension.Register(option);
}

//! How DuckLake uses a SQLite database as its metadata catalog, see ducklake_register_metadata_profile in DuckLake
constexpr const char *DUCKLAKE_PROFILE =
    R"({
	"types": {
		"natively_unsupported": ["STRUCT", "MAP", "LIST", "FLOAT", "DOUBLE", "TIMESTAMP WITH TIME ZONE",
		                         "TIMESTAMPTZ_NS", "VARIANT"],
		"column_type_overrides": {"FLOAT": "VARCHAR", "DOUBLE": "VARCHAR", "NULL": "INTEGER"}
	},
	"max_column_count": 2000,
	"system_column_names": ["rowid", "oid", "_rowid_"],
	"dropped_tables_stay_readable": false,
	"rename_inlined_columns_by_copy": true,
	"reset_settings": ["sqlite_all_varchar"],
	"commit_errors": [
		{
			"pattern": "failed to commit: failed to execute query: database is locked",
			"hint": "In its rollback journal mode, a SQLite catalog cannot commit while another transaction is )"
    R"(open on it. Attach the catalog with META_JOURNAL_MODE 'WAL' to let open transactions and a )"
    R"(commit run at the same time.\n",
			"hint_unless_parameter": {"journal_mode": "wal"}
		},
		{"pattern": "database is locked\\s*$", "retryable": true}
	]
})";

//! Registers the profile with DuckLake through a connection of the database DuckLake is loaded in
void RegisterDuckLakeProfile(Connection &conn) {
	try {
		// without replace, a profile that the user registered before SQLite was loaded is kept
		conn.Execute("CALL ducklake_register_metadata_profile('sqlite', " + utils::Literal(DUCKLAKE_PROFILE) +
		             ", replace := false)")
		    .Drain();
	} catch (duckdb::cxx::Exception &ex) {
		if (ex.GetCode() != static_cast<int>(ErrorCode::CATALOG)) {
			// DuckLake then uses its own profile, or none if it has no registration function
			conn.Log(LogLevel::LOG_WARNING,
			         std::string("Failed to register the SQLite profile with DuckLake: ") + ex.what());
		}
	}
}

//! Whether DuckLake is loaded and takes profiles: older versions do not
bool DuckLakeTakesProfiles(Connection &conn) {
	auto result = conn.Execute(
	    "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'ducklake_register_metadata_profile'");
	auto chunk = result.FetchChunk();
	return chunk && chunk.GetRowCount() == 1 && chunk.GetVector(0).GetValue(0).Get<int64_t>() > 0;
}

} // namespace

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();

	RegisterSQLiteFunctions(extension, factory);

	RegisterBooleanOption(extension, factory, "sqlite_all_varchar", "Load all SQLite columns as VARCHAR columns",
	                      false);
	RegisterBooleanOption(extension, factory, "sqlite_debug_show_queries",
	                      "DEBUG SETTING: print all queries sent to SQLite to stdout", false, SetPrintQueries);
	RegisterBooleanOption(extension, factory, "sqlite_disable_multithreaded_scans",
	                      "Make all scans over the SQLite DB to be performed using a single worker thread", false);
	RegisterBooleanOption(extension, factory, "sqlite_enable_filter_pushdown", "Whether or not to use filter pushdown",
	                      true);
	RegisterBooleanOption(extension, factory, "sqlite_keep_database_open",
	                      "Keep one SQLite handle open per attached on-disk database until DETACH, so that closing a "
	                      "transaction's handle does not checkpoint and remove the WAL every time. Read when the "
	                      "database is attached",
	                      false);
	RegisterBooleanOption(
	    extension, factory, "sqlite_enable_remote_pushdown",
	    "Whether or not to push down whole queries into SQLite for newly attached databases. Read when "
	    "the database is attached",
	    false);

	auto catalog = VirtualCatalog::Create<SQLiteDatabase>(factory, SQLITE_CATALOG_TYPE);
	// COPY FROM DATABASE skips the entries SQLite cannot store, with a warning for each
	catalog.SetCopyDatabaseSkipUnsupported(true);
	extension.Register(catalog);

	// DuckLake can keep its metadata in a SQLite database: tell it how, now or once it is loaded
	extension.OnExtensionLoaded([](Connection &conn, std::string_view name) {
		if (name == "ducklake") {
			RegisterDuckLakeProfile(conn);
		}
	});
	// the connection runs in the transaction of the load: check first that the call succeeds
	auto conn = context.ConnectInTransaction();
	if (DuckLakeTakesProfiles(conn)) {
		RegisterDuckLakeProfile(conn);
	}
}

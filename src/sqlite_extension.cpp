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

	auto catalog = VirtualCatalog::Create<SQLiteDatabase>(factory, SQLITE_CATALOG_TYPE);
	extension.Register(catalog);
}

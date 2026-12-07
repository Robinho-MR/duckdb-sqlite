#pragma once

#include "duckdb_cpp.hpp"

#include <string>

struct sqlite3;

namespace sqlite_scanner {

//! Reads remote SQLite databases (e.g. over https:// or s3://) through DuckDB's file system, read-only
class SQLiteRemoteVFS {
public:
	//! The name the VFS is registered with, registered on first use
	static const char *Name();
	//! Opens the remote database at `path` read-only through the file system. A file opened through the file system
	//! of a context stays usable for as long as the connection of the context.
	static int Open(const duckdb::cxx::FileSystem &fs, const std::string &path, int flags, sqlite3 **db);
	//! The error of the last failed open or read of this thread, e.g. the HTTP error of the file system
	static std::string LastError();
};

} // namespace sqlite_scanner

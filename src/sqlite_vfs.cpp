#include "sqlite_vfs.hpp"

#include "sqlite3.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <regex>

using namespace duckdb::cxx;

namespace sqlite_scanner {

namespace {

// The error codes of DuckDB's errors this VFS tells apart (see DUCKDB_V2_ERROR)
constexpr int HTTP_ERROR_CODE = 1006;
constexpr int PERMISSION_ERROR_CODE = 7003;
constexpr int SECTOR_SIZE = 4096;
// presigned URLs routinely exceed SQLite's default limit of 512 bytes
constexpr int MAX_PATH_NAME = 65536;

//! The file system the open of this thread reads through: sqlite3_open_v2 opens the main database file before it
//! returns, on the calling thread
thread_local const FileSystem *opening_file_system = nullptr;
thread_local std::string last_error;

[[noreturn]] void ThrowIOError(const std::string &message) {
	throw Exception(1004, message, message);
}

struct RemoteFile {
	//! First, as SQLite casts the sqlite3_file to it
	sqlite3_file base;
	FileHandle *handle;
	sqlite3_int64 size;
};

//! The HTTP status of an error of the file system, 0 if it has none
int HTTPStatus(const std::string &message) {
	static const std::regex status_regex(
	    R"("status_code":"(\d{3})\"|(\d{3})\s*\([^)]+\)|\(?HTTP\s+(?:code\s+)?(\d{3})\)?)");
	std::smatch match;
	if (!std::regex_search(message, match, status_regex)) {
		return 0;
	}
	for (size_t i = 1; i < match.size(); i++) {
		if (match[i].matched) {
			return std::stoi(match[i].str());
		}
	}
	return 0;
}

//! Records an error of the file system, and returns the SQLite error code it maps to
int MapError(const Exception &ex, int default_code) {
	last_error = ex.what();
	if (ex.GetCode() == PERMISSION_ERROR_CODE) {
		return SQLITE_PERM;
	}
	switch (HTTPStatus(last_error)) {
	case 404:
		return SQLITE_CANTOPEN;
	case 429:
		// too many requests: the closest SQLite has to "transient, retry"
		return SQLITE_BUSY;
	default:
		return default_code;
	}
}

std::string SidecarPath(const std::string &path, const char *suffix) {
	auto query = path.find('?');
	return query == std::string::npos ? path + suffix : path.substr(0, query) + suffix + path.substr(query);
}

//! Whether the failed open of a sidecar shows that it does not exist: any other failure leaves it unknown
bool ConfirmedAbsent(const Exception &ex) {
	std::string message = ex.what();
	auto status = HTTPStatus(message);
	if (status != 0 || ex.GetCode() == HTTP_ERROR_CODE) {
		return status == 404;
	}
	for (auto marker : {"No files found", "does not exist", "No such file", "not found"}) {
		if (message.find(marker) != std::string::npos) {
			return true;
		}
	}
	return false;
}

//! Opens a sidecar of the database, nothing if it does not exist
std::unique_ptr<FileHandle> OpenSidecar(const FileSystem &fs, const std::string &path, const char *suffix) {
	auto sidecar = SidecarPath(path, suffix);
	try {
		return std::unique_ptr<FileHandle>(new FileHandle(fs.OpenFile(sidecar, {FileFlags::READ})));
	} catch (const Exception &ex) {
		if (ConfirmedAbsent(ex)) {
			return nullptr;
		}
		ThrowIOError("Cannot verify whether remote SQLite database \"" + path +
		             "\" has uncommitted changes: " + "opening \"" + sidecar + "\" failed (" + ex.what() +
		             "). Refusing to read rather than risk serving a stale snapshot.");
	}
}

//! The database is read as it is, without its journal: fail when a journal holds changes the file lacks
void CheckSidecars(const FileSystem &fs, const std::string &path, FileHandle &handle, sqlite3_int64 size) {
	if (size < 20) {
		return;
	}
	unsigned char header[20];
	handle.ReadAt(header, sizeof(header), 0);
	if (memcmp(header, "SQLite format 3", 16) != 0) {
		return;
	}
	// byte 19 is the read format version: 2 in WAL mode
	if (header[19] >= 2) {
		auto wal = OpenSidecar(fs, path, "-wal");
		// a WAL of only its 32-byte header has no frames
		if (wal && wal->Size() > 32) {
			ThrowIOError("Cannot read remote SQLite database \"" + path +
			             "\" in WAL mode: its \"-wal\" file holds changes this read-only reader cannot apply. " +
			             "Checkpoint it into a single file (PRAGMA wal_checkpoint(TRUNCATE), or VACUUM INTO).");
		}
		return;
	}
	// a journal with a non-zero first byte is hot: it holds changes a writer did not finish
	auto journal = OpenSidecar(fs, path, "-journal");
	if (journal && journal->Size() > 0) {
		unsigned char first = 0;
		journal->ReadAt(&first, 1, 0);
		if (first != 0) {
			ThrowIOError("Cannot read remote SQLite database \"" + path +
			             "\": it has a hot rollback journal, the changes of a write that did not finish.");
		}
	}
}

int Close(sqlite3_file *file) {
	auto &remote = *reinterpret_cast<RemoteFile *>(file);
	delete remote.handle;
	remote.handle = nullptr;
	return SQLITE_OK;
}

int Read(sqlite3_file *file, void *buffer, int amount, sqlite3_int64 offset) {
	auto &remote = *reinterpret_cast<RemoteFile *>(file);
	try {
		auto available = offset >= remote.size ? 0 : std::min<sqlite3_int64>(amount, remote.size - offset);
		if (available > 0) {
			remote.handle->ReadAt(buffer, static_cast<idx_t>(available), static_cast<idx_t>(offset));
		}
		if (available < amount) {
			// SQLite expects the part past the end of the file zeroed
			memset(static_cast<char *>(buffer) + available, 0, static_cast<size_t>(amount - available));
			return SQLITE_IOERR_SHORT_READ;
		}
		return SQLITE_OK;
	} catch (const Exception &ex) {
		return MapError(ex, SQLITE_IOERR_READ);
	} catch (const std::exception &ex) {
		last_error = ex.what();
		return SQLITE_IOERR_READ;
	}
}

int Write(sqlite3_file *, const void *, int, sqlite3_int64) {
	return SQLITE_READONLY;
}

int Truncate(sqlite3_file *, sqlite3_int64) {
	return SQLITE_READONLY;
}

int Sync(sqlite3_file *, int) {
	return SQLITE_OK;
}

int FileSize(sqlite3_file *file, sqlite3_int64 *size) {
	*size = reinterpret_cast<RemoteFile *>(file)->size;
	return SQLITE_OK;
}

int Lock(sqlite3_file *, int) {
	return SQLITE_OK;
}

int CheckReservedLock(sqlite3_file *, int *result) {
	*result = 0;
	return SQLITE_OK;
}

int FileControl(sqlite3_file *, int, void *) {
	return SQLITE_NOTFOUND;
}

int SectorSize(sqlite3_file *) {
	return SECTOR_SIZE;
}

int DeviceCharacteristics(sqlite3_file *) {
	// nothing else writes the file while it is read: SQLite needs no locks, journal or WAL
	return SQLITE_IOCAP_IMMUTABLE;
}

const sqlite3_io_methods IO_METHODS = {1,
                                       Close,
                                       Read,
                                       Write,
                                       Truncate,
                                       Sync,
                                       FileSize,
                                       Lock,
                                       Lock,
                                       CheckReservedLock,
                                       FileControl,
                                       SectorSize,
                                       DeviceCharacteristics,
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       nullptr,
                                       nullptr};

int OpenFile(sqlite3_vfs *, const char *name, sqlite3_file *file, int flags, int *out_flags) {
	auto &remote = *reinterpret_cast<RemoteFile *>(file);
	remote.base.pMethods = nullptr;
	remote.handle = nullptr;
	if (!name || !opening_file_system || !(flags & SQLITE_OPEN_MAIN_DB) || (flags & SQLITE_OPEN_READWRITE)) {
		// only the main database file is read: an immutable database has no journal
		return SQLITE_CANTOPEN;
	}
	try {
		auto &fs = *opening_file_system;
		std::unique_ptr<FileHandle> handle(
		    new FileHandle(fs.OpenFile(name, {FileFlags::READ, FileFlags::EXTERNAL_FILE_CACHE})));
		auto size = static_cast<sqlite3_int64>(handle->Size());
		CheckSidecars(fs, name, *handle, size);
		remote.handle = handle.release();
		remote.size = size;
	} catch (const Exception &ex) {
		return MapError(ex, SQLITE_CANTOPEN);
	} catch (const std::exception &ex) {
		last_error = ex.what();
		return SQLITE_CANTOPEN;
	}
	remote.base.pMethods = &IO_METHODS;
	if (out_flags) {
		*out_flags = SQLITE_OPEN_READONLY;
	}
	return SQLITE_OK;
}

int Delete(sqlite3_vfs *, const char *, int) {
	return SQLITE_IOERR_DELETE;
}

int Access(sqlite3_vfs *, const char *, int, int *result) {
	// SQLite asks for journals, which an immutable database has none of
	*result = 0;
	return SQLITE_OK;
}

int FullPathname(sqlite3_vfs *, const char *name, int out_size, char *out) {
	auto length = strlen(name);
	if (length >= static_cast<size_t>(out_size)) {
		return SQLITE_CANTOPEN;
	}
	memcpy(out, name, length + 1);
	return SQLITE_OK;
}

sqlite3_vfs &DefaultVFS() {
	return *sqlite3_vfs_find(nullptr);
}

int Randomness(sqlite3_vfs *, int bytes, char *out) {
	return DefaultVFS().xRandomness(&DefaultVFS(), bytes, out);
}

int Sleep(sqlite3_vfs *, int microseconds) {
	return DefaultVFS().xSleep(&DefaultVFS(), microseconds);
}

int CurrentTime(sqlite3_vfs *, double *time) {
	return DefaultVFS().xCurrentTime(&DefaultVFS(), time);
}

int GetLastError(sqlite3_vfs *, int bytes, char *out) {
	if (bytes > 0) {
		auto length = std::min<size_t>(last_error.size(), static_cast<size_t>(bytes) - 1);
		memcpy(out, last_error.data(), length);
		out[length] = '\0';
	}
	return SQLITE_OK;
}

sqlite3_vfs &RemoteVFS() {
	static sqlite3_vfs vfs = {
	    1,           sizeof(RemoteFile), MAX_PATH_NAME, nullptr, "duckdb_remote", nullptr, OpenFile,   Delete,
	    Access,      FullPathname,       nullptr,       nullptr, nullptr,         nullptr, Randomness, Sleep,
	    CurrentTime, GetLastError};
	static std::once_flag registered;
	std::call_once(registered, []() { sqlite3_vfs_register(&vfs, 0); });
	return vfs;
}

} // namespace

const char *SQLiteRemoteVFS::Name() {
	return RemoteVFS().zName;
}

int SQLiteRemoteVFS::Open(const FileSystem &fs, const std::string &path, int flags, sqlite3 **db) {
	RemoteVFS();
	last_error.clear();
	opening_file_system = &fs;
	auto rc = sqlite3_open_v2(path.c_str(), db,
	                          (flags & ~(SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) | SQLITE_OPEN_READONLY, Name());
	opening_file_system = nullptr;
	return rc;
}

std::string SQLiteRemoteVFS::LastError() {
	return last_error;
}

} // namespace sqlite_scanner

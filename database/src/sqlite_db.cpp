#include "cx/db/sqlite_db.hpp"

#include <filesystem>

namespace cx::db {

SqliteDb::~SqliteDb() {
    close();
}

bool SqliteDb::open(const std::string& path, int busy_timeout_ms, std::string& err) {
    close();
    if (path != ":memory:" && path.rfind("file:", 0) != 0) {
        std::error_code ec;
        auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                err = "Failed to create database directory: " + ec.message();
                return false;
            }
        }
    }

    const int rc = sqlite3_open_v2(
        path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        err = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
        close();
        return false;
    }

    sqlite3_busy_timeout(db_, busy_timeout_ms);

    if (!exec("PRAGMA foreign_keys = ON;", err)) return false;
    if (!exec("PRAGMA journal_mode = WAL;", err)) {
        // Fallback silently only if WAL is unsupported (e.g. :memory: returns "memory").
        // sqlite3_exec returns SQLITE_OK even when PRAGMA journal_mode returns a row.
        return false;
    }
    if (!exec("PRAGMA synchronous = NORMAL;", err)) return false;
    return true;
}

void SqliteDb::close() {
    stmt_begin_immediate_.finalize();
    stmt_commit_.finalize();
    stmt_rollback_.finalize();
    stmt_savepoint_.finalize();
    stmt_release_sp_.finalize();
    stmt_rollback_sp_.finalize();
    if (db_ != nullptr) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
    }
}

bool SqliteDb::exec_cached(Statement& stmt, std::string_view sql, std::string& err) {
    if (!db_) {
        err = "database not open";
        return false;
    }
    if (!stmt.is_prepared()) {
        if (!stmt.prepare(db_, sql, err)) {
            return false;
        }
    }
    StatementResetGuard guard(stmt);
    return stmt.step(err) != Statement::StepResult::Error;
}

bool SqliteDb::begin_immediate(std::string& err) {
    return exec_cached(stmt_begin_immediate_, "BEGIN IMMEDIATE;", err);
}

bool SqliteDb::commit(std::string& err) {
    return exec_cached(stmt_commit_, "COMMIT;", err);
}

void SqliteDb::rollback() {
    if (!db_) return;
    std::string ignored;
    if (!exec_cached(stmt_rollback_, "ROLLBACK;", ignored)) {
        exec("ROLLBACK;", ignored);
    }
}

bool SqliteDb::savepoint(std::string& err) {
    return exec_cached(stmt_savepoint_, "SAVEPOINT cx_op;", err);
}

bool SqliteDb::release_savepoint(std::string& err) {
    return exec_cached(stmt_release_sp_, "RELEASE SAVEPOINT cx_op;", err);
}

void SqliteDb::rollback_to_savepoint() {
    if (!db_) return;
    std::string ignored;
    if (!exec_cached(stmt_rollback_sp_, "ROLLBACK TO SAVEPOINT cx_op;", ignored)) {
        exec("ROLLBACK TO SAVEPOINT cx_op;", ignored);
    }
    if (!exec_cached(stmt_release_sp_, "RELEASE SAVEPOINT cx_op;", ignored)) {
        exec("RELEASE SAVEPOINT cx_op;", ignored);
    }
}

bool SqliteDb::exec(const char* sql, std::string& err) {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        err = errmsg ? std::string(errmsg) : last_error();
        sqlite3_free(errmsg);
        return false;
    }
    return true;
}

std::int64_t SqliteDb::last_insert_rowid() const noexcept {
    return db_ ? static_cast<std::int64_t>(sqlite3_last_insert_rowid(db_)) : 0;
}

int SqliteDb::changes() const noexcept {
    return db_ ? sqlite3_changes(db_) : 0;
}

std::string SqliteDb::last_error() const {
    return db_ ? std::string(sqlite3_errmsg(db_)) : "database not open";
}

Statement::~Statement() {
    finalize();
}

void Statement::finalize() noexcept {
    if (stmt_ != nullptr) {
        sqlite3_finalize(stmt_);
        stmt_ = nullptr;
    }
    db_ = nullptr;
}

bool Statement::prepare(sqlite3* db, std::string_view sql, std::string& err) {
    finalize();
    db_ = db;
    const int rc = sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &stmt_, nullptr);
    if (rc != SQLITE_OK) {
        err = db_ ? sqlite3_errmsg(db_) : "sqlite3_prepare_v2 failed";
        return false;
    }
    return true;
}

void Statement::reset() {
    if (stmt_ != nullptr) {
        sqlite3_reset(stmt_);
        sqlite3_clear_bindings(stmt_);
    }
}

bool Statement::bind_int(int idx, int val) {
    return sqlite3_bind_int(stmt_, idx, val) == SQLITE_OK;
}

bool Statement::bind_int64(int idx, std::int64_t val) {
    return sqlite3_bind_int64(stmt_, idx, static_cast<sqlite3_int64>(val)) == SQLITE_OK;
}

bool Statement::bind_text(int idx, std::string_view val) {
    return sqlite3_bind_text(stmt_, idx, val.data(), static_cast<int>(val.size()), SQLITE_TRANSIENT) ==
           SQLITE_OK;
}

bool Statement::bind_null(int idx) {
    return sqlite3_bind_null(stmt_, idx) == SQLITE_OK;
}

Statement::StepResult Statement::step(std::string& err) {
    const int rc = sqlite3_step(stmt_);
    if (rc == SQLITE_ROW) return StepResult::Row;
    if (rc == SQLITE_DONE) return StepResult::Done;
    err = db_ ? sqlite3_errmsg(db_) : "sqlite3_step failed";
    return StepResult::Error;
}

int Statement::col_int(int col) const {
    return sqlite3_column_int(stmt_, col);
}

std::int64_t Statement::col_int64(int col) const {
    return static_cast<std::int64_t>(sqlite3_column_int64(stmt_, col));
}

std::string Statement::col_text(int col) const {
    const unsigned char* txt = sqlite3_column_text(stmt_, col);
    const int len = sqlite3_column_bytes(stmt_, col);
    if (txt == nullptr || len <= 0) return {};
    return std::string(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(len));
}

bool Statement::col_is_null(int col) const {
    return sqlite3_column_type(stmt_, col) == SQLITE_NULL;
}

Transaction::Transaction(SqliteDb& db) : db_(db) {}

Transaction::~Transaction() {
    if (active_ && !committed_) {
        rollback();
    }
}

bool Transaction::begin_immediate(std::string& err) {
    if (!db_.begin_immediate(err)) {
        return false;
    }
    active_ = true;
    committed_ = false;
    return true;
}

bool Transaction::commit(std::string& err) {
    if (!active_) {
        err = "Transaction not active";
        return false;
    }
    if (!db_.commit(err)) {
        return false;
    }
    committed_ = true;
    active_ = false;
    return true;
}

void Transaction::rollback() {
    if (active_ && !committed_) {
        db_.rollback();
        active_ = false;
    }
}

}  // namespace cx::db

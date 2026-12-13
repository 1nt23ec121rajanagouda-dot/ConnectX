#pragma once

#include <cstdint>
#include <sqlite3.h>
#include <string>
#include <string_view>

namespace cx::db {

class SqliteDb {
public:
    SqliteDb() = default;
    ~SqliteDb();

    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;

    bool open(const std::string& path, int busy_timeout_ms, std::string& err);
    void close();
    bool exec(const char* sql, std::string& err);

    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }
    [[nodiscard]] std::int64_t last_insert_rowid() const noexcept;
    [[nodiscard]] int changes() const noexcept;
    [[nodiscard]] std::string last_error() const;

private:
    sqlite3* db_ = nullptr;
};

class Statement {
public:
    Statement() = default;
    ~Statement();

    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    bool prepare(sqlite3* db, std::string_view sql, std::string& err);
    void reset();

    bool bind_int(int idx, int val);
    bool bind_int64(int idx, std::int64_t val);
    bool bind_text(int idx, std::string_view val);
    bool bind_null(int idx);

    enum class StepResult { Row, Done, Error };
    StepResult step(std::string& err);

    [[nodiscard]] int col_int(int col) const;
    [[nodiscard]] std::int64_t col_int64(int col) const;
    [[nodiscard]] std::string col_text(int col) const;
    [[nodiscard]] bool col_is_null(int col) const;

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

class Transaction {
public:
    explicit Transaction(SqliteDb& db);
    ~Transaction();

    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    bool begin_immediate(std::string& err);
    bool commit(std::string& err);
    void rollback();

private:
    SqliteDb& db_;
    bool active_ = false;
    bool committed_ = false;
};

}  // namespace cx::db

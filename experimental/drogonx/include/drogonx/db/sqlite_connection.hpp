#pragma once

#if defined(DROGONX_HAS_SQLITE3)

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <sqlite3.h>

namespace drogonx::db {

class SqliteError final : public std::runtime_error {
public:
    SqliteError(int code, std::string message)
        : std::runtime_error(std::move(message)), code_(code) {}
    [[nodiscard]] int code() const noexcept { return code_; }
private:
    int code_;
};

enum class SqliteStep { row, done };

// Move-only prepared statement. Text/blob column views are borrowed from SQLite
// and remain valid only until the next step/reset/finalize on this statement.
class SqliteStatement final {
public:
    SqliteStatement() = default;
    explicit SqliteStatement(sqlite3_stmt *statement) noexcept : statement_(statement) {}
    ~SqliteStatement() { finalize(); }
    SqliteStatement(const SqliteStatement &) = delete;
    SqliteStatement &operator=(const SqliteStatement &) = delete;

    SqliteStatement(SqliteStatement &&other) noexcept
        : statement_(std::exchange(other.statement_, nullptr)) {}
    SqliteStatement &operator=(SqliteStatement &&other) noexcept {
        if (this != &other) {
            finalize();
            statement_ = std::exchange(other.statement_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return statement_ != nullptr; }

    void bind_null(int index) {
        check(sqlite3_bind_null(statement_, index), "sqlite3_bind_null");
    }
    void bind(int index, std::int64_t value) {
        check(sqlite3_bind_int64(statement_, index, value), "sqlite3_bind_int64");
    }
    void bind(int index, double value) {
        check(sqlite3_bind_double(statement_, index, value), "sqlite3_bind_double");
    }
    void bind(int index, std::string_view value) {
        static constexpr char empty = '\0';
        const char *data = value.empty() ? &empty : value.data();
        check(sqlite3_bind_text64(statement_, index, data,
                                  static_cast<sqlite3_uint64>(value.size()),
                                  SQLITE_TRANSIENT, SQLITE_UTF8),
              "sqlite3_bind_text64");
    }
    void bind_blob(int index, std::span<const std::byte> value) {
        static constexpr std::byte empty{};
        const void *data = value.empty() ? &empty : value.data();
        check(sqlite3_bind_blob64(statement_, index, data,
                                  static_cast<sqlite3_uint64>(value.size()),
                                  SQLITE_TRANSIENT),
              "sqlite3_bind_blob64");
    }

    [[nodiscard]] SqliteStep step() {
        const int result = sqlite3_step(statement_);
        if (result == SQLITE_ROW) return SqliteStep::row;
        if (result == SQLITE_DONE) return SqliteStep::done;
        throw_error(result, "sqlite3_step");
    }
    void reset() {
        check(sqlite3_reset(statement_), "sqlite3_reset");
        check(sqlite3_clear_bindings(statement_), "sqlite3_clear_bindings");
    }

    [[nodiscard]] int column_count() const noexcept {
        return sqlite3_column_count(statement_);
    }
    [[nodiscard]] int column_type(int column) const noexcept {
        return sqlite3_column_type(statement_, column);
    }
    [[nodiscard]] bool column_is_null(int column) const noexcept {
        return column_type(column) == SQLITE_NULL;
    }
    [[nodiscard]] std::int64_t column_int64(int column) const noexcept {
        return sqlite3_column_int64(statement_, column);
    }
    [[nodiscard]] double column_double(int column) const noexcept {
        return sqlite3_column_double(statement_, column);
    }
    [[nodiscard]] std::string_view column_text(int column) const noexcept {
        const auto *data = reinterpret_cast<const char *>(
            sqlite3_column_text(statement_, column));
        const int size = sqlite3_column_bytes(statement_, column);
        return data == nullptr || size <= 0
                   ? std::string_view{}
                   : std::string_view{data, static_cast<std::size_t>(size)};
    }
    [[nodiscard]] std::span<const std::byte> column_blob(int column) const noexcept {
        const auto *data = static_cast<const std::byte *>(
            sqlite3_column_blob(statement_, column));
        const int size = sqlite3_column_bytes(statement_, column);
        return data == nullptr || size <= 0
                   ? std::span<const std::byte>{}
                   : std::span<const std::byte>{data, static_cast<std::size_t>(size)};
    }
    [[nodiscard]] sqlite3_stmt *native_handle() const noexcept { return statement_; }

private:
    void finalize() noexcept {
        if (statement_ != nullptr) {
            (void)sqlite3_finalize(statement_);
            statement_ = nullptr;
        }
    }
    void check(int result, const char *operation) const {
        if (result != SQLITE_OK) throw_error(result, operation);
    }
    [[noreturn]] void throw_error(int result, const char *operation) const {
        const char *message = statement_ != nullptr
            ? sqlite3_errmsg(sqlite3_db_handle(statement_)) : sqlite3_errstr(result);
        throw SqliteError(result, std::string{operation} + ": " +
            (message != nullptr ? message : "unknown SQLite error"));
    }
    sqlite3_stmt *statement_{nullptr};
};

// One connection should be leased to one request/thread at a time. NOMUTEX is
// intentional: cross-thread use of the same connection is outside this contract.
class SqliteConnection final {
public:
    explicit SqliteConnection(std::string_view filename,
        int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
        int busy_timeout_ms = 5000) {
        const std::string path{filename};
        const int result = sqlite3_open_v2(path.c_str(), &database_, flags, nullptr);
        if (result != SQLITE_OK) {
            const std::string message = database_ != nullptr
                ? sqlite3_errmsg(database_) : sqlite3_errstr(result);
            if (database_ != nullptr) {
                (void)sqlite3_close_v2(database_);
                database_ = nullptr;
            }
            throw SqliteError(result, "sqlite3_open_v2: " + message);
        }
        (void)sqlite3_extended_result_codes(database_, 1);
        set_busy_timeout(busy_timeout_ms);
    }

    ~SqliteConnection() { close(); }
    SqliteConnection(const SqliteConnection &) = delete;
    SqliteConnection &operator=(const SqliteConnection &) = delete;
    SqliteConnection(SqliteConnection &&other) noexcept
        : database_(std::exchange(other.database_, nullptr)) {}
    SqliteConnection &operator=(SqliteConnection &&other) noexcept {
        if (this != &other) {
            close();
            database_ = std::exchange(other.database_, nullptr);
        }
        return *this;
    }

    void set_busy_timeout(int milliseconds) {
        if (milliseconds < 0)
            throw std::invalid_argument("SQLite busy timeout cannot be negative");
        check(sqlite3_busy_timeout(database_, milliseconds), "sqlite3_busy_timeout");
    }

    void exec(std::string_view sql) {
        char *error = nullptr;
        const std::string statement{sql};
        const int result = sqlite3_exec(database_, statement.c_str(), nullptr, nullptr, &error);
        if (result != SQLITE_OK) {
            const std::string message = error != nullptr ? error : sqlite3_errmsg(database_);
            sqlite3_free(error);
            throw SqliteError(result, "sqlite3_exec: " + message);
        }
    }

    [[nodiscard]] SqliteStatement prepare(std::string_view sql) {
        if (sql.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            throw std::length_error("SQLite prepared statement exceeds API length limit");
        sqlite3_stmt *statement = nullptr;
        const int result = sqlite3_prepare_v3(database_, sql.data(),
            static_cast<int>(sql.size()), SQLITE_PREPARE_PERSISTENT, &statement, nullptr);
        if (result != SQLITE_OK) throw_error(result, "sqlite3_prepare_v3");
        if (statement == nullptr)
            throw SqliteError(SQLITE_MISUSE, "sqlite3_prepare_v3: empty statement");
        return SqliteStatement{statement};
    }

    void begin() { exec("BEGIN"); }
    void commit() { exec("COMMIT"); }
    void rollback() { exec("ROLLBACK"); }
    [[nodiscard]] std::int64_t last_insert_rowid() const noexcept {
        return sqlite3_last_insert_rowid(database_);
    }
    [[nodiscard]] int changes() const noexcept { return sqlite3_changes(database_); }
    [[nodiscard]] sqlite3 *native_handle() const noexcept { return database_; }

    void close() noexcept {
        if (database_ != nullptr) {
            (void)sqlite3_close_v2(database_);
            database_ = nullptr;
        }
    }

private:
    void check(int result, const char *operation) const {
        if (result != SQLITE_OK) throw_error(result, operation);
    }
    [[noreturn]] void throw_error(int result, const char *operation) const {
        const char *message = database_ != nullptr
            ? sqlite3_errmsg(database_) : sqlite3_errstr(result);
        throw SqliteError(result, std::string{operation} + ": " +
            (message != nullptr ? message : "unknown SQLite error"));
    }
    sqlite3 *database_{nullptr};
};

} // namespace drogonx::db
#endif // DROGONX_HAS_SQLITE3

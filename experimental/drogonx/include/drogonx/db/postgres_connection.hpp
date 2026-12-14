#pragma once

#if defined(DROGONX_HAS_LIBPQ)

#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <libpq-fe.h>

namespace drogonx::db {

class PostgresError final : public std::runtime_error {
public:
    PostgresError(ExecStatusType status, std::string message)
        : std::runtime_error(std::move(message)), status_(status) {}
    [[nodiscard]] ExecStatusType status() const noexcept { return status_; }
private:
    ExecStatusType status_;
};

class PostgresResult final {
public:
    PostgresResult() = default;
    explicit PostgresResult(PGresult *result) noexcept : result_(result) {}
    ~PostgresResult() { clear(); }
    PostgresResult(const PostgresResult &) = delete;
    PostgresResult &operator=(const PostgresResult &) = delete;
    PostgresResult(PostgresResult &&other) noexcept
        : result_(std::exchange(other.result_, nullptr)) {}
    PostgresResult &operator=(PostgresResult &&other) noexcept {
        if (this != &other) {
            clear();
            result_ = std::exchange(other.result_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return result_ != nullptr; }
    [[nodiscard]] ExecStatusType status() const noexcept {
        return result_ != nullptr ? PQresultStatus(result_) : PGRES_FATAL_ERROR;
    }
    [[nodiscard]] int row_count() const noexcept {
        return result_ != nullptr ? PQntuples(result_) : 0;
    }
    [[nodiscard]] int column_count() const noexcept {
        return result_ != nullptr ? PQnfields(result_) : 0;
    }
    [[nodiscard]] bool is_null(int row, int column) const noexcept {
        return result_ == nullptr || PQgetisnull(result_, row, column) != 0;
    }
    [[nodiscard]] std::string_view value(int row, int column) const noexcept {
        if (is_null(row, column))
            return {};
        const char *data = PQgetvalue(result_, row, column);
        const int size = PQgetlength(result_, row, column);
        return data == nullptr || size <= 0
                   ? std::string_view{}
                   : std::string_view{data, static_cast<std::size_t>(size)};
    }
    [[nodiscard]] std::string_view column_name(int column) const noexcept {
        const char *name = result_ != nullptr ? PQfname(result_, column) : nullptr;
        return name != nullptr ? std::string_view{name} : std::string_view{};
    }
    [[nodiscard]] std::string_view command_tuples() const noexcept {
        const char *count = result_ != nullptr ? PQcmdTuples(result_) : nullptr;
        return count != nullptr ? std::string_view{count} : std::string_view{};
    }
    [[nodiscard]] PGresult *native_handle() const noexcept { return result_; }

private:
    void clear() noexcept {
        if (result_ != nullptr) {
            PQclear(result_);
            result_ = nullptr;
        }
    }
    PGresult *result_{nullptr};
};

struct PostgresParam {
    std::string_view value{};
    bool is_null{false};
};

// libpq-backed sync/async PostgreSQL connection. Parameter bytes are copied to
// bounded storage before submission. Each connection must be exclusively leased
// to one thread/request at a time. Result views expire with their owning result.
class PostgresConnection final {
public:
    explicit PostgresConnection(std::string_view connection_info) {
        if (connection_info.find('\0') != std::string_view::npos)
            throw std::invalid_argument("PostgreSQL connection string contains NUL");
        const std::string info{connection_info};
        connection_ = PQconnectdb(info.c_str());
        if (connection_ == nullptr)
            throw PostgresError(PGRES_FATAL_ERROR, "PQconnectdb allocation failed");
        if (PQstatus(connection_) != CONNECTION_OK) {
            const std::string message = PQerrorMessage(connection_);
            PQfinish(connection_);
            connection_ = nullptr;
            throw PostgresError(PGRES_FATAL_ERROR, "PQconnectdb: " + message);
        }
    }

    ~PostgresConnection() { close(); }
    PostgresConnection(const PostgresConnection &) = delete;
    PostgresConnection &operator=(const PostgresConnection &) = delete;
    PostgresConnection(PostgresConnection &&other) noexcept
        : connection_(std::exchange(other.connection_, nullptr)) {}
    PostgresConnection &operator=(PostgresConnection &&other) noexcept {
        if (this != &other) {
            close();
            connection_ = std::exchange(other.connection_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] PostgresResult exec(std::string_view sql) {
        const std::string statement = make_sql(sql);
        return checked_result(PQexec(connection_, statement.c_str()), "PQexec");
    }

    template <std::size_t MaxParameters = 16,
              std::size_t MaxParameterBytes = 4096>
    [[nodiscard]] PostgresResult exec_params(
        std::string_view sql, std::span<const PostgresParam> parameters) {
        std::array<char, MaxParameterBytes> storage{};
        std::array<const char *, MaxParameters> values{};
        const int count = prepare_parameter_values<MaxParameters>(
            parameters, storage, values);
        const std::string statement = make_sql(sql);
        return checked_result(PQexecParams(connection_, statement.c_str(), count,
            nullptr, values.data(), nullptr, nullptr, 0), "PQexecParams");
    }

    void set_nonblocking(bool enabled) {
        if (PQsetnonblocking(connection_, enabled ? 1 : 0) != 0)
            throw PostgresError(PGRES_FATAL_ERROR,
                std::string{"PQsetnonblocking: "} + PQerrorMessage(connection_));
    }

    template <std::size_t MaxParameters = 16,
              std::size_t MaxParameterBytes = 4096>
    void send_params_async(std::string_view sql,
                           std::span<const PostgresParam> parameters) {
        std::array<char, MaxParameterBytes> storage{};
        std::array<const char *, MaxParameters> values{};
        const int count = prepare_parameter_values<MaxParameters>(
            parameters, storage, values);
        const std::string statement = make_sql(sql);
        if (PQsendQueryParams(connection_, statement.c_str(), count, nullptr,
                              values.data(), nullptr, nullptr, 0) != 1)
            throw PostgresError(PGRES_FATAL_ERROR,
                std::string{"PQsendQueryParams: "} + PQerrorMessage(connection_));
    }

    // PQflush: 0 = all output sent, 1 = wait for POLLOUT.
    [[nodiscard]] int flush() {
        const int result = PQflush(connection_);
        if (result < 0)
            throw PostgresError(PGRES_FATAL_ERROR,
                std::string{"PQflush: "} + PQerrorMessage(connection_));
        return result;
    }

    [[nodiscard]] bool consume_input() {
        if (PQconsumeInput(connection_) != 1)
            throw PostgresError(PGRES_FATAL_ERROR,
                std::string{"PQconsumeInput: "} + PQerrorMessage(connection_));
        return true;
    }

    [[nodiscard]] bool busy() const noexcept { return PQisBusy(connection_) != 0; }

    // Returns an empty result when the current async result stream is drained.
    [[nodiscard]] PostgresResult next_result() {
        PGresult *result = PQgetResult(connection_);
        return result == nullptr ? PostgresResult{} :
                                   checked_result(result, "PQgetResult");
    }

    void begin() { (void)exec("BEGIN"); }
    void commit() { (void)exec("COMMIT"); }
    void rollback() { (void)exec("ROLLBACK"); }

    [[nodiscard]] bool healthy() const noexcept {
        return connection_ != nullptr && PQstatus(connection_) == CONNECTION_OK;
    }
    [[nodiscard]] int socket() const noexcept {
        return connection_ != nullptr ? PQsocket(connection_) : -1;
    }
    [[nodiscard]] PGconn *native_handle() const noexcept { return connection_; }

    void close() noexcept {
        if (connection_ != nullptr) {
            PQfinish(connection_);
            connection_ = nullptr;
        }
    }

private:
    [[nodiscard]] static std::string make_sql(std::string_view sql) {
        if (sql.find('\0') != std::string_view::npos)
            throw std::invalid_argument("PostgreSQL SQL contains NUL");
        return std::string{sql};
    }

    template <std::size_t MaxParameters, std::size_t MaxParameterBytes>
    [[nodiscard]] static int prepare_parameter_values(
        std::span<const PostgresParam> parameters,
        std::array<char, MaxParameterBytes> &storage,
        std::array<const char *, MaxParameters> &values) {
        if (parameters.size() > MaxParameters)
            throw std::length_error("PostgreSQL parameter count exceeds configured bound");
        std::size_t offset = 0;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            const auto &parameter = parameters[i];
            if (parameter.is_null) {
                values[i] = nullptr;
                continue;
            }
            if (parameter.value.find('\0') != std::string_view::npos)
                throw std::invalid_argument("PostgreSQL text parameter contains NUL");
            if (offset > storage.size() ||
                parameter.value.size() >= storage.size() - offset)
                throw std::length_error("PostgreSQL parameter bytes exceed configured bound");
            char *destination = storage.data() + offset;
            if (!parameter.value.empty())
                std::memcpy(destination, parameter.value.data(), parameter.value.size());
            destination[parameter.value.size()] = '\0';
            values[i] = destination;
            offset += parameter.value.size() + 1;
        }
        return static_cast<int>(parameters.size());
    }

    [[nodiscard]] PostgresResult checked_result(PGresult *result,
                                                const char *operation) const {
        if (result == nullptr)
            throw PostgresError(PGRES_FATAL_ERROR,
                std::string{operation} + ": " + PQerrorMessage(connection_));
        const ExecStatusType status = PQresultStatus(result);
        if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK)
            return PostgresResult{result};
        const std::string message = PQresultErrorMessage(result);
        PQclear(result);
        throw PostgresError(status, std::string{operation} + ": " + message);
    }

    PGconn *connection_{nullptr};
};

} // namespace drogonx::db
#endif // DROGONX_HAS_LIBPQ

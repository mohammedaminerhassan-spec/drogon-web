#pragma once

#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace drogon
{
namespace orm
{
struct Migration
{
    std::string version;
    std::string name;
    std::string upSql;
    std::string downSql;
};
class MigrationRunner
{
  public:
    explicit MigrationRunner(DbClientPtr client) : client_(std::move(client))
    {
        if (!client_)
        {
            throw UsageError("MigrationRunner requires a non-null DbClient");
        }
    }
    void ensureTable() const
    {
        client_->execSqlSync(ensureTableSql());
    }
    void ensureTable(Deadline deadline) const
    {
        drogon::internal::ScopedQueryDeadline guard(deadline);
        ensureTable();
    }
    std::vector<std::string> appliedVersions(Deadline deadline) const
    {
        drogon::internal::ScopedQueryDeadline guard(deadline);
        return appliedVersions();
    }
    std::vector<std::string> appliedVersions() const
    {
        ensureTable();
        auto result = client_->execSqlSync(
            "SELECT version FROM drogon_schema_migrations ORDER BY version");
        std::vector<std::string> versions;
        versions.reserve(result.size());
        for (auto &row : result)
        {
            if (!row[0].isNull())
            {
                versions.emplace_back(row[0].as<std::string>());
            }
        }
        return versions;
    }
    std::vector<Migration> pending(const std::vector<Migration> &all,
                                   Deadline deadline) const
    {
        drogon::internal::ScopedQueryDeadline guard(deadline);
        return pending(all);
    }
    std::vector<Migration> pending(
        const std::vector<Migration> &all) const
    {
        const auto applied = appliedVersions();
        std::vector<std::string_view> sortedApplied;
        sortedApplied.reserve(applied.size());
        for (const auto &version : applied)
        {
            sortedApplied.emplace_back(version);
        }
        std::sort(sortedApplied.begin(), sortedApplied.end());
        std::vector<Migration> result;
        result.reserve(all.size());
        for (const auto &migration : all)
        {
            if (!std::binary_search(sortedApplied.begin(),
                                    sortedApplied.end(),
                                    std::string_view{migration.version}))
            {
                result.push_back(migration);
            }
        }
        return result;
    }
    bool applyUp(const Migration &migration, Deadline deadline)
    {
        drogon::internal::ScopedQueryDeadline guard(deadline);
        return applyUp(migration);
    }
    bool applyUp(const Migration &migration)
    {
        lastError_.clear();
        if (!validate(migration))
        {
            return false;
        }
        bool applied{false};
        try
        {
            applied = isApplied(migration.version);
        }
        catch (const DrogonDbException &)
        {
            return false;
        }
        catch (const std::exception &e)
        {
            setError(e.what());
            return false;
        }
        if (applied)
        {
            setError("migration already applied: " + migration.version);
            return false;
        }
        return runInTransaction(migration, true);
    }
    bool applyDown(const Migration &migration, Deadline deadline)
    {
        drogon::internal::ScopedQueryDeadline guard(deadline);
        return applyDown(migration);
    }
    bool applyDown(const Migration &migration)
    {
        lastError_.clear();
        if (!validate(migration))
        {
            return false;
        }
        bool applied{false};
        try
        {
            applied = isApplied(migration.version);
        }
        catch (const DrogonDbException &)
        {
            return false;
        }
        catch (const std::exception &e)
        {
            setError(e.what());
            return false;
        }
        if (!applied)
        {
            setError("migration is not applied: " + migration.version);
            return false;
        }
        return runInTransaction(migration, false);
    }
    const std::string &lastError() const noexcept
    {
        return lastError_;
    }
    static std::vector<std::string_view> splitStatementViews(
        std::string_view sql)
    {
        return splitStatementViews(sql, false);
    }
    // backslashEscapes: MySQL's default sql_mode treats the backslash as
    // an escape character inside '...' and "..." string literals; without
    // handling it, 'a\'; DROP TABLE x; --' splits at the wrong quote.
    // No other supported backend escapes with backslash by default.
    static std::vector<std::string_view> splitStatementViews(
        std::string_view sql,
        bool backslashEscapes)
    {
        std::vector<std::string_view> statements;
        const size_t n = sql.size();
        size_t stmtStart = 0;
        size_t i = 0;
        const auto push = [&statements, sql, &stmtStart](size_t end) {
            const auto view = trim(sql.substr(stmtStart, end - stmtStart));
            if (!view.empty())
            {
                statements.push_back(view);
            }
        };
        while (i < n)
        {
            const char c = sql[i];
            if (c == '\'' || c == '"' || c == '`')
            {
                i = skipQuoted(sql, i, c, backslashEscapes);
                continue;
            }
            if (c == '-' && i + 1 < n && sql[i + 1] == '-')
            {
                i += 2;
                while (i < n && sql[i] != '\n')
                {
                    ++i;
                }
                continue;
            }
            if (c == '/' && i + 1 < n && sql[i + 1] == '*')
            {
                i = skipBlockComment(sql, i);
                continue;
            }
            if (c == '$')
            {
                const size_t afterTag = dollarQuoteEnd(sql, i);
                if (afterTag != npos)
                {
                    i = afterTag;
                    continue;
                }
                ++i;
                continue;
            }
            if (c == ';')
            {
                push(i);
                ++i;
                stmtStart = i;
                continue;
            }
            ++i;
        }
        push(n);
        return statements;
    }
    static std::vector<std::string> splitStatements(std::string_view sql)
    {
        const auto views = splitStatementViews(sql);
        std::vector<std::string> statements;
        statements.reserve(views.size());
        for (const auto view : views)
        {
            statements.emplace_back(view.data(), view.size());
        }
        return statements;
    }

  private:
    static constexpr size_t npos = static_cast<size_t>(-1);

    DbClientPtr client_;
    mutable std::string lastError_;

    static std::string_view trim(std::string_view text) noexcept
    {
        while (!text.empty() && isSpace(text.front()))
        {
            text.remove_prefix(1);
        }
        while (!text.empty() && isSpace(text.back()))
        {
            text.remove_suffix(1);
        }
        return text;
    }

    static bool isSpace(char c) noexcept
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
               c == '\v';
    }
    static size_t skipQuoted(std::string_view sql,
                             size_t start,
                             char q,
                             bool backslashEscapes) noexcept
    {
        const size_t n = sql.size();
        size_t i = start + 1;
        while (i < n)
        {
            if (backslashEscapes && sql[i] == '\\' &&
                (q == '\'' || q == '"'))
            {
                // Escape character inside a string literal: skip the next
                // character. Backtick-quoted identifiers are not affected
                // (MySQL does not escape inside them).
                i += 2;
                continue;
            }
            if (sql[i] == q)
            {
                if (i + 1 < n && sql[i + 1] == q)
                {
                    i += 2;
                    continue;
                }
                return i + 1;
            }
            ++i;
        }
        return n;
    }
    static size_t skipBlockComment(std::string_view sql,
                                   size_t start) noexcept
    {
        const size_t n = sql.size();
        size_t i = start + 2;
        size_t depth = 1;
        while (i < n && depth > 0)
        {
            if (sql[i] == '/' && i + 1 < n && sql[i + 1] == '*')
            {
                ++depth;
                i += 2;
            }
            else if (sql[i] == '*' && i + 1 < n && sql[i + 1] == '/')
            {
                --depth;
                i += 2;
            }
            else
            {
                ++i;
            }
        }
        return i;
    }

    static bool isTagStart(char c) noexcept
    {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
               static_cast<unsigned char>(c) >= 0x80;
    }

    static bool isTagChar(char c) noexcept
    {
        return isTagStart(c) || (c >= '0' && c <= '9');
    }
    static size_t dollarQuoteEnd(std::string_view sql,
                                 size_t start) noexcept
    {
        const size_t n = sql.size();
        size_t j = start + 1;
        if (j < n && sql[j] != '$')
        {
            if (!isTagStart(sql[j]))
            {
                return npos;
            }
            while (j < n && isTagChar(sql[j]))
            {
                ++j;
            }
        }
        if (j >= n || sql[j] != '$')
        {
            return npos;
        }
        const auto delimiter = sql.substr(start, j - start + 1);
        const size_t close = sql.find(delimiter, j + 1);
        if (close == std::string_view::npos)
        {
            return n;
        }
        return close + delimiter.size();
    }

    std::string ensureTableSql() const
    {
        switch (client_->type())
        {
            case ClientType::Mysql:
                return "CREATE TABLE IF NOT EXISTS "
                       "drogon_schema_migrations ("
                       "version VARCHAR(64) PRIMARY KEY, "
                       "name TEXT NOT NULL DEFAULT '', "
                       "applied_at TIMESTAMP NOT NULL "
                       "DEFAULT CURRENT_TIMESTAMP)";
            case ClientType::Sqlite3:
                return "CREATE TABLE IF NOT EXISTS "
                       "drogon_schema_migrations ("
                       "version VARCHAR(64) PRIMARY KEY, "
                       "name TEXT NOT NULL DEFAULT '', "
                       "applied_at TEXT NOT NULL DEFAULT (datetime('now')))";
            case ClientType::Oracle:
                // Oracle has no CREATE TABLE IF NOT EXISTS, and
                // isApplied()/appliedVersions() call ensureTable() on
                // every check, so a bare CREATE TABLE would raise
                // ORA-00955 ("name already used by an existing object")
                // from the second call on and make the runner unusable
                // after the first run. A PL/SQL anonymous block swallows
                // ORA-00955 and re-raises anything else.
                return "BEGIN EXECUTE IMMEDIATE "
                       "'CREATE TABLE drogon_schema_migrations "
                       "(version VARCHAR2(64) PRIMARY KEY, "
                       "name VARCHAR2(4000) DEFAULT '''' NOT NULL, "
                       "applied_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP "
                       "NOT NULL)'; "
                       "EXCEPTION WHEN OTHERS THEN "
                       "IF SQLCODE != -955 THEN RAISE; END IF; "
                       "END;";
            case ClientType::Mssql:
                return "IF OBJECT_ID('drogon_schema_migrations', 'U') "
                       "IS NULL CREATE TABLE drogon_schema_migrations ("
                       "version VARCHAR(64) PRIMARY KEY, "
                       "name NVARCHAR(4000) NOT NULL DEFAULT '', "
                       "applied_at DATETIME2 NOT NULL "
                       "DEFAULT SYSUTCDATETIME())";
            case ClientType::PostgreSQL:
            default:
                return "CREATE TABLE IF NOT EXISTS "
                       "drogon_schema_migrations ("
                       "version VARCHAR(64) PRIMARY KEY, "
                       "name TEXT NOT NULL DEFAULT '', "
                       "applied_at TIMESTAMPTZ NOT NULL DEFAULT now())";
        }
    }
    const char *placeholder1() const noexcept
    {
        return client_->type() == ClientType::PostgreSQL ? "$1" : "?";
    }

    const char *placeholder2() const noexcept
    {
        return client_->type() == ClientType::PostgreSQL ? "$2" : "?";
    }

    bool validate(const Migration &migration) const
    {
        if (migration.version.empty())
        {
            setError("migration version must not be empty");
            return false;
        }
        if (migration.version.size() > 64)
        {
            setError("migration version exceeds VARCHAR(64): " +
                     migration.version);
            return false;
        }
        return true;
    }

    bool isApplied(const std::string &version) const
    {
        try
        {
            ensureTable();
            auto result = client_->execSqlSync(
                std::string{"SELECT 1 FROM drogon_schema_migrations "
                            "WHERE version = "} +
                    placeholder1(),
                version);
            return result.size() > 0;
        }
        catch (const DrogonDbException &e)
        {
            setError(describe(e));
            throw;
        }
        return false;
    }

    void setError(std::string message) const
    {
        lastError_ = std::move(message);
    }

    static std::string describe(const DrogonDbException &e)
    {
        const char *text = e.base().what();
        if (text != nullptr && *text != '\0')
        {
            return std::string{text};
        }
        return std::string{"database operation failed"};
    }
    bool runInTransaction(const Migration &migration, bool isUp)
    {
        const std::string &sqlText = isUp ? migration.upSql : migration.downSql;
        const auto statements = splitStatementViews(
            sqlText, client_->type() == ClientType::Mysql);

        const auto commitPromise = std::make_shared<std::promise<bool>>();
        auto commitFuture = commitPromise->get_future();
        std::shared_ptr<Transaction> trans;
        try
        {
            trans = client_->newTransaction(
                drogon::internal::currentQueryDeadline(),
                [commitPromise](bool committed) {
                    try
                    {
                        commitPromise->set_value(committed);
                    }
                    catch (const std::future_error &)
                    {
                    }
                });
        }
        catch (const DrogonDbException &e)
        {
            setError(describe(e));
            return false;
        }
        catch (const std::exception &e)
        {
            setError(e.what());
            return false;
        }

        try
        {
            if (client_->type() == ClientType::PostgreSQL)
            {
                trans->execSqlSync(
                    "SELECT pg_advisory_xact_lock(hashtext("
                    "'drogon_schema_migrations'))");
                // Two processes can pass the pre-transaction isApplied()
                // check at the same time. Re-check inside the transaction,
                // after the advisory xact lock has serialized them, so the
                // loser does not re-execute the migration SQL (with its
                // non-idempotent side effects) before failing on the PK
                // insert of the version row.
                const auto recheck = trans->execSqlSync(
                    std::string{"SELECT 1 FROM drogon_schema_migrations "
                                "WHERE version = "} +
                    placeholder1(),
                    migration.version);
                const bool nowApplied = recheck.size() > 0;
                if (nowApplied == isUp)
                {
                    // applyUp: somebody applied it while we waited for the
                    // lock; applyDown: somebody removed it while we waited.
                    trans->rollback();
                    trans.reset();
                    setError(isUp ? "migration already applied: " +
                                        migration.version
                                  : "migration is not applied: " +
                                        migration.version);
                    return false;
                }
            }
            for (const auto statement : statements)
            {
                trans->execSqlSync(
                    std::string{statement.data(), statement.size()});
            }
            if (isUp)
            {
                trans->execSqlSync(
                    std::string{"INSERT INTO drogon_schema_migrations "
                                "(version, name) VALUES ("} +
                        placeholder1() + ", " + placeholder2() + ")",
                    migration.version,
                    migration.name);
            }
            else
            {
                trans->execSqlSync(
                    std::string{"DELETE FROM drogon_schema_migrations "
                                "WHERE version = "} +
                        placeholder1(),
                    migration.version);
            }
        }
        catch (const DrogonDbException &e)
        {
            setError(describe(e));
            trans->rollback();
            trans.reset();
            return false;
        }
        catch (const std::exception &e)
        {
            setError(e.what() != nullptr ? e.what() : "migration failed");
            trans->rollback();
            trans.reset();
            return false;
        }
        trans->commit();
        trans.reset();
        std::chrono::duration<double> commitWait{30.0};
        if (const auto remaining = drogon::internal::deadlineRemaining(
                drogon::internal::currentQueryDeadline()))
        {
            if (*remaining < commitWait)
            {
                commitWait = *remaining;
            }
        }
        if (commitFuture.wait_for(commitWait) !=
            std::future_status::ready)
        {
            setError("commit outcome unknown (timed out waiting for the "
                     "commit callback); check appliedVersions() for " +
                     migration.version +
                     " before retrying");
            return false;
        }
        if (!commitFuture.get())
        {
            setError("commit failed for migration " + migration.version);
            return false;
        }
        return true;
    }
};

}
}

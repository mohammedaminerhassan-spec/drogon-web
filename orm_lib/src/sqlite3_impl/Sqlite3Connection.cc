#include "Sqlite3Connection.h"
#include "Sqlite3ResultImpl.h"
#include <drogon/orm/Exception.h>
#include <drogon/utils/Utilities.h>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <cctype>
#include <exception>
#include <mutex>
#include <regex>

using namespace drogon;
using namespace drogon::orm;

namespace
{

// Default busy timeout: SQLite's own default is 0, which turns any lock
// contention into an instant SQLITE_BUSY. Override (or disable with 0)
// via the "busy_timeout" connection-string parameter (milliseconds).
constexpr long kDefaultSqliteBusyTimeoutMs = 5000;

}  // namespace

std::once_flag Sqlite3Connection::once_;

void Sqlite3Connection::onError(
    const std::string_view &sql,
    const std::function<void(const std::exception_ptr &)> &exceptCallback,
    const int &extendedErrcode)
{
    int errcode = extendedErrcode & 0xFF;
#define ORM_ERR_CASE(code, type)                                    \
    case code:                                                      \
    {                                                               \
        auto exceptPtr = std::make_exception_ptr(                   \
            drogon::orm::type(sqlite3_errmsg(connectionPtr_.get()), \
                              std::string{sql},                     \
                              errcode,                              \
                              extendedErrcode));                    \
        exceptCallback(exceptPtr);                                  \
        return;                                                     \
    };
    switch (extendedErrcode)
    {
        ORM_ERR_CASE(SQLITE_CONSTRAINT_NOTNULL, NotNullViolation)
        ORM_ERR_CASE(SQLITE_CONSTRAINT_FOREIGNKEY, ForeignKeyViolation)
        ORM_ERR_CASE(SQLITE_CONSTRAINT_PRIMARYKEY, UniqueViolation)
        ORM_ERR_CASE(SQLITE_CONSTRAINT_UNIQUE, UniqueViolation)
        ORM_ERR_CASE(SQLITE_CONSTRAINT_CHECK, CheckViolation)
    }
    switch (errcode)
    {
        ORM_ERR_CASE(SQLITE_MISMATCH, DataException)
        ORM_ERR_CASE(SQLITE_CONSTRAINT, IntegrityConstraintViolation)
        ORM_ERR_CASE(SQLITE_PERM, InsufficientPrivilege)
        ORM_ERR_CASE(SQLITE_AUTH, InsufficientPrivilege)
        ORM_ERR_CASE(SQLITE_NOMEM, OutOfMemory)
        ORM_ERR_CASE(SQLITE_FULL, DiskFull)
    }
#undef ORM_ERR_CASE

    auto exceptPtr =
        std::make_exception_ptr(SqlError(sqlite3_errmsg(connectionPtr_.get()),
                                         std::string{sql},
                                         errcode,
                                         extendedErrcode));
    exceptCallback(exceptPtr);
}

Sqlite3Connection::Sqlite3Connection(
    ultrantor::EventLoop *loop,
    const std::string &connInfo,
    const std::shared_ptr<SharedMutex> &sharedMutex,
    const std::vector<std::string> &initializationQueries)
    : DbConnection(loop),
      sharedMutexPtr_(sharedMutex),
      connInfo_(connInfo),
      initializationQueries_(initializationQueries)
{
}

void Sqlite3Connection::init()
{
    loopThread_.run();
    loop_ = loopThread_.getLoop();
    std::call_once(once_, []() {
        auto ret = sqlite3_config(SQLITE_CONFIG_MULTITHREAD);
        if (ret != SQLITE_OK)
        {
            LOG_FATAL << "SQLITE_CONFIG_MULTITHREAD is not supported!";
        }
    });
    auto connParams = parseConnString(connInfo_);
    std::string filename;
    long busyTimeoutMs = kDefaultSqliteBusyTimeoutMs;
    std::string journalMode;
    for (auto const &kv : connParams)
    {
        auto key = kv.first;
        auto value = kv.second;
        std::transform(key.begin(),
                       key.end(),
                       key.begin(),
                       [](unsigned char c) { return tolower(c); });
        if (key == "filename")
        {
            filename = value;
        }
        else if (key == "busy_timeout")
        {
            busyTimeoutMs = strtol(value.c_str(), nullptr, 10);
            if (busyTimeoutMs < 0)
            {
                busyTimeoutMs = 0;
            }
        }
        else if (key == "journal_mode")
        {
            // Only alphabetic mode names (wal/delete/truncate/persist/
            // memory/off) are accepted: the PRAGMA is not parameterizable
            // and the value ends up in SQL text.
            bool alphabetic = !value.empty();
            for (char c : value)
            {
                alphabetic = alphabetic &&
                             ((c >= 'a' && c <= 'z') ||
                              (c >= 'A' && c <= 'Z'));
            }
            if (alphabetic)
            {
                journalMode = value;
            }
            else
            {
                LOG_ERROR << "Ignoring invalid journal_mode value in "
                             "SQLite connection info";
            }
        }
    }
    loop_->runInLoop([this,
                      filename = std::move(filename),
                      busyTimeoutMs,
                      journalMode = std::move(journalMode)]() {
        sqlite3 *tmp = nullptr;
        auto ret = sqlite3_open(filename.data(), &tmp);
        connectionPtr_ = std::shared_ptr<sqlite3>(tmp, [](sqlite3 *ptr) {
            sqlite3_close_v2(ptr);
        });
        auto thisPtr = shared_from_this();
        if (ret != SQLITE_OK)
        {
            LOG_FATAL << sqlite3_errmsg(connectionPtr_.get());
            closeCallback_(thisPtr);
        }
        else
        {
            sqlite3_extended_result_codes(tmp, true);
            // Wait (bounded) for a locked database instead of failing
            // instantly with SQLITE_BUSY.
            if (busyTimeoutMs > 0)
            {
                sqlite3_busy_timeout(
                    tmp, static_cast<int>(busyTimeoutMs));
            }
            // WAL by default (documented, overridable via the
            // journal_mode connection-string parameter): readers do not
            // block the writer and the writer does not block readers.
            // In-memory databases stay in memory mode (the PRAGMA is a
            // no-op there). A failure here is not fatal: SQLite keeps
            // its default journal mode.
            const std::string journalPragma =
                journalMode.empty()
                    ? std::string("PRAGMA journal_mode=WAL")
                    : "PRAGMA journal_mode=" + journalMode;
            char *journalErrorMessage = nullptr;
            if (sqlite3_exec(tmp,
                             journalPragma.c_str(),
                             nullptr,
                             nullptr,
                             &journalErrorMessage) != SQLITE_OK)
            {
                LOG_ERROR << "Failed to set SQLite journal mode ("
                          << journalPragma << "): "
                          << (journalErrorMessage ? journalErrorMessage
                                                  : sqlite3_errmsg(tmp));
                sqlite3_free(journalErrorMessage);
            }
            for (const auto &query : initializationQueries_)
            {
                char *errorMessage = nullptr;
                ret = sqlite3_exec(
                    tmp, query.c_str(), nullptr, nullptr, &errorMessage);
                if (ret != SQLITE_OK)
                {
                    LOG_ERROR
                        << "Failed to initialize SQLite connection: "
                        << (errorMessage ? errorMessage : sqlite3_errmsg(tmp))
                        << "; query: " << query;
                    sqlite3_free(errorMessage);
                    closeCallback_(thisPtr);
                    return;
                }
            }
            status_ = ConnectStatus::Ok;
            okCallback_(thisPtr);
        }
    });
}

void Sqlite3Connection::execSql(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback)
{
    execSqlWithDeadline(std::move(sql),
                        paraNum,
                        std::move(parameters),
                        std::move(length),
                        std::move(format),
                        std::move(rcb),
                        std::move(exceptCallback),
                        Deadline::none());
}

void Sqlite3Connection::execSqlWithDeadline(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback,
    Deadline deadline)
{
    auto thisPtr = shared_from_this();
    loopThread_.getLoop()->queueInLoop(
        [thisPtr,
         sql = std::move(sql),
         paraNum,
         parameters = std::move(parameters),
         length = std::move(length),
         format = std::move(format),
         rcb = std::move(rcb),
         exceptCallback = std::move(exceptCallback),
         deadline]() mutable {
            thisPtr->execSqlInQueue(sql,
                                    paraNum,
                                    parameters,
                                    length,
                                    format,
                                    rcb,
                                    exceptCallback,
                                    deadline);
        });
}

void Sqlite3Connection::execSqlInQueue(
    const std::string_view &sql,
    size_t paraNum,
    const std::vector<const char *> &parameters,
    const std::vector<int> &length,
    const std::vector<int> &format,
    const ResultCallback &rcb,
    const std::function<void(const std::exception_ptr &)> &exceptCallback,
    Deadline deadline)
{
    LOG_TRACE << "sql:" << sql;
    if (status_ != ConnectStatus::Ok)
    {
        LOG_ERROR << "Connection is not ready";
        auto exceptPtr =
            std::make_exception_ptr(drogon::orm::BrokenConnection());
        exceptCallback(exceptPtr);
        return;
    }
    if (drogon::internal::deadlineExpired(deadline))
    {
        exceptCallback(std::make_exception_ptr(TimeoutError(
            "SQL execution deadline exceeded before dispatch")));
        if (idleCb_)
        {
            idleCb_();
        }
        return;
    }
    std::shared_ptr<sqlite3_stmt> stmtPtr;
    std::shared_ptr<const Sqlite3ResultImpl::PreparedMeta> cachedMeta;
    bool newStmt = false;
    if (paraNum > 0)
    {
        auto iter = stmtsMap_.find(sql);
        if (iter != stmtsMap_.end())
        {
            stmtPtr = iter->second.stmt;
            cachedMeta = iter->second.meta;
            stmtsLru_.splice(stmtsLru_.begin(), stmtsLru_, iter->second.lruIt);
        }
    }
    if (!stmtPtr)
    {
        sqlite3_stmt *stmt = nullptr;
        newStmt = true;
        const char *remaining;
        auto ret = sqlite3_prepare_v2(connectionPtr_.get(),
                                      sql.data(),
                                      static_cast<int>(sql.size()),
                                      &stmt,
                                      &remaining);
        stmtPtr = stmt ? std::shared_ptr<sqlite3_stmt>(stmt,
                                                       [](sqlite3_stmt *p) {
                                                           sqlite3_finalize(p);
                                                       })
                       : nullptr;
        if (ret != SQLITE_OK || !stmtPtr)
        {
            int ext_ret = sqlite3_extended_errcode(connectionPtr_.get());
            onError(sql, exceptCallback, ext_ret);
            if (idleCb_)
            {
                idleCb_();
            }
            return;
        }
        if (!std::all_of(remaining, sql.data() + sql.size(), [](char ch) {
                return std::isspace(static_cast<unsigned char>(ch));
            }))
        {
            auto exceptPtr = std::make_exception_ptr(SqlError(
                "Multiple semicolon separated statements are unsupported",
                std::string{sql}));
            exceptCallback(exceptPtr);
            if (idleCb_)
            {
                idleCb_();
            }
            return;
        }
    }
    assert(stmtPtr);
    auto stmt = stmtPtr.get();
    if (sqlite3_bind_parameter_count(stmt) != (int)parameters.size())
    {
        auto exceptPtr = std::make_exception_ptr(
            SqlError("The number of parameters does not match the number of "
                     "placeholders",
                     std::string{sql}));
        exceptCallback(exceptPtr);
        if (idleCb_)
        {
            idleCb_();
        }
        return;
    }
    for (int i = 0; i < (int)parameters.size(); ++i)
    {
        int bindRet{SQLITE_OK};
        switch (format[i])
        {
            case Sqlite3TypeChar:
                bindRet = sqlite3_bind_int(stmt, i + 1, *(char *)parameters[i]);
                break;
            case Sqlite3TypeShort:
                bindRet =
                    sqlite3_bind_int(stmt, i + 1, *(short *)parameters[i]);
                break;
            case Sqlite3TypeInt:
                bindRet =
                    sqlite3_bind_int(stmt, i + 1, *(int32_t *)parameters[i]);
                break;
            case Sqlite3TypeInt64:
                bindRet =
                    sqlite3_bind_int64(stmt, i + 1, *(int64_t *)parameters[i]);
                break;
            case Sqlite3TypeUChar:
                bindRet = sqlite3_bind_int(
                    stmt, i + 1, static_cast<int>(*(unsigned char *)parameters[i]));
                break;
            case Sqlite3TypeUShort:
                bindRet = sqlite3_bind_int(
                    stmt, i + 1, static_cast<int>(*(uint16_t *)parameters[i]));
                break;
            case Sqlite3TypeULong:
                bindRet = sqlite3_bind_int64(
                    stmt, i + 1, static_cast<int64_t>(*(uint32_t *)parameters[i]));
                break;
            case Sqlite3TypeULongLong:
                bindRet = sqlite3_bind_int64(
                    stmt,
                    i + 1,
                    static_cast<int64_t>(*(uint64_t *)parameters[i]));
                break;
            case Sqlite3TypeDouble:
                bindRet =
                    sqlite3_bind_double(stmt, i + 1, *(double *)parameters[i]);
                break;
            case Sqlite3TypeText:
                bindRet = sqlite3_bind_text(
                    stmt, i + 1, parameters[i], length[i], SQLITE_STATIC);
                break;
            case Sqlite3TypeBlob:
                bindRet = sqlite3_bind_blob(
                    stmt, i + 1, parameters[i], length[i], SQLITE_STATIC);
                break;
            case Sqlite3TypeNull:
                bindRet = sqlite3_bind_null(stmt, i + 1);
                break;
            default:
                LOG_FATAL << "SQLite does not recognize the parameter type";
                abort();
        }
        if (bindRet != SQLITE_OK)
        {
            int eret = sqlite3_extended_errcode(connectionPtr_.get());
            onError(sql, exceptCallback, eret);
            sqlite3_reset(stmt);
            if (idleCb_)
            {
                idleCb_();
            }
            return;
        }
    }
    int r, er;
    int columnNum = sqlite3_column_count(stmt);
    auto resultPtr = std::make_shared<Sqlite3ResultImpl>();
    resultPtr->setColumnCount(static_cast<size_t>(columnNum));
    std::shared_ptr<const Sqlite3ResultImpl::PreparedMeta> activeMeta =
        cachedMeta;
    if (!activeMeta)
    {
        auto built = std::make_shared<Sqlite3ResultImpl::PreparedMeta>();
        built->columnNames.reserve(static_cast<size_t>(columnNum));
        built->columnNamesMap.reserve(static_cast<size_t>(columnNum) * 2);
        for (int i = 0; i < columnNum; ++i)
        {
            auto name = std::string(sqlite3_column_name(stmt, i));
            std::transform(name.begin(),
                           name.end(),
                           name.begin(),
                           [](unsigned char c) { return tolower(c); });
            LOG_TRACE << "column name:" << name;
            built->columnNamesMap.insert({name, i});
            built->columnNames.push_back(std::move(name));
        }
        activeMeta = std::move(built);
    }
    resultPtr->meta_ = activeMeta;
    const bool hasDeadline = !deadline.isNone();
    if (hasDeadline)
    {
        sqlite3_progress_handler(
            connectionPtr_.get(),
            1000,
            [](void *userData) {
                auto *activeDeadline = static_cast<Deadline *>(userData);
                return (activeDeadline != nullptr &&
                        activeDeadline->expired())
                           ? 1
                           : 0;
            },
            &deadline);
    }
    if (sqlite3_stmt_readonly(stmt))
    {
        std::shared_lock<SharedMutex> lock(*sharedMutexPtr_);
        r = stmtStep(stmt, resultPtr, columnNum);
        if (r != SQLITE_DONE)
        {
            er = sqlite3_extended_errcode(connectionPtr_.get());
        }
        sqlite3_reset(stmt);
    }
    else
    {
        std::unique_lock<SharedMutex> lock(*sharedMutexPtr_);
        r = stmtStep(stmt, resultPtr, columnNum);
        if (r == SQLITE_DONE)
        {
            resultPtr->affectedRows_ = sqlite3_changes(connectionPtr_.get());
            resultPtr->insertId_ =
                sqlite3_last_insert_rowid(connectionPtr_.get());
        }
        else
        {
            er = sqlite3_extended_errcode(connectionPtr_.get());
        }
        sqlite3_reset(stmt);
    }
    if (hasDeadline)
    {
        sqlite3_progress_handler(connectionPtr_.get(), 0, nullptr, nullptr);
    }

    if (r != SQLITE_DONE)
    {
        if (r == SQLITE_INTERRUPT && hasDeadline && deadline.expired())
        {
            exceptCallback(std::make_exception_ptr(TimeoutError(
                "SQL execution deadline exceeded")));
            sqlite3_reset(stmt);
            if (idleCb_)
            {
                idleCb_();
            }
            return;
        }
        onError(sql, exceptCallback, er);
        sqlite3_reset(stmt);
        if (idleCb_)
        {
            idleCb_();
        }
        return;
    }
    if (paraNum > 0 && newStmt)
    {
        if (kMaxCachedStmts != 0 && stmts_.size() >= kMaxCachedStmts &&
            !stmtsLru_.empty())
        {
            const std::string victim{stmtsLru_.back()};
            stmtsLru_.pop_back();
            stmtsMap_.erase(std::string_view{victim.data(), victim.size()});
            auto victimIt = stmts_.find(victim);
            if (victimIt != stmts_.end())
            {
                stmts_.erase(victimIt);
            }
        }
        auto r = stmts_.insert(std::string{sql});
        const std::string_view key{r.first->data(), r.first->size()};
        if (r.second)
        {
            stmtsLru_.push_front(key);
            stmtsMap_.emplace(
                key, StmtCacheEntry{stmtPtr, stmtsLru_.begin(), activeMeta});
        }
        else
        {
            auto iter = stmtsMap_.find(key);
            if (iter == stmtsMap_.end())
            {
                stmtsLru_.push_front(key);
                stmtsMap_.emplace(
                    key,
                    StmtCacheEntry{stmtPtr, stmtsLru_.begin(), activeMeta});
            }
        }
    }
    try
    {
        rcb(Result(std::move(resultPtr)));
    }
    catch (const std::exception &e)
    {
        // A throwing user callback must not skip the idle transition
        // below, or the connection stays stuck in the working state and
        // the pool slot leaks.
        LOG_ERROR << "SQLite result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "SQLite result callback threw an unknown exception";
    }
    if (idleCb_)
    {
        idleCb_();
    }
}

int Sqlite3Connection::stmtStep(
    sqlite3_stmt *stmt,
    const std::shared_ptr<Sqlite3ResultImpl> &resultPtr,
    int columnNum)
{
    int r;
    while ((r = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        for (int i = 0; i < columnNum; ++i)
        {
            switch (sqlite3_column_type(stmt, i))
            {
                case SQLITE_INTEGER:
                {
                    char buffer[32];
                    const int len =
                        std::snprintf(buffer,
                                      sizeof(buffer),
                                      "%lld",
                                      static_cast<long long>(
                                          sqlite3_column_int64(stmt, i)));
                    resultPtr->appendCell(
                        buffer, len > 0 ? static_cast<size_t>(len) : 0);
                    break;
                }
                case SQLITE_FLOAT:
                {
                    char buffer[64];
                    const double value = sqlite3_column_double(stmt, i);
                    const int len =
                        std::snprintf(buffer, sizeof(buffer), "%.17g", value);
                    if (len < 0 || static_cast<size_t>(len) >= sizeof(buffer))
                    {
                        const std::string text = std::to_string(value);
                        resultPtr->appendCell(text.data(), text.size());
                    }
                    else
                    {
                        resultPtr->appendCell(buffer, static_cast<size_t>(len));
                    }
                    break;
                }
                case SQLITE_TEXT:
                {
                    const char *buf =
                        reinterpret_cast<const char *>(
                            sqlite3_column_text(stmt, i));
                    const size_t len =
                        static_cast<size_t>(sqlite3_column_bytes(stmt, i));
                    resultPtr->appendCell(buf, buf != nullptr ? len : 0);
                    break;
                }
                case SQLITE_BLOB:
                {
                    const char *buf =
                        reinterpret_cast<const char *>(
                            sqlite3_column_blob(stmt, i));
                    const size_t len =
                        static_cast<size_t>(sqlite3_column_bytes(stmt, i));
                    resultPtr->appendCell(buf, buf != nullptr ? len : 0);
                }
                break;
                case SQLITE_NULL:
                    resultPtr->appendNullCell();
                    break;
            }
        }
    }
    return r;
}

bool Sqlite3Connection::hasActiveTransaction() const
{
    loop_->assertInLoopThread();
    return connectionPtr_ && sqlite3_get_autocommit(connectionPtr_.get()) == 0;
}

void Sqlite3Connection::invalidate()
{
    loop_->assertInLoopThread();
    if (status_ != ConnectStatus::Ok)
        return;
    status_ = ConnectStatus::Bad;
    stmtsMap_.clear();
    stmts_.clear();
    stmtsLru_.clear();
    closeCallback_(shared_from_this());
}

void Sqlite3Connection::disconnect()
{
    std::promise<int> pro;
    auto f = pro.get_future();
    auto thisPtr = shared_from_this();
    std::weak_ptr<Sqlite3Connection> weakPtr = thisPtr;
    loopThread_.getLoop()->runInLoop([weakPtr, &pro]() {
        {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            thisPtr->status_ = ConnectStatus::Bad;
            thisPtr->connectionPtr_.reset();
        }
        pro.set_value(1);
    });
    f.get();
}

#if defined(DROGON_USE_ODBC)

#include "OdbcConnection.h"
#include "OdbcResultImpl.h"
#include <drogon/orm/Exception.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <string>
#include <utility>

using namespace drogon;
using namespace drogon::orm;

namespace
{

std::shared_ptr<SQLHSTMT> makeStmtHolder(SQLHSTMT stmt)
{
    return std::shared_ptr<SQLHSTMT>(
        new SQLHSTMT(stmt), [](SQLHSTMT *holder) {
            if (holder != nullptr && *holder != SQL_NULL_HSTMT)
            {
                SQLFreeHandle(SQL_HANDLE_STMT, *holder);
            }
            delete holder;
        });
}

std::string_view trimView(std::string_view text) noexcept
{
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.front())) != 0)
    {
        text.remove_prefix(1);
    }
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.back())) != 0)
    {
        text.remove_suffix(1);
    }
    return text;
}

std::string lowerCopy(std::string_view text)
{
    std::string ret{text};
    std::transform(ret.begin(),
                   ret.end(),
                   ret.begin(),
                   [](unsigned char c) { return tolower(c); });
    return ret;
}

}

OdbcConnection::TransactionControl
OdbcConnection::classifyTransactionControl(std::string_view sql)
{
    auto text = trimView(sql);
    if (!text.empty() && text.back() == ';')
    {
        text = trimView(text.substr(0, text.size() - 1));
    }
    if (text.size() == 6 && lowerCopy(text) == "commit")
    {
        return TransactionControl::Commit;
    }
    if (text.size() == 8 && lowerCopy(text) == "rollback")
    {
        return TransactionControl::Rollback;
    }
    if (text.size() >= 5)
    {
        auto head = lowerCopy(text.substr(0, 5));
        if (head == "begin" &&
            (text.size() == 5 || text[5] == ' ' || text[5] == '\t' ||
             text[5] == '\r' || text[5] == '\n'))
        {
            const auto rest = trimView(text.substr(5));
            if (rest.empty() ||
                (rest.size() == 11 && lowerCopy(rest) == "transaction") ||
                (rest.size() == 4 && lowerCopy(rest) == "work"))
            {
                return TransactionControl::Begin;
            }
        }
    }
    return TransactionControl::None;
}

namespace
{

bool odbcOk(SQLRETURN ret)
{
    return ret == SQL_SUCCESS || ret == SQL_SUCCESS_WITH_INFO;
}

struct DiagInfo
{
    std::string state;
    SQLINTEGER native{0};
    std::string message;
};

DiagInfo readDiag(SQLSMALLINT handleType, SQLHANDLE handle)
{
    DiagInfo info;
    if (handle == SQL_NULL_HANDLE)
    {
        return info;
    }
    char stateBuf[16] = {};
    char msgBuf[512] = {};
    SQLSMALLINT msgLen = 0;
    auto ret = SQLGetDiagRec(handleType,
                             handle,
                             1,
                             reinterpret_cast<SQLCHAR *>(stateBuf),
                             &info.native,
                             reinterpret_cast<SQLCHAR *>(msgBuf),
                             static_cast<SQLINTEGER>(sizeof(msgBuf)),
                             &msgLen);
    if (odbcOk(ret))
    {
        info.state = std::string(stateBuf);
        info.message = std::string(msgBuf);
    }
    return info;
}

SqlType odbcTypeToSqlType(SQLSMALLINT dataType, const char **nativeName)
{
    switch (dataType)
    {
        case SQL_TINYINT:
        case SQL_SMALLINT:
        case SQL_INTEGER:
        case SQL_BIGINT:
            *nativeName = dataType == SQL_TINYINT   ? "TINYINT"
                          : dataType == SQL_SMALLINT ? "SMALLINT"
                          : dataType == SQL_BIGINT   ? "BIGINT"
                                                     : "INTEGER";
            return SqlType::Int;
        case SQL_FLOAT:
            *nativeName = "FLOAT";
            return SqlType::Float;
        case SQL_REAL:
            *nativeName = "REAL";
            return SqlType::Float;
        case SQL_DOUBLE:
            *nativeName = "DOUBLE";
            return SqlType::Double;
        case SQL_DECIMAL:
            *nativeName = "DECIMAL";
            return SqlType::Decimal;
        case SQL_NUMERIC:
            *nativeName = "NUMERIC";
            return SqlType::Decimal;
        case SQL_BIT:
            *nativeName = "BIT";
            return SqlType::Bool;
#if defined(SQL_BINARY)
        case SQL_BINARY:
            *nativeName = "BINARY";
            return SqlType::Binary;
#endif
        case SQL_VARBINARY:
            *nativeName = "VARBINARY";
            return SqlType::Binary;
        case SQL_LONGVARBINARY:
            *nativeName = "LONGVARBINARY";
            return SqlType::Binary;
        case SQL_TYPE_DATE:
            *nativeName = "DATE";
            return SqlType::Date;
        case SQL_TYPE_TIME:
            *nativeName = "TIME";
            return SqlType::Time;
        case SQL_TYPE_TIMESTAMP:
            *nativeName = "TIMESTAMP";
            return SqlType::Timestamp;
        case SQL_CHAR:
            *nativeName = "CHAR";
            return SqlType::String;
        case SQL_VARCHAR:
            *nativeName = "VARCHAR";
            return SqlType::String;
        case SQL_LONGVARCHAR:
            *nativeName = "LONGVARCHAR";
            return SqlType::String;
        default:
            *nativeName = "UNKNOWN";
            return SqlType::Unknown;
    }
}

bool hasSqlStateClass(const std::string &state, const char *prefix)
{
    return state.size() >= 2 && state[0] == prefix[0] && state[1] == prefix[1];
}

}

OdbcConnection::EnvHolder::~EnvHolder()
{
    if (env != SQL_NULL_HANDLE)
    {
        SQLFreeHandle(SQL_HANDLE_ENV, env);
        env = SQL_NULL_HANDLE;
    }
}

OdbcConnection::DbcHolder::~DbcHolder()
{
    if (dbc != SQL_NULL_HANDLE)
    {
        SQLDisconnect(dbc);
        SQLFreeHandle(SQL_HANDLE_DBC, dbc);
        dbc = SQL_NULL_HANDLE;
    }
}

std::shared_ptr<OdbcConnection::EnvHolder> OdbcConnection::sharedEnv()
{
    static std::shared_ptr<EnvHolder> env = []() {
        auto holder = std::make_shared<EnvHolder>();
        if (odbcOk(SQLAllocHandle(SQL_HANDLE_ENV,
                                  SQL_NULL_HANDLE,
                                  &holder->env)))
        {
            SQLSetEnvAttr(holder->env,
                          SQL_ATTR_ODBC_VERSION,
                          reinterpret_cast<SQLPOINTER>(
                              static_cast<uintptr_t>(SQL_OV_ODBC3)),
                          SQL_IS_INTEGER);
        }
        return holder;
    }();
    return env;
}

std::exception_ptr OdbcConnection::makeError(SQLSMALLINT handleType,
                                             SQLHANDLE handle,
                                             std::string_view sql) const
{
    const auto diag = readDiag(handleType, handle);
    const std::string queryString{sql};
    std::string message = diag.message;
    if (message.empty())
    {
        message = "ODBC statement failed";
    }
    const std::string &state = diag.state;

    if (state == "23502")
    {
        return std::make_exception_ptr(
            NotNullViolation(message, queryString, state.c_str()));
    }
    if (state == "23503")
    {
        return std::make_exception_ptr(
            ForeignKeyViolation(message, queryString, state.c_str()));
    }
    if (state == "23505")
    {
        return std::make_exception_ptr(
            UniqueViolation(message, queryString, state.c_str()));
    }
    if (state == "23514")
    {
        return std::make_exception_ptr(
            CheckViolation(message, queryString, state.c_str()));
    }
    if (state == "40001")
    {
        return std::make_exception_ptr(DeadlockDetected(message));
    }
    if (hasSqlStateClass(state, "22"))
    {
        return std::make_exception_ptr(
            DataException(message, queryString, state.c_str()));
    }
    if (hasSqlStateClass(state, "23"))
    {
        return std::make_exception_ptr(IntegrityConstraintViolation(
            message, queryString, state.c_str()));
    }
    if (state == "28000" || state == "42501")
    {
        return std::make_exception_ptr(
            InsufficientPrivilege(message, queryString, state.c_str()));
    }
    if (state == "53100")
    {
        return std::make_exception_ptr(
            DiskFull(message, queryString, state.c_str()));
    }
    if (state == "53200")
    {
        return std::make_exception_ptr(
            OutOfMemory(message, queryString, state.c_str()));
    }
    const long native = static_cast<long>(diag.native);
    if (native == 1 || native == 2601 || native == 2627)
    {
        return std::make_exception_ptr(
            UniqueViolation(message, queryString, state.c_str()));
    }
    if (native == 1400 || native == 515)
    {
        return std::make_exception_ptr(
            NotNullViolation(message, queryString, state.c_str()));
    }
    if (native == 2291 || native == 2292 || native == 547)
    {
        return std::make_exception_ptr(
            ForeignKeyViolation(message, queryString, state.c_str()));
    }
    if (native == 2290)
    {
        return std::make_exception_ptr(
            CheckViolation(message, queryString, state.c_str()));
    }
    if (native == 8152 || native == 2628)
    {
        return std::make_exception_ptr(
            DataException(message, queryString, state.c_str()));
    }
    if (native == 904 || native == 207)
    {
        return std::make_exception_ptr(
            UndefinedColumn(message, queryString, state.c_str()));
    }
    if (native == 942 || native == 208)
    {
        return std::make_exception_ptr(
            UndefinedTable(message, queryString, state.c_str()));
    }
    if (native == 900 || native == 903 || native == 920 || native == 102 ||
        native == 156)
    {
        return std::make_exception_ptr(
            SyntaxError(message, queryString, state.c_str()));
    }
    if (native == 1017 || native == 18456)
    {
        return std::make_exception_ptr(
            InsufficientPrivilege(message, queryString, state.c_str()));
    }

    std::string fullMessage = message;
    if (!state.empty())
    {
        fullMessage += " [SQLSTATE " + state;
        if (diag.native != 0)
        {
            fullMessage += " native " + std::to_string(diag.native);
        }
        fullMessage += "]";
    }
    return std::make_exception_ptr(
        SqlError(fullMessage, queryString, state.c_str()));
}

void OdbcConnection::noteConnectionLoss(SQLSMALLINT handleType,
                                        SQLHANDLE handle)
{
    const auto diag = readDiag(handleType, handle);
    if (!hasSqlStateClass(diag.state, "08") ||
        status_ != ConnectStatus::Ok)
    {
        return;
    }
    LOG_ERROR << "ODBC connection lost (SQLSTATE " << diag.state
              << "): " << diag.message;
    status_ = ConnectStatus::Bad;
    auto thisPtr = shared_from_this();
    // Defer the teardown: the caller (execSqlInQueue) still owns the current
    // statement handle and will read its diagnostics / free it after we
    // return. Disconnecting the DBC here would invalidate the statement
    // handle before it is released (use-after-free).
    loop_->queueInLoop([thisPtr]() {
        if (thisPtr->status_ != ConnectStatus::Bad)
        {
            return;
        }
        thisPtr->closeCallback_(thisPtr);
    });
}

OdbcConnection::OdbcConnection(ultrantor::EventLoop *loop,
                               const std::string &connInfo,
                               ClientType type)
    : DbConnection(loop), connInfo_(connInfo), type_(type)
{
}

void OdbcConnection::init()
{
    loopThread_.run();
    loop_ = loopThread_.getLoop();
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() { thisPtr->connectInLoop(); });
}

void OdbcConnection::connectInLoop()
{
    loop_->assertInLoopThread();
    auto thisPtr = shared_from_this();
    envHolder_ = sharedEnv();
    if (!envHolder_ || envHolder_->env == SQL_NULL_HANDLE)
    {
        LOG_ERROR << "ODBC environment allocation failed";
        status_ = ConnectStatus::Bad;
        closeCallback_(thisPtr);
        return;
    }
    auto holder = std::make_shared<DbcHolder>();
    holder->env = envHolder_;
    auto ret = SQLAllocHandle(SQL_HANDLE_DBC, envHolder_->env, &holder->dbc);
    if (!odbcOk(ret) || holder->dbc == SQL_NULL_HANDLE)
    {
        LOG_ERROR << "ODBC connection allocation failed";
        status_ = ConnectStatus::Bad;
        closeCallback_(thisPtr);
        return;
    }
    SQLSetConnectAttr(holder->dbc,
                      SQL_ATTR_LOGIN_TIMEOUT,
                      reinterpret_cast<SQLPOINTER>(
                          static_cast<uintptr_t>(30)),
                      SQL_IS_INTEGER);
    SQLSetConnectAttr(holder->dbc,
                      SQL_ATTR_AUTOCOMMIT,
                      reinterpret_cast<SQLPOINTER>(
                          static_cast<uintptr_t>(SQL_AUTOCOMMIT_ON)),
                      SQL_IS_INTEGER);

    std::string connText = connInfo_;
    SQLCHAR outBuf[1024] = {};
    SQLSMALLINT outLen = 0;
    ret = SQLDriverConnect(holder->dbc,
                           nullptr,
                           reinterpret_cast<SQLCHAR *>(connText.data()),
                           static_cast<SQLSMALLINT>(connText.size()),
                           outBuf,
                           static_cast<SQLSMALLINT>(sizeof(outBuf)),
                           &outLen,
                           SQL_DRIVER_NOPROMPT);
    if (!odbcOk(ret))
    {
        auto diag = readDiag(SQL_HANDLE_DBC, holder->dbc);
        LOG_ERROR << "ODBC SQLDriverConnect failed"
                  << (diag.state.empty() ? "" : " SQLSTATE=" + diag.state)
                  << " native=" << diag.native << ": " << diag.message
                  << ". Check that the ODBC driver is installed and that "
                     "connInfo is a valid ODBC connection string.";
        status_ = ConnectStatus::Bad;
        closeCallback_(thisPtr);
        return;
    }
    dbcHolder_ = std::move(holder);
    status_ = ConnectStatus::Ok;
    okCallback_(thisPtr);
}

void OdbcConnection::execSqlWithDeadline(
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
            thisPtr->execSqlInQueue(std::move(sql),
                                    paraNum,
                                    std::move(parameters),
                                    std::move(length),
                                    std::move(format),
                                    std::move(rcb),
                                    std::move(exceptCallback),
                                    deadline);
        });
}

void OdbcConnection::batchSql(std::deque<std::shared_ptr<SqlCmd>> &&sqlCommands)
{
    if (loop_ == nullptr)
    {
        auto err = std::make_exception_ptr(BrokenConnection());
        for (auto &cmd : sqlCommands)
        {
            if (cmd && cmd->exceptionCallback_)
            {
                cmd->exceptionCallback_(err);
            }
        }
        return;
    }
    auto thisPtr = shared_from_this();
    loop_->queueInLoop(
        [thisPtr, cmds = std::move(sqlCommands)]() mutable {
            for (size_t index = 0; index < cmds.size(); ++index)
            {
                auto &cmd = cmds[index];
                const bool isLast = index + 1 == cmds.size();
                if (!cmd)
                {
                    if (isLast)
                    {
                        thisPtr->notifyIdle();
                    }
                    continue;
                }
                thisPtr->execSqlInQueue(std::move(cmd->sql_),
                                        cmd->parametersNumber_,
                                        std::move(cmd->parameters_),
                                        std::move(cmd->lengths_),
                                        std::move(cmd->formats_),
                                        std::move(cmd->callback_),
                                        std::move(cmd->exceptionCallback_),
                                        cmd->deadline_,
                                        isLast);
            }
        });
}

bool OdbcConnection::handleTransactionControl(
    std::string_view sql,
    const ResultCallback &rcb,
    const std::function<void(const std::exception_ptr &)> &exceptCallback)
{
    const auto kind = classifyTransactionControl(sql);
    if (kind == TransactionControl::None || !dbcHolder_ ||
        dbcHolder_->dbc == SQL_NULL_HANDLE)
    {
        return false;
    }
    SQLHDBC dbc = dbcHolder_->dbc;
    SQLRETURN ret = SQL_SUCCESS;
    if (kind == TransactionControl::Begin)
    {
        ret = SQLSetConnectAttr(dbc,
                                SQL_ATTR_AUTOCOMMIT,
                                reinterpret_cast<SQLPOINTER>(static_cast<
                                    uintptr_t>(SQL_AUTOCOMMIT_OFF)),
                                SQL_IS_INTEGER);
    }
    else
    {
        const auto completion =
            kind == TransactionControl::Commit ? SQL_COMMIT : SQL_ROLLBACK;
        ret = SQLEndTran(SQL_HANDLE_DBC, dbc, completion);
        auto restore = SQLSetConnectAttr(
            dbc,
            SQL_ATTR_AUTOCOMMIT,
            reinterpret_cast<SQLPOINTER>(
                static_cast<uintptr_t>(SQL_AUTOCOMMIT_ON)),
            SQL_IS_INTEGER);
        if (!odbcOk(restore))
        {
            LOG_ERROR << "ODBC failed to restore autocommit after "
                         "transaction end";
        }
    }
    // Track the autocommit state so onConnectionReleased() can restore it
    // if a stray "begin" ever leaves the connection in a transaction when
    // it is returned to the pool.
    autocommitOff_ = (kind == TransactionControl::Begin) && odbcOk(ret);
    if (!odbcOk(ret))
    {
        try
        {
            exceptCallback(makeError(SQL_HANDLE_DBC, dbc, sql));
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "ODBC exception callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "ODBC exception callback threw an unknown exception";
        }
        return true;
    }
    try
    {
        rcb(Result(std::make_shared<OdbcResultImpl>()));
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "ODBC result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "ODBC result callback threw an unknown exception";
    }
    return true;
}

void OdbcConnection::onConnectionReleased()
{
    const bool wasOff = autocommitOff_;
    autocommitOff_ = false;
    if (!wasOff || !dbcHolder_ || dbcHolder_->dbc == SQL_NULL_HANDLE)
    {
        return;
    }
    // A raw "begin" without a matching commit/rollback left autocommit off;
    // restore it before this connection serves other borrowers.
    if (!odbcOk(SQLSetConnectAttr(dbcHolder_->dbc,
                                  SQL_ATTR_AUTOCOMMIT,
                                  reinterpret_cast<SQLPOINTER>(
                                      static_cast<uintptr_t>(
                                          SQL_AUTOCOMMIT_ON)),
                                  SQL_IS_INTEGER)))
    {
        LOG_ERROR << "ODBC failed to restore autocommit when the connection "
                     "was released to the pool";
    }
}

void OdbcConnection::execSqlInQueue(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback,
    Deadline deadline,
    bool notifyIdle)
{
    LOG_TRACE << "sql:" << sql;
    // User callbacks must never throw out of the event-loop task; log and
    // contain instead (same hardening as the MySQL/PG result paths).
    const auto reportError =
        [&exceptCallback](const std::exception_ptr &err) {
            if (!exceptCallback)
            {
                return;
            }
            try
            {
                exceptCallback(err);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "ODBC exception callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "ODBC exception callback threw an unknown "
                             "exception";
            }
        };
    const auto deliverResult = [&rcb](const Result &res) {
        if (!rcb)
        {
            return;
        }
        try
        {
            rcb(res);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "ODBC result callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "ODBC result callback threw an unknown exception";
        }
    };
    auto finish = [this, notifyIdle]() {
        // Do not hand a broken connection back for more work: the client
        // must wait for the reconnect instead of draining its queue against
        // a dead connection.
        if (notifyIdle && status_ == ConnectStatus::Ok)
        {
            notifyIdle();
        }
    };
    if (status_ != ConnectStatus::Ok || !dbcHolder_ ||
        dbcHolder_->dbc == SQL_NULL_HANDLE)
    {
        reportError(std::make_exception_ptr(BrokenConnection()));
        finish();
        return;
    }
    if (drogon::internal::deadlineExpired(deadline))
    {
        reportError(std::make_exception_ptr(TimeoutError(
            "SQL execution deadline exceeded before dispatch")));
        finish();
        return;
    }
    if (trimView(sql).empty())
    {
        reportError(std::make_exception_ptr(
            SqlError("empty SQL statement", std::string{sql})));
        finish();
        return;
    }
    if (paraNum == 0 && format.empty() &&
        handleTransactionControl(sql, rcb, exceptCallback))
    {
        finish();
        return;
    }
    if (parameters.size() != paraNum || length.size() != paraNum ||
        format.size() != paraNum)
    {
        reportError(std::make_exception_ptr(SqlError(
            "parameter count does not match binder arrays",
            std::string{sql})));
        finish();
        return;
    }
    if (sql.size() > static_cast<size_t>(
                         (std::numeric_limits<SQLINTEGER>::max)()))
    {
        reportError(std::make_exception_ptr(
            SqlError("SQL statement is too large", std::string{sql})));
        finish();
        return;
    }

    std::shared_ptr<SQLHSTMT> stmtHolderPtr;
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    bool fromStmtCache = false;
    std::shared_ptr<const OdbcResultImpl::PreparedMeta> cachedMeta;
    auto cacheIt = stmtCache_.find(sql);
    if (cacheIt != stmtCache_.end())
    {
        stmtHolderPtr = cacheIt->second.stmt;
        stmt = *stmtHolderPtr;
        cachedMeta = cacheIt->second.meta;
        stmtCacheOrder_.splice(stmtCacheOrder_.end(),
                               stmtCacheOrder_,
                               cacheIt->second.lruIt);
        fromStmtCache = true;
        SQLFreeStmt(stmt, SQL_RESET_PARAMS);
        if (cacheIt->second.paramCount != paraNum)
        {
            reportError(std::make_exception_ptr(SqlError(
                "The number of parameters does not match the number of "
                "placeholders",
                std::string{sql})));
            finish();
            return;
        }
    }
    else
    {
        auto allocRet =
            SQLAllocHandle(SQL_HANDLE_STMT, dbcHolder_->dbc, &stmt);
        if (!odbcOk(allocRet) || stmt == SQL_NULL_HSTMT)
        {
            reportError(
                makeError(SQL_HANDLE_DBC, dbcHolder_->dbc, sql));
            finish();
            return;
        }
        stmtHolderPtr = makeStmtHolder(stmt);

        auto prepareRet = SQLPrepare(stmt,
                                     reinterpret_cast<SQLCHAR *>(
                                         const_cast<char *>(sql.data())),
                                     static_cast<SQLINTEGER>(sql.size()));
        if (!odbcOk(prepareRet))
        {
            reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
            finish();
            return;
        }

        SQLSMALLINT paramCount = 0;
        if (odbcOk(SQLNumParams(stmt, &paramCount)) &&
            paramCount != static_cast<SQLSMALLINT>(paraNum))
        {
            reportError(std::make_exception_ptr(SqlError(
                "The number of parameters does not match the number of "
                "placeholders",
                std::string{sql})));
            finish();
            return;
        }
        if (kMaxCachedStmts != 0 &&
            stmtCache_.size() >= kMaxCachedStmts &&
            !stmtCacheOrder_.empty())
        {
            stmtCache_.erase(std::string_view{stmtCacheOrder_.front()});
            stmtCacheOrder_.pop_front();
        }
        stmtCacheOrder_.push_back(std::string{sql});
        auto lruIt = std::prev(stmtCacheOrder_.end());
        const std::string &storedKey = stmtCacheOrder_.back();
        stmtCache_.emplace(std::string_view{storedKey},
                           StmtCacheEntry{stmtHolderPtr,
                                          lruIt,
                                          static_cast<unsigned long>(paraNum),
                                          nullptr});
    }

    const bool hasDeadline = !deadline.isNone();
    if (hasDeadline)
    {
        auto remaining = drogon::internal::deadlineRemaining(deadline);
        if (remaining && remaining->count() > 0.0)
        {
            long seconds = static_cast<long>(remaining->count());
            if (static_cast<double>(seconds) < remaining->count())
            {
                ++seconds;
            }
            if (seconds < 1)
            {
                seconds = 1;
            }
            SQLSetStmtAttr(stmt,
                           SQL_ATTR_QUERY_TIMEOUT,
                           reinterpret_cast<SQLPOINTER>(
                               static_cast<uintptr_t>(seconds)),
                           SQL_IS_INTEGER);
        }
    }
    else
    {
        SQLSetStmtAttr(stmt,
                       SQL_ATTR_QUERY_TIMEOUT,
                       reinterpret_cast<SQLPOINTER>(static_cast<uintptr_t>(0)),
                       SQL_IS_INTEGER);
    }

    std::vector<SQLLEN> indicators(paraNum, 0);
    for (size_t i = 0; i < paraNum; ++i)
    {
        SQLSMALLINT cType = SQL_C_CHAR;
        SQLSMALLINT sqlType = SQL_VARCHAR;
        SQLULEN colDef = 1;
        SQLPOINTER ptr = nullptr;
        SQLLEN bufferLen = 0;
        SQLLEN *indicatorPtr = &indicators[i];
        const char *raw = parameters[i];
        const auto formatValue = format[i];
        switch (formatValue)
        {
            case OdbcTypeChar:
                cType = SQL_C_STINYINT;
                sqlType = SQL_TINYINT;
                colDef = 1;
                ptr = const_cast<char *>(raw);
                bufferLen = 1;
                break;
            case OdbcTypeUChar:
                cType = SQL_C_UTINYINT;
                sqlType = SQL_TINYINT;
                colDef = 1;
                ptr = const_cast<char *>(raw);
                bufferLen = 1;
                break;
            case OdbcTypeShort:
                cType = SQL_C_SSHORT;
                sqlType = SQL_SMALLINT;
                colDef = 2;
                ptr = const_cast<char *>(raw);
                bufferLen = 2;
                break;
            case OdbcTypeUShort:
                cType = SQL_C_USHORT;
                sqlType = SQL_SMALLINT;
                colDef = 2;
                ptr = const_cast<char *>(raw);
                bufferLen = 2;
                break;
            case OdbcTypeInt:
                cType = SQL_C_SLONG;
                sqlType = SQL_INTEGER;
                colDef = 4;
                ptr = const_cast<char *>(raw);
                bufferLen = 4;
                break;
            case OdbcTypeULong:
                cType = SQL_C_ULONG;
                sqlType = SQL_INTEGER;
                colDef = 4;
                ptr = const_cast<char *>(raw);
                bufferLen = 4;
                break;
            case OdbcTypeInt64:
                cType = SQL_C_SBIGINT;
                sqlType = SQL_BIGINT;
                colDef = 8;
                ptr = const_cast<char *>(raw);
                bufferLen = 8;
                break;
            case OdbcTypeULongLong:
                cType = SQL_C_UBIGINT;
                sqlType = SQL_BIGINT;
                colDef = 8;
                ptr = const_cast<char *>(raw);
                bufferLen = 8;
                break;
            case OdbcTypeDouble:
                cType = SQL_C_DOUBLE;
                sqlType = SQL_DOUBLE;
                colDef = 15;
                ptr = const_cast<char *>(raw);
                bufferLen = static_cast<SQLLEN>(sizeof(double));
                break;
            case OdbcTypeText:
                cType = SQL_C_CHAR;
                sqlType = SQL_VARCHAR;
                colDef = length[i] > 0
                             ? static_cast<SQLULEN>(length[i])
                             : 1;
                if (raw == nullptr)
                {
                    indicators[i] = SQL_NULL_DATA;
                }
                else
                {
                    indicators[i] = length[i];
                    ptr = const_cast<char *>(raw);
                    bufferLen = length[i];
                }
                break;
            case OdbcTypeBlob:
                cType = SQL_C_BINARY;
                sqlType = SQL_VARBINARY;
                colDef = length[i] > 0
                             ? static_cast<SQLULEN>(length[i])
                             : 1;
                if (raw == nullptr)
                {
                    indicators[i] = SQL_NULL_DATA;
                }
                else
                {
                    indicators[i] = length[i];
                    ptr = const_cast<char *>(raw);
                    bufferLen = length[i];
                }
                break;
            case OdbcTypeNull:
                cType = SQL_C_CHAR;
                sqlType = SQL_VARCHAR;
                colDef = 1;
                ptr = nullptr;
                indicators[i] = SQL_NULL_DATA;
                break;
            default:
                reportError(std::make_exception_ptr(SqlError(
                    "ODBC does not recognize the parameter type",
                    std::string{sql})));
                finish();
                return;
        }
        auto bindRet = SQLBindParameter(stmt,
                                        static_cast<SQLUSMALLINT>(i + 1),
                                        SQL_PARAM_INPUT,
                                        cType,
                                        sqlType,
                                        colDef,
                                        0,
                                        ptr,
                                        bufferLen,
                                        indicatorPtr);
        if (!odbcOk(bindRet))
        {
            reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
            finish();
            return;
        }
    }

    auto execRet = SQLExecute(stmt);
    if (execRet == SQL_NEED_DATA)
    {
        reportError(std::make_exception_ptr(SqlError(
            "ODBC driver requested streamed parameter data, which is "
            "not supported",
            std::string{sql})));
        finish();
        return;
    }
    if (!odbcOk(execRet))
    {
        noteConnectionLoss(SQL_HANDLE_STMT, stmt);
        if (hasDeadline && drogon::internal::deadlineExpired(deadline))
        {
            reportError(std::make_exception_ptr(TimeoutError(
                "SQL execution deadline exceeded")));
        }
        else
        {
            reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
        }
        finish();
        return;
    }

    auto resultPtr = std::make_shared<OdbcResultImpl>();
    SQLSMALLINT columnCount = 0;
    std::shared_ptr<const OdbcResultImpl::PreparedMeta> activeMeta =
        cachedMeta;
    if (activeMeta)
    {
        columnCount =
            static_cast<SQLSMALLINT>(activeMeta->columnNames.size());
        resultPtr->setColumnCount(
            static_cast<size_t>(columnCount));
        resultPtr->meta_ = activeMeta;
    }
    else
    {
        if (!odbcOk(SQLNumResultCols(stmt, &columnCount)))
        {
            noteConnectionLoss(SQL_HANDLE_STMT, stmt);
            reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
            finish();
            return;
        }
        if (columnCount < 0)
        {
            columnCount = 0;
        }
        resultPtr->setColumnCount(static_cast<size_t>(columnCount));
        auto builtMeta = std::make_shared<OdbcResultImpl::PreparedMeta>();
        builtMeta->columnNames.reserve(static_cast<size_t>(columnCount));
        builtMeta->columnNamesMap.reserve(
            static_cast<size_t>(columnCount) * 2);
        builtMeta->columnMetas.reserve(static_cast<size_t>(columnCount));
        for (SQLSMALLINT col = 1; col <= columnCount; ++col)
        {
            SQLCHAR nameBuf[512] = {};
            SQLSMALLINT nameLen = 0;
            SQLSMALLINT dataType = SQL_UNKNOWN_TYPE;
            SQLULEN colSize = 0;
            SQLSMALLINT decDigits = 0;
            SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
            if (!odbcOk(SQLDescribeCol(stmt,
                                       static_cast<SQLUSMALLINT>(col),
                                       nameBuf,
                                       static_cast<SQLSMALLINT>(
                                           sizeof(nameBuf)),
                                       &nameLen,
                                       &dataType,
                                       &colSize,
                                       &decDigits,
                                       &nullable)))
            {
                noteConnectionLoss(SQL_HANDLE_STMT, stmt);
                reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
                finish();
                return;
            }
            auto name = lowerCopy(
                std::string_view{reinterpret_cast<const char *>(nameBuf)});
            LOG_TRACE << "column name:" << name;
            builtMeta->columnNames.push_back(name);
            builtMeta->columnNamesMap.insert(
                {name, static_cast<size_t>(col - 1)});

            ColumnMeta meta;
            const char *nativeName = "UNKNOWN";
            meta.type = odbcTypeToSqlType(dataType, &nativeName);
            meta.nativeType = nativeName;
            meta.nullable = nullable != SQL_NO_NULLS;
            if (meta.type == SqlType::String ||
                meta.type == SqlType::Binary)
            {
                if (colSize > 0)
                {
                    meta.length = static_cast<int64_t>(colSize);
                }
            }
            if (meta.type == SqlType::Decimal)
            {
                if (colSize > 0)
                {
                    meta.precision = static_cast<int>(colSize);
                }
                meta.scale = static_cast<int>(decDigits);
            }
            SQLLEN unsignedValue = 0;
            if (odbcOk(SQLColAttribute(stmt,
                                       static_cast<SQLUSMALLINT>(col),
                                       SQL_DESC_UNSIGNED,
                                       nullptr,
                                       0,
                                       nullptr,
                                       &unsignedValue)))
            {
                meta.unsigned_ = unsignedValue != 0;
            }
            builtMeta->columnMetas.push_back(std::move(meta));
        }
        activeMeta = builtMeta;
        resultPtr->meta_ = activeMeta;
        if (fromStmtCache)
        {
            auto entryIt = stmtCache_.find(sql);
            if (entryIt != stmtCache_.end())
            {
                entryIt->second.meta = activeMeta;
            }
        }
    }

    char fetchBuf[8192];
    while (true)
    {
        if (hasDeadline && drogon::internal::deadlineExpired(deadline))
        {
            reportError(std::make_exception_ptr(TimeoutError(
                "SQL execution deadline exceeded")));
            finish();
            return;
        }
        auto fetchRet = SQLFetch(stmt);
        if (fetchRet == SQL_NO_DATA)
        {
            break;
        }
        if (!odbcOk(fetchRet))
        {
            noteConnectionLoss(SQL_HANDLE_STMT, stmt);
            if (hasDeadline && drogon::internal::deadlineExpired(deadline))
            {
                reportError(std::make_exception_ptr(TimeoutError(
                    "SQL execution deadline exceeded")));
            }
            else
            {
                reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
            }
            finish();
            return;
        }
        resultPtr->reserveRowCells(static_cast<size_t>(columnCount));
        for (SQLSMALLINT col = 1; col <= columnCount; ++col)
        {
            bool cellStarted = false;
            bool isNull = false;
            bool cellOk = true;
            while (true)
            {
                SQLLEN indicator = 0;
                auto dataRet = SQLGetData(
                    stmt,
                    static_cast<SQLUSMALLINT>(col),
                    SQL_C_CHAR,
                    fetchBuf,
                    static_cast<SQLLEN>(sizeof(fetchBuf)),
                    &indicator);
                if (dataRet == SQL_ERROR || dataRet == SQL_NEED_DATA)
                {
                    cellOk = false;
                    break;
                }
                if (indicator == SQL_NULL_DATA)
                {
                    isNull = true;
                    break;
                }
                if (dataRet == SQL_NO_DATA)
                {
                    break;
                }
                size_t chunk = 0;
                if (indicator >= 0)
                {
                    const SQLLEN capacity =
                        static_cast<SQLLEN>(sizeof(fetchBuf) - 1);
                    chunk = static_cast<size_t>(indicator < capacity
                                                    ? indicator
                                                    : capacity);
                }
                else
                {
                    while (chunk < sizeof(fetchBuf) - 1 &&
                           fetchBuf[chunk] != '\0')
                    {
                        ++chunk;
                    }
                }
                if (chunk > 0)
                {
                    if (!cellStarted)
                    {
                        resultPtr->beginCell();
                        cellStarted = true;
                    }
                    resultPtr->appendCellChunk(fetchBuf, chunk);
                }
                if (dataRet == SQL_SUCCESS)
                {
                    break;
                }
                if (dataRet != SQL_SUCCESS_WITH_INFO)
                {
                    break;
                }
                if (chunk == 0)
                {
                    break;
                }
            }
            if (!cellOk)
            {
                reportError(makeError(SQL_HANDLE_STMT, stmt, sql));
                finish();
                return;
            }
            if (isNull)
            {
                if (cellStarted)
                {
                    resultPtr->discardCell();
                }
                resultPtr->appendNullCell();
            }
            else if (!cellStarted)
            {
                resultPtr->beginCell();
                resultPtr->endCell(false);
            }
            else
            {
                resultPtr->endCell(false);
            }
        }
    }

    SQLLEN rowCount = -1;
    if (odbcOk(SQLRowCount(stmt, &rowCount)) && rowCount > 0)
    {
        resultPtr->affectedRows_ = static_cast<size_t>(rowCount);
    }

    deliverResult(Result(std::move(resultPtr)));
    finish();
}

void OdbcConnection::disconnect()
{
    if (loop_ == nullptr || loop_->isInLoopThread())
    {
        status_ = ConnectStatus::Bad;
        clearStmtCache();
        dbcHolder_.reset();
        return;
    }
    std::promise<int> pro;
    auto f = pro.get_future();
    auto thisPtr = shared_from_this();
    std::weak_ptr<OdbcConnection> weakPtr = thisPtr;
    loop_->runInLoop([weakPtr, &pro]() {
        {
            auto locked = weakPtr.lock();
            if (!locked)
            {
                pro.set_value(1);
                return;
            }
            locked->status_ = ConnectStatus::Bad;
            locked->clearStmtCache();
            locked->dbcHolder_.reset();
        }
        pro.set_value(1);
    });
    f.get();
}

#endif

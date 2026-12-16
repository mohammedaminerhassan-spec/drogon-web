#pragma once

#include "../DbConnection.h"
#include <drogon/orm/DbClient.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/Channel.h>
#include <ultrantor/utils/NonCopyable.h>
#include <drogon/orm/Exception.h>
#include <libpq-fe.h>
#include <algorithm>
#include <chrono>
#include <optional>
#include <queue>
#include <unordered_map>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <exception>
#include <functional>
#include <iostream>
#include <list>
#include <set>
#include <type_traits>
#include <utility>

namespace drogon
{
namespace orm
{
namespace detail
{
template <typename Channel, typename = void>
inline constexpr bool hasRemoveAfterClose = false;

template <typename Channel>
inline constexpr bool hasRemoveAfterClose<
    Channel,
    std::void_t<decltype(std::declval<Channel &>().removeAfterClose())>> = true;

inline constexpr std::string_view pgNotNullViolationState{"23502"};
inline constexpr std::string_view pgForeignKeyViolationState{"23503"};
inline constexpr std::string_view pgUniqueViolationState{"23505"};
inline constexpr std::string_view pgCheckViolationState{"23514"};
inline constexpr std::string_view pgDataExceptionClass{"22"};
inline constexpr std::string_view pgIntegrityConstraintViolationClass{"23"};
inline constexpr std::string_view pgInsufficientPrivilegeState{"42501"};
inline constexpr std::string_view pgOutOfMemoryState{"53200"};
inline constexpr std::string_view pgDiskFullState{"53100"};
inline constexpr std::string_view pgDefaultErrorMessage{
    "PostgreSQL query failed"};

inline bool hasPgSqlStateClass(std::string_view state,
                               std::string_view stateClass)
{
    return state.compare(0, stateClass.size(), stateClass) == 0;
}

inline std::exception_ptr makePgError(PGresult *result, std::string_view query)
{
    const char *sqlState = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    const char *message = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
    if (!message || !*message)
        message = PQresultErrorMessage(result);
    if (!message || !*message)
        message = pgDefaultErrorMessage.data();

    const std::string errorMessage{message};
    const std::string queryString{query};
    const std::string_view state{sqlState ? sqlState : ""};

    if (state == pgNotNullViolationState)
        return std::make_exception_ptr(
            NotNullViolation(errorMessage, queryString, sqlState));
    if (state == pgForeignKeyViolationState)
        return std::make_exception_ptr(
            ForeignKeyViolation(errorMessage, queryString, sqlState));
    if (state == pgUniqueViolationState)
        return std::make_exception_ptr(
            UniqueViolation(errorMessage, queryString, sqlState));
    if (state == pgCheckViolationState)
        return std::make_exception_ptr(
            CheckViolation(errorMessage, queryString, sqlState));
    if (hasPgSqlStateClass(state, pgDataExceptionClass))
        return std::make_exception_ptr(
            DataException(errorMessage, queryString, sqlState));
    if (hasPgSqlStateClass(state, pgIntegrityConstraintViolationClass))
        return std::make_exception_ptr(
            IntegrityConstraintViolation(errorMessage, queryString, sqlState));
    if (state == pgInsufficientPrivilegeState)
        return std::make_exception_ptr(
            InsufficientPrivilege(errorMessage, queryString, sqlState));
    if (state == pgOutOfMemoryState)
        return std::make_exception_ptr(
            OutOfMemory(errorMessage, queryString, sqlState));
    if (state == pgDiskFullState)
        return std::make_exception_ptr(
            DiskFull(errorMessage, queryString, sqlState));

    return std::make_exception_ptr(
        SqlError(errorMessage, queryString, sqlState));
}
inline bool pgResultIsMissingPreparedStatement(PGresult *result)
{
    if (result == nullptr)
        return false;
    const char *state = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    return state != nullptr && std::string_view{state} == "26000";
}
inline bool pgResultIsQueryCanceled(PGresult *result)
{
    if (result == nullptr)
        return false;
    const char *state = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    return state != nullptr && std::string_view{state} == "57014";
}
}

class PgConnection;
using PgConnectionPtr = std::shared_ptr<PgConnection>;
static constexpr size_t maxPreparedStatementsCount = 256;

struct PreparedStatementInfo
{
    std::string name;
    bool isChanging{false};
    std::list<std::string_view>::iterator lruIt;
    std::set<std::string>::iterator setIt;
};

class PgConnection : public DbConnection,
                     public std::enable_shared_from_this<PgConnection>
{
  public:
    using MessageCallback =
        std::function<void(const std::string &, const std::string &)>;
    PgConnection(ultrantor::EventLoop *loop,
                 const std::string &connInfo,
                 bool autoBatch);

    void init() override;

    void execSql(std::string_view &&sql,
                 size_t paraNum,
                 std::vector<const char *> &&parameters,
                 std::vector<int> &&length,
                 std::vector<int> &&format,
                 ResultCallback &&rcb,
                 std::function<void(const std::exception_ptr &)>
                     &&exceptCallback) override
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

    void execSqlWithDeadline(std::string_view &&sql,
                             size_t paraNum,
                             std::vector<const char *> &&parameters,
                             std::vector<int> &&length,
                             std::vector<int> &&format,
                             ResultCallback &&rcb,
                             std::function<void(const std::exception_ptr &)>
                                 &&exceptCallback,
                             Deadline deadline) override
    {
        if (loop_->isInLoopThread())
        {
            execSqlInLoop(std::move(sql),
                          paraNum,
                          std::move(parameters),
                          std::move(length),
                          std::move(format),
                          std::move(rcb),
                          std::move(exceptCallback),
                          deadline);
        }
        else
        {
            auto thisPtr = shared_from_this();
            loop_->queueInLoop(
                [thisPtr,
                 sql = std::move(sql),
                 paraNum,
                 parameters = std::move(parameters),
                 length = std::move(length),
                 format = std::move(format),
                 rcb = std::move(rcb),
                 exceptCallback = std::move(exceptCallback),
                 deadline]() mutable {
                    thisPtr->execSqlInLoop(std::move(sql),
                                           paraNum,
                                           std::move(parameters),
                                           std::move(length),
                                           std::move(format),
                                           std::move(rcb),
                                           std::move(exceptCallback),
                                           deadline);
                });
        }
    }

    void batchSql(std::deque<std::shared_ptr<SqlCmd>> &&sqlCommands) override;

    void disconnect() override;

    const std::shared_ptr<PGconn> &pgConn() const
    {
        return connectionPtr_;
    }

    void setMaxQueuedBytes(size_t bytes) override
    {
        maxQueuedBytes_ = bytes;
    }

    void setMessageCallback(MessageCallback cb)
    {
        messageCallback_ = std::move(cb);
    }

  private:
    std::shared_ptr<PGconn> connectionPtr_;
    ultrantor::Channel channel_;
    bool isPreparingStatement_{false};
    // Set when the current execution already paid for one transparent
    // re-PREPARE after SQLSTATE 26000 (prepared statement lost server
    // side); a second 26000 is surfaced to the user instead of looping.
    bool retriedMissingStatement_{false};
    size_t preparedStatementsID_{0};

    std::string newStmtName()
    {
        loop_->assertInLoopThread();
        return std::to_string(++preparedStatementsID_);
    }

    void handleRead();
    void pgPoll();
    void handleClosed();

    bool consumeInput()
    {
        if constexpr (detail::hasRemoveAfterClose<ultrantor::Channel>)
        {
            return PQconsumeInput(connectionPtr_.get()) != 0;
        }
        else
        {
            const auto events = channel_.events();
            channel_.disableAll();
            if (!PQconsumeInput(connectionPtr_.get()))
            {
                channel_.remove();
                return false;
            }
            channel_.updateEvents(events);
            return true;
        }
    }

    template <typename Channel>
    void removeChannel(Channel &channel)
    {
        if (channel.isNoneEvent())
        {
            return;
        }
        if constexpr (detail::hasRemoveAfterClose<Channel>)
        {
            if (PQsocket(connectionPtr_.get()) == -1)
            {
                channel.removeAfterClose();
                return;
            }
        }
        channel.disableAll();
        channel.remove();
    }

    void execSqlInLoop(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        Deadline deadline);
    void doAfterPreparing();
    std::string statementName_;
    int parametersNumber_{0};
    std::vector<const char *> parameters_;
    std::vector<int> lengths_;
    std::vector<int> formats_;
    int flush();
    void handleFatalError(PGresult *result = nullptr);
    std::set<std::string> preparedStatements_;
    std::unordered_map<std::string_view, PreparedStatementInfo>
        preparedStatementsMap_;
    std::list<std::string_view> preparedStatementsLru_;
    size_t maxPreparedStatements_{maxPreparedStatementsCount};
    std::string_view sql_;
    uint64_t deadlineGeneration_{0};
    bool deadlineCancelled_{false};
    size_t maxQueuedBytes_{kDefaultMaxQueuedBytes};
    void armDeadlineCancelTimer(Deadline deadline)
    {
        deadlineCancelled_ = false;
        if (deadline.isNone())
        {
            ++deadlineGeneration_;
            return;
        }
        auto remaining = drogon::internal::deadlineRemaining(deadline);
        if (!remaining)
        {
            ++deadlineGeneration_;
            return;
        }
        auto generation = ++deadlineGeneration_;
        std::weak_ptr<PgConnection> weakThis = weak_from_this();
        loop_->runAfter(
            remaining->count(),
            [weakThis, generation]() {
                auto thisPtr = weakThis.lock();
                if (!thisPtr || thisPtr->deadlineGeneration_ != generation ||
                    !thisPtr->isWorking_ || thisPtr->deadlineCancelled_ ||
                    !thisPtr->connectionPtr_)
                {
                    return;
                }
                PGcancel *cancel =
                    PQgetCancel(thisPtr->connectionPtr_.get());
                if (cancel == nullptr)
                {
                    return;
                }
                char errorBuffer[256] = {};
                PQcancel(cancel, errorBuffer, sizeof(errorBuffer));
                PQfreeCancel(cancel);
                thisPtr->deadlineCancelled_ = true;
            });
    }
    void clearDeadlineState()
    {
        deadlineCancelled_ = false;
        ++deadlineGeneration_;
#if LIBPQ_SUPPORTS_BATCH_MODE
        armedBatchDeadline_.reset();
#endif
    }
#if LIBPQ_SUPPORTS_BATCH_MODE
    void handleFatalError(bool clearAll,
                          bool isAbortPipeline = false,
                          PGresult *result = nullptr);
    void sendMaintenanceDeallocate(const std::string &name);
    void refreshBatchDeadlineTimer();
    void noteBatchDeadline(const std::shared_ptr<SqlCmd> &cmd);
    void onBatchDeadlineFired();
    struct BatchDeadlineEntry
    {
        std::chrono::steady_clock::time_point when{};
        uint64_t seq{0};
        std::weak_ptr<SqlCmd> cmd;
        bool operator<(const BatchDeadlineEntry &other) const
        {
            if (when != other.when)
            {
                return when > other.when;
            }
            return seq > other.seq;
        }
    };
    std::priority_queue<BatchDeadlineEntry> batchDeadlineHeap_;
    uint64_t batchDeadlineSeq_{0};
    std::optional<std::chrono::steady_clock::time_point>
        armedBatchDeadline_;
    size_t batchQueuedBytes_{0};
    void addBatchQueuedBytes(const SqlCmd &cmd)
    {
        batchQueuedBytes_ += sqlCmdApproxBytes(cmd);
    }
    void subBatchQueuedBytes(const SqlCmd &cmd)
    {
        const size_t cost = sqlCmdApproxBytes(cmd);
        batchQueuedBytes_ =
            cost >= batchQueuedBytes_ ? 0 : batchQueuedBytes_ - cost;
    }
    bool batchQueuedBytesExceeded(size_t cost) const noexcept
    {
        return maxQueuedBytes_ > 0 &&
               cost > maxQueuedBytes_ -
                          (std::min)(batchQueuedBytes_, maxQueuedBytes_);
    }
    std::list<std::shared_ptr<SqlCmd>> batchCommandsForWaitingResults_;
    std::deque<std::shared_ptr<SqlCmd>> batchSqlCommands_;
    void sendBatchedSql();
    int sendBatchEnd();
    bool sendBatchEnd_{false};
    bool autoBatch_{false};
    unsigned int batchCount_{0};
#else
    std::deque<std::string> pendingDealloc_;
    bool isDeallocating_{false};
    bool startNextDeallocate();
#endif

    MessageCallback messageCallback_;
    std::string cachePreparedStatement(std::string_view sql,
                                       std::string name,
                                       bool isChanging)
    {
        auto it = preparedStatementsMap_.find(sql);
        if (it != preparedStatementsMap_.end())
        {
            touchPreparedStatement(it->second);
            return name;
        }
        std::string toDeallocate;
        if (maxPreparedStatements_ != 0 &&
            preparedStatementsMap_.size() >= maxPreparedStatements_)
        {
            toDeallocate = evictLruPreparedStatement();
        }
        auto r = preparedStatements_.insert(std::string{sql});
        auto lruIt =
            preparedStatementsLru_.insert(preparedStatementsLru_.begin(),
                                          std::string_view{r.first->data(),
                                                           r.first->length()});
        preparedStatementsMap_[std::string_view{r.first->data(),
                                                r.first->length()}] =
            PreparedStatementInfo{std::move(name), isChanging, lruIt, r.first};
        return toDeallocate;
    }
    void evictPreparedStatement(std::string_view sql)
    {
        auto it = preparedStatementsMap_.find(sql);
        if (it == preparedStatementsMap_.end())
            return;
        auto setIt = it->second.setIt;
        preparedStatementsLru_.erase(it->second.lruIt);
        preparedStatementsMap_.erase(it);
        preparedStatements_.erase(setIt);
    }

    std::string evictLruPreparedStatement()
    {
        if (preparedStatementsLru_.empty())
            return {};
        auto key = preparedStatementsLru_.back();
        auto it = preparedStatementsMap_.find(key);
        if (it == preparedStatementsMap_.end())
        {
            preparedStatementsLru_.pop_back();
            return {};
        }
        std::string name = std::move(it->second.name);
        auto setIt = it->second.setIt;
        preparedStatementsLru_.pop_back();
        preparedStatementsMap_.erase(it);
        preparedStatements_.erase(setIt);
        return name;
    }

    void touchPreparedStatement(PreparedStatementInfo &info)
    {
        preparedStatementsLru_.splice(preparedStatementsLru_.begin(),
                                      preparedStatementsLru_,
                                      info.lruIt);
    }
};

}
}

#include "MysqlConnection.h"
#include "MysqlResultImpl.h"
#include <algorithm>
#include <cstdio>
#include <exception>
#include <optional>
#include <drogon/orm/DbTypes.h>
#include <drogon/utils/Utilities.h>
#include <string_view>
#include <errmsg.h>
#ifndef _WIN32
#include <poll.h>
#else
#define POLLIN (1U << 0)
#define POLLPRI (1U << 1)
#define POLLOUT (1U << 2)
#endif
#include <mutex>
#include <regex>
#include <thread>

using namespace drogon;
using namespace drogon::orm;

namespace drogon
{
namespace orm
{
Result makeResult(std::shared_ptr<MYSQL_RES> &&r = nullptr,
                  Result::SizeType affectedRows = 0,
                  unsigned long long insertId = 0)
{
    return Result{std::make_shared<MysqlResultImpl>(std::move(r),
                                                    affectedRows,
                                                    insertId)};
}

}
}

namespace
{
void logCharacterSetRejection(const std::string &charset)
{
    static std::once_flag logFlag;
    std::call_once(logFlag, [charset]() {
        LOG_ERROR << "The MySQL server rejected the configured character "
                     "set '"
                  << charset
                  << "'; connections will keep failing until it is fixed "
                     "(check server support / client_encoding).";
    });
}

void scanPlaceholders(std::string_view sql,
                      std::vector<size_t> &positions,
                      size_t &quotedQuestionMarks)
{
    positions.clear();
    quotedQuestionMarks = 0;
    const size_t n = sql.size();
    size_t i = 0;
    auto countQuoted = [&quotedQuestionMarks, sql](size_t from, size_t to) {
        for (size_t k = from; k < to; ++k)
        {
            if (sql[k] == '?')
            {
                ++quotedQuestionMarks;
            }
        }
    };
    while (i < n)
    {
        const char c = sql[i];
        if (c == '\'' || c == '"')
        {
            const size_t start = i;
            ++i;
            while (i < n)
            {
                if (sql[i] == '\\' && i + 1 < n)
                {
                    i += 2;
                    continue;
                }
                if (sql[i] == c)
                {
                    if (i + 1 < n && sql[i + 1] == c)
                    {
                        i += 2;
                        continue;
                    }
                    ++i;
                    break;
                }
                ++i;
            }
            countQuoted(start, i);
        }
        else if (c == '`')
        {
            const size_t start = i;
            ++i;
            while (i < n)
            {
                if (sql[i] == '`')
                {
                    if (i + 1 < n && sql[i + 1] == '`')
                    {
                        i += 2;
                        continue;
                    }
                    ++i;
                    break;
                }
                ++i;
            }
            countQuoted(start, i);
        }
        else if (c == '#')
        {
            const size_t start = i;
            while (i < n && sql[i] != '\n')
            {
                ++i;
            }
            countQuoted(start, i);
        }
        else if (c == '-' && i + 1 < n && sql[i + 1] == '-' &&
                 (i + 2 >= n ||
                  static_cast<unsigned char>(sql[i + 2]) <= ' '))
        {
            const size_t start = i;
            while (i < n && sql[i] != '\n')
            {
                ++i;
            }
            countQuoted(start, i);
        }
        else if (c == '/' && i + 1 < n && sql[i + 1] == '*')
        {
            const size_t start = i;
            i += 2;
            while (i < n &&
                   !(sql[i] == '*' && i + 1 < n && sql[i + 1] == '/'))
            {
                ++i;
            }
            if (i < n)
            {
                i += 2;
            }
            countQuoted(start, i);
        }
        else
        {
            if (c == '?')
            {
                positions.push_back(i);
            }
            ++i;
        }
    }
}
void appendFraction(std::string &out,
                    unsigned long secondPart,
                    unsigned int decimals)
{
    if (decimals == 0)
    {
        return;
    }
    char frac[16];
    std::snprintf(frac, sizeof(frac), "%06lu", secondPart);
    out.push_back('.');
    out.append(frac, std::min<size_t>(decimals, 6));
}

std::string formatMysqlDate(const MYSQL_TIME &t)
{
    char buffer[32];
    std::snprintf(buffer,
                  sizeof(buffer),
                  "%04u-%02u-%02u",
                  t.year,
                  t.month,
                  t.day);
    return buffer;
}

std::string formatMysqlDateTime(const MYSQL_TIME &t, unsigned int decimals)
{
    char buffer[64];
    std::snprintf(buffer,
                  sizeof(buffer),
                  "%04u-%02u-%02u %02u:%02u:%02u",
                  t.year,
                  t.month,
                  t.day,
                  t.hour,
                  t.minute,
                  t.second);
    std::string out = buffer;
    appendFraction(out, t.second_part, decimals);
    return out;
}

std::string formatMysqlTime(const MYSQL_TIME &t, unsigned int decimals)
{
    char buffer[64];
    std::snprintf(buffer,
                  sizeof(buffer),
                  "%s%02u:%02u:%02u",
                  t.neg ? "-" : "",
                  t.hour,
                  t.minute,
                  t.second);
    std::string out = buffer;
    appendFraction(out, t.second_part, decimals);
    return out;
}
bool fetchAllStmtRows(
    MYSQL_STMT *stmt,
    const std::vector<MysqlResultImpl::FieldInfo> &fields,
    MysqlResultImpl::OwnedData &out)
{
    enum class ColKind
    {
        Null,
        SignedInt,
        UnsignedInt,
        Date,
        DateTime,
        Time,
        Bytes
    };
    struct ColumnBuffer
    {
        std::vector<char> bytes;
        long long signedValue{0};
        unsigned long long unsignedValue{0};
        MYSQL_TIME timeValue{};
    };
    constexpr size_t kChunkSize = 8192;
    const size_t colCount = fields.size();
    thread_local std::vector<ColumnBuffer> buffers;
    thread_local std::vector<ColKind> kinds;
    thread_local std::vector<unsigned long> lengths;
    thread_local std::vector<my_bool> isNulls;
    thread_local std::vector<my_bool> errors;
    thread_local std::vector<MYSQL_BIND> binds;
    buffers.resize(colCount);
    kinds.assign(colCount, ColKind::Bytes);
    lengths.assign(colCount, 0);
    isNulls.assign(colCount, 0);
    errors.assign(colCount, 0);
    binds.resize(colCount);
    for (size_t i = 0; i < colCount; ++i)
    {
        const auto &field = fields[i];
        MYSQL_BIND &bind = binds[i];
        bind = MYSQL_BIND{};
        bind.buffer_length = 0;
        bind.length = &lengths[i];
        bind.is_null = &isNulls[i];
        bind.error = &errors[i];
        switch (field.type)
        {
            case MYSQL_TYPE_TINY:
            case MYSQL_TYPE_SHORT:
            case MYSQL_TYPE_INT24:
            case MYSQL_TYPE_LONG:
            case MYSQL_TYPE_LONGLONG:
            case MYSQL_TYPE_YEAR:
                if (field.flags & UNSIGNED_FLAG)
                {
                    kinds[i] = ColKind::UnsignedInt;
                    bind.buffer_type = MYSQL_TYPE_LONGLONG;
                    bind.is_unsigned = 1;
                    bind.buffer = &buffers[i].unsignedValue;
                    bind.buffer_length = sizeof(buffers[i].unsignedValue);
                }
                else
                {
                    kinds[i] = ColKind::SignedInt;
                    bind.buffer_type = MYSQL_TYPE_LONGLONG;
                    bind.buffer = &buffers[i].signedValue;
                    bind.buffer_length = sizeof(buffers[i].signedValue);
                }
                break;
            case MYSQL_TYPE_FLOAT:
            case MYSQL_TYPE_DOUBLE:
                kinds[i] = ColKind::Bytes;
                bind.buffer_type = MYSQL_TYPE_STRING;
                buffers[i].bytes.assign(64, 0);
                bind.buffer = buffers[i].bytes.data();
                bind.buffer_length = buffers[i].bytes.size();
                break;
            case MYSQL_TYPE_DATE:
                kinds[i] = ColKind::Date;
                bind.buffer_type = MYSQL_TYPE_DATE;
                bind.buffer = &buffers[i].timeValue;
                bind.buffer_length = sizeof(buffers[i].timeValue);
                break;
            case MYSQL_TYPE_DATETIME:
#ifdef MYSQL_TYPE_DATETIME2
            case MYSQL_TYPE_DATETIME2:
#endif
            case MYSQL_TYPE_TIMESTAMP:
#ifdef MYSQL_TYPE_TIMESTAMP2
            case MYSQL_TYPE_TIMESTAMP2:
#endif
                kinds[i] = ColKind::DateTime;
#ifdef MYSQL_TYPE_TIMESTAMP2
                bind.buffer_type =
                    (field.type == MYSQL_TYPE_TIMESTAMP ||
                     field.type == MYSQL_TYPE_TIMESTAMP2)
                        ? MYSQL_TYPE_TIMESTAMP
                        : MYSQL_TYPE_DATETIME;
#else
                bind.buffer_type = field.type == MYSQL_TYPE_TIMESTAMP
                                       ? MYSQL_TYPE_TIMESTAMP
                                       : MYSQL_TYPE_DATETIME;
#endif
                bind.buffer = &buffers[i].timeValue;
                bind.buffer_length = sizeof(buffers[i].timeValue);
                break;
            case MYSQL_TYPE_TIME:
#ifdef MYSQL_TYPE_TIME2
            case MYSQL_TYPE_TIME2:
#endif
                kinds[i] = ColKind::Time;
                bind.buffer_type = MYSQL_TYPE_TIME;
                bind.buffer = &buffers[i].timeValue;
                bind.buffer_length = sizeof(buffers[i].timeValue);
                break;
            case MYSQL_TYPE_NULL:
                kinds[i] = ColKind::Null;
                bind.buffer_type = MYSQL_TYPE_NULL;
                bind.buffer = nullptr;
                break;
            case MYSQL_TYPE_BIT:
                kinds[i] = ColKind::Bytes;
                bind.buffer_type = MYSQL_TYPE_BIT;
                buffers[i].bytes.assign(8, 0);
                bind.buffer = buffers[i].bytes.data();
                bind.buffer_length = buffers[i].bytes.size();
                break;
            default:
                kinds[i] = ColKind::Bytes;
                bind.buffer_type = MYSQL_TYPE_STRING;
                buffers[i].bytes.assign(
                    std::min<size_t>(
                        std::max<unsigned long>(field.length, 1), kChunkSize),
                    0);
                bind.buffer = buffers[i].bytes.data();
                bind.buffer_length = buffers[i].bytes.size();
                break;
        }
    }
    if (mysql_stmt_bind_result(stmt, binds.data()) != 0)
    {
        return false;
    }
    out.arena.clear();
    out.cells.clear();
    {
        const unsigned long long rowCount = mysql_stmt_num_rows(stmt);
        if (rowCount > 0 && colCount > 0 &&
            rowCount <=
                static_cast<unsigned long long>(-1) / colCount)
        {
            out.cells.reserve(static_cast<size_t>(rowCount) * colCount);
        }
    }
    while (true)
    {
        const int rc = mysql_stmt_fetch(stmt);
        if (rc == MYSQL_NO_DATA)
        {
            break;
        }
        if (rc != 0 && rc != MYSQL_DATA_TRUNCATED)
        {
            return false;
        }
        for (size_t i = 0; i < colCount; ++i)
        {
            if (kinds[i] == ColKind::Null || isNulls[i])
            {
                out.appendNull();
                continue;
            }
            switch (kinds[i])
            {
                case ColKind::SignedInt:
                {
                    char buffer[32];
                    const int len = std::snprintf(buffer,
                                                  sizeof(buffer),
                                                  "%lld",
                                                  buffers[i].signedValue);
                    out.appendBytes(buffer,
                                    len > 0 ? static_cast<size_t>(len) : 0);
                    break;
                }
                case ColKind::UnsignedInt:
                {
                    char buffer[32];
                    const int len = std::snprintf(buffer,
                                                  sizeof(buffer),
                                                  "%llu",
                                                  buffers[i].unsignedValue);
                    out.appendBytes(buffer,
                                    len > 0 ? static_cast<size_t>(len) : 0);
                    break;
                }
                case ColKind::Date:
                {
                    const std::string text =
                        formatMysqlDate(buffers[i].timeValue);
                    out.appendBytes(text.data(), text.size());
                    break;
                }
                case ColKind::DateTime:
                {
                    const std::string text = formatMysqlDateTime(
                        buffers[i].timeValue, fields[i].decimals);
                    out.appendBytes(text.data(), text.size());
                    break;
                }
                case ColKind::Time:
                {
                    const std::string text = formatMysqlTime(
                        buffers[i].timeValue, fields[i].decimals);
                    out.appendBytes(text.data(), text.size());
                    break;
                }
                case ColKind::Bytes:
                case ColKind::Null:
                default:
                {
                    unsigned long copied =
                        std::min(lengths[i],
                                 static_cast<unsigned long>(
                                     buffers[i].bytes.size()));
                    if (!errors[i])
                    {
                        out.appendBytes(buffers[i].bytes.data(), copied);
                        break;
                    }
                    std::string value;
                    value.append(buffers[i].bytes.data(), copied);
                    unsigned long offset = copied;
                    bool becameNull = false;
                    while (errors[i])
                    {
                        MYSQL_BIND chunkBind{};
                        chunkBind.buffer_type = binds[i].buffer_type;
                        chunkBind.buffer = buffers[i].bytes.data();
                        chunkBind.buffer_length = buffers[i].bytes.size();
                        chunkBind.length = &lengths[i];
                        chunkBind.is_null = &isNulls[i];
                        chunkBind.error = &errors[i];
                        const int crc = mysql_stmt_fetch_column(
                            stmt, &chunkBind, static_cast<unsigned int>(i),
                            offset);
                        if (crc != 0 && crc != MYSQL_DATA_TRUNCATED)
                        {
                            return false;
                        }
                        if (isNulls[i])
                        {
                            becameNull = true;
                            break;
                        }
                        const unsigned long chunkCopied =
                            std::min(lengths[i], chunkBind.buffer_length);
                        if (chunkCopied == 0)
                        {
                            return false;
                        }
                        value.append(buffers[i].bytes.data(), chunkCopied);
                        offset += chunkCopied;
                    }
                    if (becameNull)
                    {
                        out.appendNull();
                    }
                    else
                    {
                        out.appendBytes(value.data(), value.size());
                    }
                    break;
                }
            }
        }
    }
    return true;
}

}

MysqlConnection::MysqlConnection(ultrantor::EventLoop *loop,
                                 const std::string &connInfo)
    : DbConnection(loop),
      mysqlPtr_(std::shared_ptr<MYSQL>(new MYSQL, [](MYSQL *p) {
          mysql_close(p);
          delete p;
      }))
{
    static MysqlEnv env;
    static thread_local MysqlThreadEnv threadEnv;
    mysql_init(mysqlPtr_.get());
    mysql_options(mysqlPtr_.get(), MYSQL_OPT_NONBLOCK, nullptr);
#ifdef HAS_MYSQL_OPTIONSV
    mysql_optionsv(mysqlPtr_.get(), MYSQL_OPT_RECONNECT, &reconnect_);
#endif
    auto connParams = parseConnString(connInfo);
    for (auto const &kv : connParams)
    {
        auto key = kv.first;
        auto value = kv.second;

        std::transform(key.begin(),
                       key.end(),
                       key.begin(),
                       [](unsigned char c) { return tolower(c); });
        if (key == "host")
        {
            host_ = value;
        }
        else if (key == "user")
        {
            user_ = value;
        }
        else if (key == "dbname")
        {
            dbname_ = value;
        }
        else if (key == "port")
        {
            port_ = value;
        }
        else if (key == "password")
        {
            passwd_ = value;
        }
        else if (key == "client_encoding")
        {
            characterSet_ = value;
        }
    }
    if (!characterSet_.empty())
    {
        // MySQL character set names are alphanumeric/underscore. An invalid
        // name can never succeed, so fail fast at connect time instead of
        // looping through connect -> set-character-set -> fail forever.
        bool valid = characterSet_.size() <= 64;
        for (char c : characterSet_)
        {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_'))
            {
                valid = false;
                break;
            }
        }
        if (!valid)
        {
            static std::once_flag logFlag;
            std::call_once(logFlag, []() {
                LOG_ERROR
                    << "Invalid character set in the MySQL connection info; "
                       "MySQL connections will fail until it is corrected.";
            });
            characterSetRejected_ = true;
        }
    }
}

void MysqlConnection::init()
{
    std::weak_ptr<MysqlConnection> weakThis = weak_from_this();
    loop_->queueInLoop([weakThis]() {
        auto thisPtr = weakThis.lock();
        if (!thisPtr)
            return;
        if (thisPtr->characterSetRejected_)
        {
            // Misconfigured character set: fail fast instead of repeating
            // the connect -> set-character-set -> fail cycle.
            if (thisPtr->closeCallback_)
            {
                thisPtr->closeCallback_(thisPtr);
            }
            return;
        }
        MYSQL *ret;
        thisPtr->status_ = ConnectStatus::Connecting;
        thisPtr->closeAllCachedStmts();
        thisPtr->waitStatus_ = mysql_real_connect_start(
            &ret,
            thisPtr->mysqlPtr_.get(),
            thisPtr->host_.empty() ? nullptr : thisPtr->host_.c_str(),
            thisPtr->user_.empty() ? nullptr : thisPtr->user_.c_str(),
            thisPtr->passwd_.empty() ? nullptr : thisPtr->passwd_.c_str(),
            thisPtr->dbname_.empty() ? nullptr : thisPtr->dbname_.c_str(),
            thisPtr->port_.empty() ? 3306 : atol(thisPtr->port_.c_str()),
            nullptr,
            0);
        auto fd = mysql_get_socket(thisPtr->mysqlPtr_.get());
        if (fd < 0)
        {
            LOG_ERROR << "Connection with MySQL could not be established";
            if (thisPtr->closeCallback_)
            {
                thisPtr->closeCallback_(thisPtr);
            }
            return;
        }
        thisPtr->channelPtr_ =
            std::make_unique<ultrantor::Channel>(thisPtr->loop_, fd);
        auto *self = thisPtr.get();
        thisPtr->channelPtr_->setEventCallback(
            [self]() { self->handleEvent(); });
        thisPtr->setChannel();
    });
}

void MysqlConnection::setChannel()
{
    if ((waitStatus_ & MYSQL_WAIT_READ) || (waitStatus_ & MYSQL_WAIT_EXCEPT))
    {
        if (!channelPtr_->isReading())
            channelPtr_->enableReading();
    }
    if (waitStatus_ & MYSQL_WAIT_WRITE)
    {
        if (!channelPtr_->isWriting())
            channelPtr_->enableWriting();
    }
    else
    {
        if (channelPtr_->isWriting())
            channelPtr_->disableWriting();
    }
    if (waitStatus_ & MYSQL_WAIT_TIMEOUT)
    {
        auto timeout = mysql_get_timeout_value(mysqlPtr_.get());
        auto thisPtr = shared_from_this();
        loop_->runAfter(timeout, [thisPtr]() { thisPtr->handleTimeout(); });
    }
}

void MysqlConnection::handleClosed()
{
    loop_->assertInLoopThread();
    if (status_ == ConnectStatus::Bad)
        return;
    status_ = ConnectStatus::Bad;
    if (stmtPtr_ && !stmtFromCache_)
    {
        mysql_stmt_close(stmtPtr_);
        stmtPtr_ = nullptr;
    }
    closeAllCachedStmts();
    resetStmtState();
    clearDeadlineState();
    channelPtr_->disableAll();
    channelPtr_->remove();
    assert(closeCallback_);
    auto thisPtr = shared_from_this();
    closeCallback_(thisPtr);
}

void MysqlConnection::disconnect()
{
    auto thisPtr = shared_from_this();
    std::promise<int> pro;
    auto f = pro.get_future();
    loop_->runInLoop([thisPtr, &pro]() {
        thisPtr->status_ = ConnectStatus::Bad;
        if (thisPtr->channelPtr_)
        {
            thisPtr->channelPtr_->disableAll();
            thisPtr->channelPtr_->remove();
        }
        if (thisPtr->isWorking_)
        {
            // Fail the pending query instead of silently dropping its
            // callbacks; a blocked execSqlSync caller would hang forever.
            thisPtr->isWorking_ = false;
            if (thisPtr->exceptionCallback_)
            {
                auto exceptionCallback =
                    std::move(thisPtr->exceptionCallback_);
                thisPtr->exceptionCallback_ = nullptr;
                thisPtr->callback_ = nullptr;
                try
                {
                    exceptionCallback(std::make_exception_ptr(
                        drogon::orm::BrokenConnection()));
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "MySQL disconnect callback threw: "
                              << e.what();
                }
                catch (...)
                {
                    LOG_ERROR << "MySQL disconnect callback threw an unknown "
                                 "exception";
                }
            }
            else
            {
                thisPtr->callback_ = nullptr;
            }
        }
        if (thisPtr->stmtPtr_ && !thisPtr->stmtFromCache_)
        {
            mysql_stmt_close(thisPtr->stmtPtr_);
            thisPtr->stmtPtr_ = nullptr;
        }
        thisPtr->closeAllCachedStmts();
        thisPtr->resetStmtState();
        thisPtr->clearDeadlineState();
        thisPtr->mysqlPtr_.reset();
        pro.set_value(1);
    });
    f.get();
}

void MysqlConnection::handleTimeout()
{
    int status = 0;
    status |= MYSQL_WAIT_TIMEOUT;
    MYSQL *ret;
    if (status_ == ConnectStatus::Connecting)
    {
        waitStatus_ = mysql_real_connect_cont(&ret, mysqlPtr_.get(), status);
        if (waitStatus_ == 0)
        {
            auto errorNo = mysql_errno(mysqlPtr_.get());
            if (!ret && errorNo)
            {
                LOG_ERROR << "Error(" << errorNo << ") \""
                          << mysql_error(mysqlPtr_.get()) << "\"";
                LOG_ERROR << "Failed to mysql_real_connect()";
                handleClosed();
                return;
            }
            if (characterSet_.empty())
            {
                status_ = ConnectStatus::Ok;
                if (okCallback_)
                {
                    auto thisPtr = shared_from_this();
                    okCallback_(thisPtr);
                }
            }
            else
            {
                startSetCharacterSet();
                return;
            }
        }
        setChannel();
    }
    else if (status_ == ConnectStatus::SettingCharacterSet)
    {
        continueSetCharacterSet(status);
    }
    else if (status_ == ConnectStatus::Ok)
    {
    }
}

void MysqlConnection::handleCmd(int status)
{
    switch (execStatus_)
    {
        case ExecStatus::RealQuery:
        {
            int err = 0;
            waitStatus_ = mysql_real_query_cont(&err, mysqlPtr_.get(), status);
            LOG_TRACE << "real_query:" << waitStatus_;
            if (waitStatus_ == 0)
            {
                if (err)
                {
                    execStatus_ = ExecStatus::None;
                    LOG_ERROR << "error:" << err << " status:" << status;
                    outputError();
                    return;
                }
                startStoreResult(false);
            }
            setChannel();
            break;
        }
        case ExecStatus::StoreResult:
        {
            MYSQL_RES *ret;
            waitStatus_ =
                mysql_store_result_cont(&ret, mysqlPtr_.get(), status);
            LOG_TRACE << "store_result:" << waitStatus_;
            if (waitStatus_ == 0)
            {
                if (!ret && mysql_errno(mysqlPtr_.get()))
                {
                    execStatus_ = ExecStatus::None;
                    LOG_ERROR << "error";
                    outputError();
                    return;
                }
                getResult(ret);
            }
            setChannel();
            break;
        }
        case ExecStatus::NextResult:
        {
            int err;
            waitStatus_ = mysql_next_result_cont(&err, mysqlPtr_.get(), status);
            if (waitStatus_ == 0)
            {
                if (err)
                {
                    execStatus_ = ExecStatus::None;
                    LOG_ERROR << "error:" << err << " status:" << status;
                    outputError();
                    return;
                }
                startStoreResult(false);
            }
            setChannel();
            break;
        }
        case ExecStatus::StmtPrepare:
        {
            int err = 0;
            waitStatus_ = mysql_stmt_prepare_cont(&err, stmtPtr_, status);
            LOG_TRACE << "stmt_prepare:" << waitStatus_;
            if (waitStatus_ == 0)
            {
                onStmtPrepared(err);
            }
            if (status_ != ConnectStatus::Bad)
            {
                setChannel();
            }
            break;
        }
        case ExecStatus::StmtExecute:
        {
            int err = 0;
            waitStatus_ = mysql_stmt_execute_cont(&err, stmtPtr_, status);
            LOG_TRACE << "stmt_execute:" << waitStatus_;
            if (waitStatus_ == 0)
            {
                onStmtExecuted(err);
            }
            if (status_ != ConnectStatus::Bad)
            {
                setChannel();
            }
            break;
        }
        case ExecStatus::StmtStoreResult:
        {
            int err = 0;
            waitStatus_ =
                mysql_stmt_store_result_cont(&err, stmtPtr_, status);
            LOG_TRACE << "stmt_store_result:" << waitStatus_;
            if (waitStatus_ == 0)
            {
                onStmtStored(err);
            }
            if (status_ != ConnectStatus::Bad)
            {
                setChannel();
            }
            break;
        }
        case ExecStatus::StmtClose:
        {
            waitStatus_ =
                mysql_stmt_close_cont(&stmtCloseRet_, stmtPtr_, status);
            LOG_TRACE << "stmt_close:" << waitStatus_;
            if (waitStatus_ == 0)
            {
                finishStmtClose();
            }
            else if (status_ != ConnectStatus::Bad)
            {
                setChannel();
            }
            break;
        }
        case ExecStatus::None:
        {
            if (waitStatus_ == 0)
                handleClosed();
            break;
        }
        default:
            return;
    }
}

void MysqlConnection::handleEvent()
{
    int status = 0;
    auto revents = channelPtr_->revents();
    if (revents & POLLIN)
        status |= MYSQL_WAIT_READ;
    if (revents & POLLOUT)
        status |= MYSQL_WAIT_WRITE;
    if (revents & POLLPRI)
        status |= MYSQL_WAIT_EXCEPT;
    status = (status & waitStatus_);
    MYSQL *ret;
    if (status_ == ConnectStatus::Connecting)
    {
        waitStatus_ = mysql_real_connect_cont(&ret, mysqlPtr_.get(), status);
        if (waitStatus_ == 0)
        {
            auto errorNo = mysql_errno(mysqlPtr_.get());
            if (!ret && errorNo)
            {
                LOG_ERROR << "Error(" << errorNo << ") \""
                          << mysql_error(mysqlPtr_.get()) << "\"";
                LOG_ERROR << "Failed to mysql_real_connect()";
                handleClosed();
                return;
            }
            if (characterSet_.empty())
            {
                status_ = ConnectStatus::Ok;
                if (okCallback_)
                {
                    auto thisPtr = shared_from_this();
                    okCallback_(thisPtr);
                }
            }
            else
            {
                startSetCharacterSet();
                return;
            }
        }
        setChannel();
    }
    else if (status_ == ConnectStatus::Ok)
    {
        handleCmd(status);
    }
    else if (status_ == ConnectStatus::SettingCharacterSet)
    {
        continueSetCharacterSet(status);
    }
}

void MysqlConnection::continueSetCharacterSet(int status)
{
    int err;
    waitStatus_ = mysql_set_character_set_cont(&err, mysqlPtr_.get(), status);
    if (waitStatus_ == 0)
    {
        if (err)
        {
            LOG_ERROR << "Error(" << err << ") \""
                      << mysql_error(mysqlPtr_.get()) << "\"";
            LOG_ERROR << "Failed to mysql_set_character_set_cont()";
            logCharacterSetRejection(characterSet_);
            handleClosed();
            return;
        }
        status_ = ConnectStatus::Ok;
        if (okCallback_)
        {
            auto thisPtr = shared_from_this();
            okCallback_(thisPtr);
        }
    }
    setChannel();
}

void MysqlConnection::startSetCharacterSet()
{
    int err;
    waitStatus_ = mysql_set_character_set_start(&err,
                                                mysqlPtr_.get(),
                                                characterSet_.data());
    if (waitStatus_ == 0)
    {
        if (err)
        {
            LOG_ERROR << "Error(" << err << ") \""
                      << mysql_error(mysqlPtr_.get()) << "\"";
            LOG_ERROR << "Failed to mysql_set_character_set_start()";
            logCharacterSetRejection(characterSet_);
            handleClosed();
            return;
        }
        status_ = ConnectStatus::Ok;
        if (okCallback_)
        {
            auto thisPtr = shared_from_this();
            okCallback_(thisPtr);
        }
    }
    else
    {
        status_ = ConnectStatus::SettingCharacterSet;
    }
    setChannel();
}

void MysqlConnection::execSqlInLoop(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback,
    Deadline deadline)
{
    LOG_TRACE << sql;
    assert(paraNum == parameters.size());
    assert(paraNum == length.size());
    assert(paraNum == format.size());
    assert(rcb);
    assert(!isWorking_);
    assert(!sql.empty());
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
    callback_ = std::move(rcb);
    isWorking_ = true;
    exceptionCallback_ = std::move(exceptCallback);
    armDeadlineCancelTimer(deadline);
    sql_ = std::string(sql.data(), sql.length());
    auto failValidation = [this](const std::string &message) {
        LOG_ERROR << message << " sql:" << sql_;
        auto exceptPtr = std::make_exception_ptr(SqlError(message, sql_));
        if (exceptionCallback_)
        {
            exceptionCallback_(exceptPtr);
        }
        exceptionCallback_ = nullptr;
        callback_ = nullptr;
        clearDeadlineState();
        isWorking_ = false;
        if (idleCb_)
        {
            idleCb_();
        }
    };
    if (parameters.size() != paraNum || length.size() != paraNum ||
        format.size() != paraNum)
    {
        failValidation("Parameter vectors size mismatch: paraNum=" +
                       std::to_string(paraNum) +
                       " parameters=" + std::to_string(parameters.size()) +
                       " length=" + std::to_string(length.size()) +
                       " format=" + std::to_string(format.size()));
        return;
    }
    scanPlaceholders(sql, placeholderPositions_, quotedQuestionMarks_);
    if (placeholderPositions_.size() != paraNum)
    {
        failValidation(
            "The number of parameters (" + std::to_string(paraNum) +
            ") does not match the number of placeholders (" +
            std::to_string(placeholderPositions_.size()) +
            ")" +
            (quotedQuestionMarks_ > 0
                 ? " ('?' inside string literals or comments is not a "
                   "placeholder)"
                 : ""));
        return;
    }
    if (quotedQuestionMarks_ > 0)
    {
        LOG_WARN << "Ignoring " << quotedQuestionMarks_
                 << " '?' inside string literals/comments in sql:" << sql_;
    }
    if (paraNum == 0)
    {
        startQuery();
        setChannel();
        return;
    }
    resetStmtState();
    preparedSql_.reserve(sql.size() + 8 * paraNum);
    compactFormats_.reserve(paraNum);
    size_t cursor = 0;
    for (size_t i = 0; i < paraNum; ++i)
    {
        const size_t pos = placeholderPositions_[i];
        preparedSql_.append(sql.data() + cursor, pos - cursor);
        cursor = pos + 1;
        if (format[i] == internal::DrogonDefaultValue)
        {
            preparedSql_.append("default");
            continue;
        }
        preparedSql_.push_back('?');
        switch (format[i])
        {
            case internal::MySqlTiny:
            case internal::MySqlShort:
            case internal::MySqlLong:
            case internal::MySqlLongLong:
            case internal::MySqlUTiny:
            case internal::MySqlUShort:
            case internal::MySqlULong:
            case internal::MySqlULongLong:
                if (!parameters[i])
                {
                    failValidation("Null buffer for numeric parameter " +
                                   std::to_string(i));
                    return;
                }
                break;
            case internal::MySqlString:
                if (length[i] < 0 ||
                    (!parameters[i] && length[i] > 0))
                {
                    failValidation("Invalid string parameter " +
                                   std::to_string(i));
                    return;
                }
                break;
            case internal::MySqlNull:
                break;
            default:
                failValidation("MySQL does not recognize the parameter type " +
                               std::to_string(format[i]));
                return;
        }
        compactFormats_.push_back(format[i]);
        stmtParamPtrs_.push_back(parameters[i]);
        stmtParamLengths_.push_back(
            format[i] == internal::MySqlString
                ? static_cast<unsigned long>(length[i])
                : 0);
        stmtParamIsNull_.push_back(format[i] == internal::MySqlNull ? 1 : 0);
        stmtParamError_.push_back(0);
    }
    preparedSql_.append(sql.data() + cursor, sql.size() - cursor);
    static const char emptyString[] = "";
    stmtBinds_.reserve(compactFormats_.size());
    for (size_t b = 0; b < compactFormats_.size(); ++b)
    {
        MYSQL_BIND bind{};
        bind.length = &stmtParamLengths_[b];
        bind.is_null = &stmtParamIsNull_[b];
        bind.error = &stmtParamError_[b];
        const char *ptr = stmtParamPtrs_[b];
        switch (compactFormats_[b])
        {
            case internal::MySqlTiny:
                bind.buffer_type = MYSQL_TYPE_TINY;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(char);
                break;
            case internal::MySqlUTiny:
                bind.buffer_type = MYSQL_TYPE_TINY;
                bind.is_unsigned = 1;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(unsigned char);
                break;
            case internal::MySqlShort:
                bind.buffer_type = MYSQL_TYPE_SHORT;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(short);
                break;
            case internal::MySqlUShort:
                bind.buffer_type = MYSQL_TYPE_SHORT;
                bind.is_unsigned = 1;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(unsigned short);
                break;
            case internal::MySqlLong:
                bind.buffer_type = MYSQL_TYPE_LONG;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(int32_t);
                break;
            case internal::MySqlULong:
                bind.buffer_type = MYSQL_TYPE_LONG;
                bind.is_unsigned = 1;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(uint32_t);
                break;
            case internal::MySqlLongLong:
                bind.buffer_type = MYSQL_TYPE_LONGLONG;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(int64_t);
                break;
            case internal::MySqlULongLong:
                bind.buffer_type = MYSQL_TYPE_LONGLONG;
                bind.is_unsigned = 1;
                bind.buffer = const_cast<char *>(ptr);
                bind.buffer_length = sizeof(uint64_t);
                break;
            case internal::MySqlNull:
                bind.buffer_type = MYSQL_TYPE_NULL;
                bind.buffer = nullptr;
                break;
            case internal::MySqlString:
            default:
                bind.buffer_type = MYSQL_TYPE_STRING;
                bind.buffer = const_cast<char *>(ptr ? ptr : emptyString);
                bind.buffer_length = stmtParamLengths_[b];
                break;
        }
        if (compactFormats_[b] != internal::MySqlString &&
            compactFormats_[b] != internal::MySqlNull)
        {
            stmtParamLengths_[b] = bind.buffer_length;
        }
        stmtBinds_.push_back(bind);
    }
    auto cacheIt = stmtCache_.find(preparedSql_);
    if (cacheIt != stmtCache_.end())
    {
        stmtPtr_ = cacheIt->second.stmt;
        stmtFromCache_ = true;
        activeStmtCacheKey_ = preparedSql_;
        stmtCacheParamCount_ = cacheIt->second.paramCount;
        activeStmtMeta_ = cacheIt->second.meta;
        stmtCacheOrder_.splice(stmtCacheOrder_.end(),
                               stmtCacheOrder_,
                               cacheIt->second.lruIt);
        onStmtPrepared(0);
    }
    else
    {
        stmtFromCache_ = false;
        activeStmtCacheKey_.clear();
        stmtCacheParamCount_ = 0;
        startStmtPrepare();
    }
    if (status_ == ConnectStatus::Ok)
    {
        setChannel();
    }
}

void MysqlConnection::cancelCurrentQueryViaKill()
{
    const unsigned long threadId = mysql_thread_id(mysqlPtr_.get());
    if (threadId == 0)
    {
        return;
    }
    const std::string host = host_;
    const std::string user = user_;
    const std::string passwd = passwd_;
    const std::string dbname = dbname_;
    const unsigned int port = port_.empty() ? 3306 : atol(port_.c_str());
    if (killInFlight_->exchange(true))
    {
        return;
    }
    try
    {
        std::thread([host, user, passwd, dbname, port, threadId,
                     inFlight = killInFlight_]() {
            struct FlagReset
            {
                std::shared_ptr<std::atomic<bool>> flag;
                ~FlagReset()
                {
                    flag->store(false);
                }
            } reset{inFlight};
            MysqlThreadEnv env;
            (void)env;
            MYSQL *killConn = mysql_init(nullptr);
            if (killConn == nullptr)
            {
                return;
            }
            int connectTimeout = 5;
            mysql_options(killConn,
                          MYSQL_OPT_CONNECT_TIMEOUT,
                          &connectTimeout);
            MYSQL *connected = mysql_real_connect(
                killConn,
                host.empty() ? nullptr : host.c_str(),
                user.empty() ? nullptr : user.c_str(),
                passwd.empty() ? nullptr : passwd.c_str(),
                dbname.empty() ? nullptr : dbname.c_str(),
                port,
                nullptr,
                0);
            if (connected != nullptr)
            {
                char killSql[64];
                std::snprintf(killSql,
                              sizeof(killSql),
                              "KILL QUERY %lu",
                              threadId);
                if (mysql_query(killConn, killSql) != 0)
                {
                    // KILL QUERY needs PROCESS/SUPER (or same-user); when it
                    // fails the statement keeps running server-side and the
                    // connection stays busy until it finishes.
                    LOG_WARN << "MySQL deadline cancellation failed: could "
                                "not KILL QUERY "
                             << threadId << ": " << mysql_error(killConn)
                             << " (the statement may keep running "
                                "server-side)";
                }
            }
            mysql_close(killConn);
        }).detach();
    }
    catch (...)
    {
        killInFlight_->store(false);
    }
}

void MysqlConnection::outputError()
{
    channelPtr_->disableAll();
    auto errorNo = mysql_errno(mysqlPtr_.get());
    LOG_ERROR << "Error(" << errorNo << ") [" << mysql_sqlstate(mysqlPtr_.get())
              << "] \"" << mysql_error(mysqlPtr_.get()) << "\"";
    LOG_ERROR << "sql:" << sql_;
    if (isWorking_)
    {
        auto exceptPtr =
            deadlineCancelled_
                ? std::make_exception_ptr(
                      TimeoutError("SQL execution deadline exceeded"))
                : std::make_exception_ptr(SqlError(
                      mysql_error(mysqlPtr_.get()),
                      sql_,
                      errorNo,
                      0,
                      mysql_sqlstate(mysqlPtr_.get())));
        try
        {
            exceptionCallback_(exceptPtr);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "MySQL exception callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR
                << "MySQL exception callback threw an unknown exception";
        }
        exceptionCallback_ = nullptr;

        callback_ = nullptr;
        clearDeadlineState();
        isWorking_ = false;
        if (errorNo != CR_SERVER_GONE_ERROR && errorNo != CR_SERVER_LOST)
        {
            if (idleCb_)
            {
                idleCb_();
            }
        }
    }
    if (errorNo == CR_SERVER_GONE_ERROR || errorNo == CR_SERVER_LOST)
    {
        handleClosed();
    }
}

void MysqlConnection::startQuery()
{
    int err;
    waitStatus_ = mysql_real_query_start(&err,
                                         mysqlPtr_.get(),
                                         sql_.c_str(),
                                         sql_.length());
    LOG_TRACE << "real_query:" << waitStatus_;
    execStatus_ = ExecStatus::RealQuery;
    if (waitStatus_ == 0)
    {
        if (err)
        {
            LOG_ERROR << "error";
            loop_->queueInLoop(
                [thisPtr = shared_from_this()] { thisPtr->outputError(); });
            return;
        }
        startStoreResult(true);
    }
}

void MysqlConnection::startStoreResult(bool queueInLoop)
{
    MYSQL_RES *ret;
    execStatus_ = ExecStatus::StoreResult;
    waitStatus_ = mysql_store_result_start(&ret, mysqlPtr_.get());
    LOG_TRACE << "store_result:" << waitStatus_;
    if (waitStatus_ == 0)
    {
        execStatus_ = ExecStatus::None;
        if (!ret && mysql_errno(mysqlPtr_.get()))
        {
            if (queueInLoop)
            {
                loop_->queueInLoop(
                    [thisPtr = shared_from_this()] { thisPtr->outputError(); });
            }
            else
            {
                outputError();
            }
            return;
        }
        if (queueInLoop)
        {
            loop_->queueInLoop([thisPtr = shared_from_this(), ret] {
                thisPtr->getResult(ret);
            });
        }
        else
        {
            getResult(ret);
        }
    }
}

void MysqlConnection::getResult(MYSQL_RES *res)
{
    auto resultPtr = std::shared_ptr<MYSQL_RES>(res, [](MYSQL_RES *r) {
        mysql_free_result(r);
    });
    auto Result = makeResult(std::move(resultPtr),
                             mysql_affected_rows(mysqlPtr_.get()),
                             mysql_insert_id(mysqlPtr_.get()));
    if (isWorking_)
    {
        if (!mysql_more_results(mysqlPtr_.get()))
        {
            clearDeadlineState();
        }
        try
        {
            callback_(Result);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "MySQL result callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "MySQL result callback threw an unknown exception";
        }
        if (!mysql_more_results(mysqlPtr_.get()))
        {
            callback_ = nullptr;
            exceptionCallback_ = nullptr;
            isWorking_ = false;
            if (idleCb_)
            {
                idleCb_();
            }
        }
        else
        {
            execStatus_ = ExecStatus::NextResult;
            int err;
            waitStatus_ = mysql_next_result_start(&err, mysqlPtr_.get());
            if (waitStatus_ == 0)
            {
                if (err)
                {
                    execStatus_ = ExecStatus::None;
                    LOG_ERROR << "error:" << err;
                    outputError();
                    return;
                }
                startStoreResult(false);
            }
        }
    }
}
void MysqlConnection::resetStmtState()
{
    stmtPtr_ = nullptr;
    stmtFromCache_ = false;
    activeStmtCacheKey_.clear();
    stmtCacheParamCount_ = 0;
    activeStmtMeta_.reset();
    stmtServerGone_ = false;
    preparedSql_.clear();
    stmtParamPtrs_.clear();
    stmtParamLengths_.clear();
    stmtParamIsNull_.clear();
    stmtParamError_.clear();
    stmtBinds_.clear();
    compactFormats_.clear();
    switch (execStatus_)
    {
        case ExecStatus::StmtPrepare:
        case ExecStatus::StmtExecute:
        case ExecStatus::StmtStoreResult:
        case ExecStatus::StmtClose:
            execStatus_ = ExecStatus::None;
            break;
        default:
            break;
    }
}

void MysqlConnection::startStmtPrepare()
{
    stmtPtr_ = mysql_stmt_init(mysqlPtr_.get());
    if (!stmtPtr_)
    {
        failStmtExecution();
        return;
    }
    execStatus_ = ExecStatus::StmtPrepare;
    int err = 0;
    waitStatus_ = mysql_stmt_prepare_start(&err,
                                           stmtPtr_,
                                           preparedSql_.c_str(),
                                           preparedSql_.length());
    LOG_TRACE << "stmt_prepare:" << waitStatus_;
    if (waitStatus_ == 0)
    {
        onStmtPrepared(err);
    }
}

void MysqlConnection::onStmtPrepared(int err)
{
    if (err)
    {
        failStmtExecution();
        return;
    }
    const unsigned long serverParams =
        stmtFromCache_ ? stmtCacheParamCount_
                       : mysql_stmt_param_count(stmtPtr_);
    if (serverParams != stmtBinds_.size())
    {
        if (stmtFromCache_)
        {
            eraseStmtCacheEntry(activeStmtCacheKey_);
            stmtFromCache_ = false;
        }
        failStmtExecution(
            "Prepared statement parameter count mismatch: server=" +
            std::to_string(serverParams) +
            " bound=" + std::to_string(stmtBinds_.size()));
        return;
    }
    if (!stmtBinds_.empty() &&
        mysql_stmt_bind_param(stmtPtr_, stmtBinds_.data()) != 0)
    {
        failStmtExecution();
        return;
    }
    if (!stmtFromCache_)
    {
        stmtFromCache_ = insertStmtCache(preparedSql_, stmtPtr_, serverParams);
        if (stmtFromCache_)
        {
            activeStmtCacheKey_ = preparedSql_;
            stmtCacheParamCount_ = serverParams;
        }
    }
    startStmtExecute();
}

void MysqlConnection::startStmtExecute()
{
    execStatus_ = ExecStatus::StmtExecute;
    int err = 0;
    waitStatus_ = mysql_stmt_execute_start(&err, stmtPtr_);
    LOG_TRACE << "stmt_execute:" << waitStatus_;
    if (waitStatus_ == 0)
    {
        onStmtExecuted(err);
    }
}

void MysqlConnection::onStmtExecuted(int err)
{
    if (err)
    {
        failStmtExecution();
        return;
    }
    if (mysql_stmt_field_count(stmtPtr_) > 0)
    {
        startStmtStoreResult();
    }
    else
    {
        finishStmtResult();
    }
}

void MysqlConnection::startStmtStoreResult()
{
    execStatus_ = ExecStatus::StmtStoreResult;
    int err = 0;
    waitStatus_ = mysql_stmt_store_result_start(&err, stmtPtr_);
    LOG_TRACE << "stmt_store_result:" << waitStatus_;
    if (waitStatus_ == 0)
    {
        onStmtStored(err);
    }
}

void MysqlConnection::onStmtStored(int err)
{
    if (err)
    {
        failStmtExecution();
        return;
    }
    finishStmtResult();
}

void MysqlConnection::finishStmtResult()
{
    MysqlResultImpl::OwnedData rows;
    const unsigned long long insertId = mysql_stmt_insert_id(stmtPtr_);
    unsigned long long affectedRows = mysql_stmt_affected_rows(stmtPtr_);
    std::shared_ptr<const MysqlResultImpl::PreparedMeta> meta =
        activeStmtMeta_;
    if (mysql_stmt_field_count(stmtPtr_) > 0)
    {
        if (!meta)
        {
            MYSQL_RES *metaRes = mysql_stmt_result_metadata(stmtPtr_);
            if (!metaRes)
            {
                failStmtExecution();
                return;
            }
            const unsigned int fieldCount = mysql_num_fields(metaRes);
            const MYSQL_FIELD *metaFields = mysql_fetch_fields(metaRes);
            if (!metaFields && fieldCount > 0)
            {
                mysql_free_result(metaRes);
                failStmtExecution();
                return;
            }
            std::vector<MysqlResultImpl::FieldInfo> fields;
            fields.reserve(fieldCount);
            for (unsigned int i = 0; i < fieldCount; ++i)
            {
                const MYSQL_FIELD &f = metaFields[i];
                fields.push_back(
                    MysqlResultImpl::FieldInfo{f.name ? f.name : "",
                                               f.type,
                                               f.flags,
                                               f.length,
                                               f.decimals});
            }
            mysql_free_result(metaRes);
            meta = MysqlResultImpl::buildMeta(std::move(fields));
            if (!activeStmtCacheKey_.empty())
            {
                auto cacheIt = stmtCache_.find(activeStmtCacheKey_);
                if (cacheIt != stmtCache_.end())
                {
                    cacheIt->second.meta = meta;
                }
                activeStmtMeta_ = meta;
            }
        }
        affectedRows = mysql_stmt_num_rows(stmtPtr_);
        if (!fetchAllStmtRows(stmtPtr_, meta->fields, rows))
        {
            failStmtExecution();
            return;
        }
    }
    if (!meta)
    {
        meta = MysqlResultImpl::buildMeta(
            std::vector<MysqlResultImpl::FieldInfo>{});
    }
    if (mysql_stmt_more_results(stmtPtr_))
    {
        stmtServerGone_ = true;
        failStmtExecution(
            "Multiple result sets from a single prepared statement are "
            "not supported");
        return;
    }
    Result result{std::make_shared<MysqlResultImpl>(
        std::move(meta),
        std::move(rows),
        static_cast<Result::SizeType>(affectedRows),
        insertId)};
    if (isWorking_)
    {
        clearDeadlineState();
        try
        {
            callback_(result);
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "MySQL result callback threw: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "MySQL result callback threw an unknown exception";
        }
        callback_ = nullptr;
        exceptionCallback_ = nullptr;
        isWorking_ = false;
    }
    startStmtClose();
}

void MysqlConnection::startStmtClose()
{
    if (stmtFromCache_)
    {
        finishStmtClose();
        return;
    }
    if (!stmtPtr_)
    {
        finishStmtClose();
        return;
    }
    execStatus_ = ExecStatus::StmtClose;
    waitStatus_ = mysql_stmt_close_start(&stmtCloseRet_, stmtPtr_);
    LOG_TRACE << "stmt_close:" << waitStatus_;
    if (waitStatus_ == 0)
    {
        finishStmtClose();
    }
}

void MysqlConnection::finishStmtClose()
{
    const bool serverGone = stmtServerGone_;
    execStatus_ = ExecStatus::None;
    stmtPtr_ = nullptr;
    resetStmtState();
    if (serverGone)
    {
        handleClosed();
        return;
    }
    if (idleCb_)
    {
        idleCb_();
    }
}

void MysqlConnection::failStmtExecution(std::string message)
{
    const unsigned int errorNo =
        stmtPtr_ ? mysql_stmt_errno(stmtPtr_) : mysql_errno(mysqlPtr_.get());
    const char *sqlState =
        stmtPtr_ ? mysql_stmt_sqlstate(stmtPtr_)
                 : mysql_sqlstate(mysqlPtr_.get());
    if (message.empty())
    {
        message =
            stmtPtr_ ? mysql_stmt_error(stmtPtr_) : mysql_error(mysqlPtr_.get());
    }
    LOG_ERROR << "Error(" << errorNo << ") [" << (sqlState ? sqlState : "")
              << "] \"" << message << "\"";
    LOG_ERROR << "sql:" << sql_;
    stmtServerGone_ = stmtServerGone_ ||
                      errorNo == CR_SERVER_GONE_ERROR ||
                      errorNo == CR_SERVER_LOST;
    if (stmtFromCache_ && isStmtGoneError(errorNo))
    {
        purgeStmtCacheOnStmtGone();
        stmtFromCache_ = false;
    }
    if (isWorking_)
    {
        auto exceptPtr =
            deadlineCancelled_
                ? std::make_exception_ptr(
                      TimeoutError("SQL execution deadline exceeded"))
                : std::make_exception_ptr(
                      SqlError(message, sql_, errorNo, 0, sqlState));
        if (exceptionCallback_)
        {
            try
            {
                exceptionCallback_(exceptPtr);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "MySQL exception callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR
                    << "MySQL exception callback threw an unknown "
                       "exception";
            }
        }
        exceptionCallback_ = nullptr;
        callback_ = nullptr;
        isWorking_ = false;
    }
    clearDeadlineState();
    if (stmtServerGone_)
    {
        if (stmtFromCache_)
        {
            eraseStmtCacheEntry(activeStmtCacheKey_);
            stmtFromCache_ = false;
        }
        if (stmtPtr_)
        {
            mysql_stmt_close(stmtPtr_);
            stmtPtr_ = nullptr;
        }
        resetStmtState();
        execStatus_ = ExecStatus::None;
        handleClosed();
        return;
    }
    startStmtClose();
}

bool MysqlConnection::isStmtGoneError(unsigned int errorNo)
{
    switch (errorNo)
    {
        case 1243:
        case CR_NO_PREPARE_STMT:
        case CR_NO_STMT_METADATA:
        case CR_STMT_CLOSED:
        case CR_NEW_STMT_METADATA:
        case CR_INVALID_STMT:
#ifdef CR_STMT_NO_RESULT
        case CR_STMT_NO_RESULT:
#endif
            return true;
        default:
            return false;
    }
}

bool MysqlConnection::insertStmtCache(const std::string &key,
                                      MYSQL_STMT *stmt,
                                      unsigned long paramCount)
{
    if (stmtCache_.find(key) != stmtCache_.end())
    {
        return false;
    }
    if (stmtCache_.size() >= kMaxCachedStmts && !stmtCacheOrder_.empty())
    {
        const std::string victim = stmtCacheOrder_.front();
        stmtCacheOrder_.pop_front();
        auto it = stmtCache_.find(
            std::string_view{victim.data(), victim.size()});
        if (it != stmtCache_.end())
        {
            mysql_stmt_close(it->second.stmt);
            stmtCache_.erase(it);
        }
    }
    stmtCacheOrder_.push_back(key);
    const std::string &stored = stmtCacheOrder_.back();
    stmtCache_.emplace(std::string_view{stored.data(), stored.size()},
                       CachedStmt{stmt,
                                  paramCount,
                                  nullptr,
                                  std::prev(stmtCacheOrder_.end())});
    return true;
}

void MysqlConnection::eraseStmtCacheEntry(const std::string &key)
{
    auto it = stmtCache_.find(key);
    if (it == stmtCache_.end())
    {
        return;
    }
    stmtCacheOrder_.erase(it->second.lruIt);
    stmtCache_.erase(it);
}

void MysqlConnection::purgeStmtCacheOnStmtGone()
{
    for (const auto &kv : stmtCache_)
    {
        if (kv.second.stmt != stmtPtr_)
        {
            mysql_stmt_close(kv.second.stmt);
        }
    }
    stmtCache_.clear();
    stmtCacheOrder_.clear();
}

void MysqlConnection::closeAllCachedStmts()
{
    for (const auto &kv : stmtCache_)
    {
        mysql_stmt_close(kv.second.stmt);
    }
    stmtCache_.clear();
    stmtCacheOrder_.clear();
}

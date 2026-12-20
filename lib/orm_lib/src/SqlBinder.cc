#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/SqlBinder.h>
#include <drogon/utils/Utilities.h>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#if defined(__cpp_lib_format)
#include <format>
#endif
#if USE_MYSQL
#include <mysql.h>
#endif

using namespace drogon::orm;
using namespace drogon::orm::internal;

namespace
{
bool isPlaceholderWordChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

// Scans a '...' or "..." region starting at `start` (the opening quote);
// returns the index just past the closing quote. Doubled quotes ('' / "")
// are treated as escapes; an unterminated region runs to the end.
size_t scanSqlQuotedRegion(std::string_view sql, size_t start, char quote)
{
    const size_t n = sql.size();
    size_t i = start + 1;
    while (i < n)
    {
        if (sql[i] == quote)
        {
            if (i + 1 < n && sql[i + 1] == quote)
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

// Scans a $tag$...$tag$ region starting at `start`; returns the index just
// past the closing tag, or `start` when `start` does not open a dollar
// quote (e.g. a $1 placeholder). Tags must start with a letter or underscore
// per the PostgreSQL lexer; $$ (empty tag) is allowed.
size_t scanDollarQuotedRegion(std::string_view sql, size_t start)
{
    const size_t n = sql.size();
    size_t j = start + 1;
    if (j < n && sql[j] != '$')
    {
        if (!((sql[j] >= 'a' && sql[j] <= 'z') ||
              (sql[j] >= 'A' && sql[j] <= 'Z') || sql[j] == '_'))
        {
            return start;
        }
        while (j < n && isPlaceholderWordChar(sql[j]))
        {
            ++j;
        }
    }
    if (j >= n || sql[j] != '$')
    {
        return start;
    }
    const std::string_view delimiter = sql.substr(start, j - start + 1);
    const size_t close = sql.find(delimiter, j + 1);
    if (close == std::string_view::npos)
    {
        return n;
    }
    return close + delimiter.size();
}
}

void SqlBinder::exec()
{
    execed_ = true;
    if (type_ == ClientType::PostgreSQL)
    {
        for (size_t i = 0; i < parameters_.size(); ++i)
        {
            if (formats_[i] == 0 && parameters_[i] != nullptr &&
                lengths_[i] > 0 &&
                std::memchr(parameters_[i], '\0',
                            static_cast<size_t>(lengths_[i])) != nullptr)
            {
                SqlError error("Text parameter contains a NUL byte",
                               std::string(sqlViewPtr_, sqlViewLength_));
                if (mode_ == Mode::Blocking && !destructed_)
                    throw error;
                if (isExceptionPtr_)
                {
                    if (exceptionPtrCallback_)
                        exceptionPtrCallback_(std::make_exception_ptr(error));
                }
                else if (exceptionCallback_)
                {
                    exceptionCallback_(error);
                }
                return;
            }
        }
    }
    if (mode_ == Mode::NonBlocking)
    {
        struct ExecContext
        {
            std::shared_ptr<CallbackHolderBase> holder;
            std::vector<std::shared_ptr<void>> objs;
            std::shared_ptr<ParamArena> arena;
            std::shared_ptr<std::string> sqlPtr;
            DrogonDbExceptionCallback exceptionCallback;
            ExceptPtrCallback exceptionPtrCallback;
            bool isExceptionPtr{false};
        };
        auto ctx = std::make_shared<ExecContext>();
        ctx->holder = std::move(callbackHolder_);
        ctx->objs = std::move(objs_);
        ctx->arena = std::move(arena_);
        ctx->sqlPtr = std::move(sqlPtr_);
        ctx->exceptionCallback = std::move(exceptionCallback_);
        ctx->exceptionPtrCallback = std::move(exceptionPtrCallback_);
        ctx->isExceptionPtr = isExceptionPtr_;
        client_.execSql(
            sqlViewPtr_,
            sqlViewLength_,
            parametersNumber_,
            std::move(parameters_),
            std::move(lengths_),
            std::move(formats_),
            [ctx](const Result &r) {
                std::vector<std::shared_ptr<void>> objs;
                objs.swap(ctx->objs);
                objs.clear();
                if (ctx->holder)
                {
                    ctx->holder->execCallback(r);
                }
            },
            [ctx](const std::exception_ptr &exception) {
                if (!ctx->isExceptionPtr)
                {
                    if (ctx->exceptionCallback)
                    {
                        try
                        {
                            std::rethrow_exception(exception);
                        }
                        catch (const DrogonDbException &e)
                        {
                            ctx->exceptionCallback(e);
                        }
                    }
                }
                else if (ctx->exceptionPtrCallback)
                {
                    ctx->exceptionPtrCallback(exception);
                }
            });
    }
    else
    {
        auto pro = std::make_shared<std::promise<Result>>();
        auto f = pro->get_future();

        client_.execSql(
            sqlViewPtr_,
            sqlViewLength_,
            parametersNumber_,
            std::move(parameters_),
            std::move(lengths_),
            std::move(formats_),
            [pro](const Result &r) { pro->set_value(r); },
            [pro](const std::exception_ptr &exception) {
                try
                {
                    pro->set_exception(exception);
                }
                catch (...)
                {
                    assert(0);
                }
            });

        try
        {
            const Result &v = f.get();
            if (callbackHolder_)
            {
                callbackHolder_->execCallback(v);
            }
        }
        catch (const DrogonDbException &exception)
        {
            if (!destructed_)
            {
                std::rethrow_exception(std::current_exception());
            }
            else
            {
                if (exceptionCallback_)
                {
                    exceptionCallback_(exception);
                }
            }
        }
    }
}

SqlBinder::~SqlBinder()
{
    destructed_ = true;
    if (!execed_)
    {
        exec();
    }
}

SqlBinder &SqlBinder::operator<<(const RawParameter &param)
{
    objs_.push_back(param.obj);
    parameters_.push_back(param.parameter);
    lengths_.push_back(param.length);
    formats_.push_back(param.format);
    ++parametersNumber_;
    return *this;
}

SqlBinder &SqlBinder::operator<<(RawParameter &&param)
{
    objs_.push_back(std::move(param.obj));
    parameters_.push_back(std::move(param.parameter));
    lengths_.push_back(std::move(param.length));
    formats_.push_back(std::move(param.format));
    ++parametersNumber_;
    return *this;
}

SqlBinder &SqlBinder::operator<<(const std::string_view &str)
{
    parameters_.push_back(arenaCopy(str.data(), str.length()));
    lengths_.push_back(static_cast<int>(str.length()));
    ++parametersNumber_;
    if (type_ == ClientType::PostgreSQL)
    {
        formats_.push_back(0);
    }
    else if (type_ == ClientType::Mysql)
    {
        formats_.push_back(MySqlString);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        formats_.push_back(Sqlite3TypeText);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        formats_.push_back(OdbcTypeText);
    }
    return *this;
}

SqlBinder &SqlBinder::operator<<(const std::string &str)
{
    ++parametersNumber_;
    parameters_.push_back(arenaCopy(str.data(), str.size()));
    lengths_.push_back(static_cast<int>(str.size()));
    if (type_ == ClientType::PostgreSQL)
    {
        formats_.push_back(0);
    }
    else if (type_ == ClientType::Mysql)
    {
        formats_.push_back(MySqlString);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        formats_.push_back(Sqlite3TypeText);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        formats_.push_back(OdbcTypeText);
    }
    return *this;
}

SqlBinder &SqlBinder::operator<<(std::string &&str)
{
    ++parametersNumber_;
    const std::size_t size = str.size();
    if (size >= 256)
    {
        auto holder = std::make_shared<std::string>(std::move(str));
        parameters_.push_back(holder->data());
        objs_.push_back(std::move(holder));
    }
    else
    {
        parameters_.push_back(arenaCopy(str.data(), size));
    }
    lengths_.push_back(static_cast<int>(size));
    if (type_ == ClientType::PostgreSQL)
    {
        formats_.push_back(0);
    }
    else if (type_ == ClientType::Mysql)
    {
        formats_.push_back(MySqlString);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        formats_.push_back(Sqlite3TypeText);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        formats_.push_back(OdbcTypeText);
    }
    return *this;
}

SqlBinder &SqlBinder::operator<<(const std::vector<char> &v)
{
    ++parametersNumber_;
    parameters_.push_back(arenaCopy(v.data(), v.size()));
    lengths_.push_back(static_cast<int>(v.size()));
    if (type_ == ClientType::PostgreSQL)
    {
        formats_.push_back(1);
    }
    else if (type_ == ClientType::Mysql)
    {
        formats_.push_back(MySqlString);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        formats_.push_back(Sqlite3TypeBlob);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        formats_.push_back(OdbcTypeBlob);
    }
    return *this;
}

SqlBinder &SqlBinder::operator<<(std::vector<char> &&v)
{
    ++parametersNumber_;
    const std::size_t size = v.size();
    if (size >= 256)
    {
        auto holder = std::make_shared<std::vector<char>>(std::move(v));
        parameters_.push_back(holder->data());
        objs_.push_back(std::move(holder));
    }
    else
    {
        parameters_.push_back(arenaCopy(v.data(), size));
    }
    lengths_.push_back(static_cast<int>(size));
    if (type_ == ClientType::PostgreSQL)
    {
        formats_.push_back(1);
    }
    else if (type_ == ClientType::Mysql)
    {
        formats_.push_back(MySqlString);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        formats_.push_back(Sqlite3TypeBlob);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        formats_.push_back(OdbcTypeBlob);
    }
    return *this;
}

SqlBinder &SqlBinder::operator<<(double f)
{
    if (type_ == ClientType::Sqlite3)
    {
        ++parametersNumber_;
        auto obj = std::make_shared<double>(f);
        objs_.push_back(obj);
        formats_.push_back(Sqlite3TypeDouble);
        lengths_.push_back(0);
        parameters_.push_back((char *)(obj.get()));
        return *this;
    }
    char buffer[64];
    const int len = std::snprintf(buffer, sizeof(buffer), "%.17g", f);
    if (len < 0 || static_cast<size_t>(len) >= sizeof(buffer))
    {
#if defined(__cpp_lib_format)
        return operator<<(std::format("{:.17g}", f));
#else
        std::stringstream ss;
        ss << std::setprecision(17) << f;
        return operator<<(ss.str());
#endif
    }
    return operator<<(std::string_view(buffer, static_cast<size_t>(len)));
}

SqlBinder &SqlBinder::operator<<(std::nullptr_t)
{
    ++parametersNumber_;
    parameters_.push_back(nullptr);
    lengths_.push_back(0);
    if (type_ == ClientType::PostgreSQL)
    {
        formats_.push_back(0);
    }
    else if (type_ == ClientType::Mysql)
    {
        formats_.push_back(MySqlNull);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        formats_.push_back(Sqlite3TypeNull);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        formats_.push_back(OdbcTypeNull);
    }
    return *this;
}

SqlBinder &SqlBinder::operator<<(DefaultValue dv)
{
    (void)dv;
    if (type_ == ClientType::PostgreSQL)
    {
        if (!sqlPtr_)
            sqlPtr_ = std::make_shared<std::string>();
        const std::string_view sqlView{sqlViewPtr_, sqlViewLength_};
        const uint64_t target = parametersNumber_ + 1;
        const size_t n = sqlView.size();
        std::string rewritten;
        rewritten.reserve(n + 16);
        size_t i = 0;
        while (i < n)
        {
            const char c = sqlView[i];
            // Copy comments, quoted identifiers, string literals and
            // dollar-quoted strings verbatim: a "$N" inside any of them is
            // not a parameter placeholder and must not be rewritten.
            if (c == '-' && i + 1 < n && sqlView[i + 1] == '-')
            {
                const size_t end = sqlView.find('\n', i);
                const size_t stop =
                    end == std::string_view::npos ? n : end + 1;
                rewritten.append(sqlView.data() + i, stop - i);
                i = stop;
                continue;
            }
            if (c == '/' && i + 1 < n && sqlView[i + 1] == '*')
            {
                const size_t end = sqlView.find("*/", i + 2);
                const size_t stop =
                    end == std::string_view::npos ? n : end + 2;
                rewritten.append(sqlView.data() + i, stop - i);
                i = stop;
                continue;
            }
            if (c == '"' || c == '\'')
            {
                const size_t stop = scanSqlQuotedRegion(sqlView, i, c);
                rewritten.append(sqlView.data() + i, stop - i);
                i = stop;
                continue;
            }
            if (c == '$')
            {
                const size_t stop = scanDollarQuotedRegion(sqlView, i);
                if (stop > i)
                {
                    rewritten.append(sqlView.data() + i, stop - i);
                    i = stop;
                    continue;
                }
                // Not a dollar quote; fall through to placeholder handling.
            }
            if (c == '$' && i + 1 < n && sqlView[i + 1] >= '0' &&
                sqlView[i + 1] <= '9')
            {
                size_t j = i + 1;
                uint64_t num = 0;
                while (j < n && sqlView[j] >= '0' && sqlView[j] <= '9')
                {
                    if (num < (std::numeric_limits<uint64_t>::max)() / 10)
                    {
                        num = num * 10 +
                              static_cast<uint64_t>(sqlView[j] - '0');
                    }
                    ++j;
                }
                const bool boundary =
                    j >= n || !isPlaceholderWordChar(sqlView[j]);
                if (boundary)
                {
                    if (num == target)
                    {
                        rewritten += "default";
                    }
                    else if (num > target)
                    {
                        rewritten.push_back('$');
                        rewritten += std::to_string(num - 1);
                    }
                    else
                    {
                        rewritten.append(sqlView.data() + i, j - i);
                    }
                    i = j;
                    continue;
                }
            }
            rewritten.push_back(c);
            ++i;
        }
        *sqlPtr_ = std::move(rewritten);
        sqlViewPtr_ = sqlPtr_->data();
        sqlViewLength_ = sqlPtr_->length();
    }
    else if (type_ == ClientType::Mysql)
    {
        ++parametersNumber_;
        parameters_.push_back(nullptr);
        lengths_.push_back(0);
        formats_.push_back(DrogonDefaultValue);
    }
    else if (type_ == ClientType::Sqlite3)
    {
        LOG_FATAL << "default not supported in sqlite3";
        exit(1);
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        ++parametersNumber_;
        parameters_.push_back(nullptr);
        lengths_.push_back(0);
        formats_.push_back(OdbcTypeNull);
    }
    return *this;
}


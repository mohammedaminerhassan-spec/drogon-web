#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/SqlBinder.h>
#include <drogon/utils/Utilities.h>
#include <cstdio>
#include <cstring>
#include <future>
#include <regex>
#if defined(__cpp_lib_format)
#include <format>
#endif
#if USE_MYSQL
#include <mysql.h>
#endif

using namespace drogon::orm;
using namespace drogon::orm::internal;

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
            std::shared_ptr<std::string> sqlPtr;
            DrogonDbExceptionCallback exceptionCallback;
            ExceptPtrCallback exceptionPtrCallback;
            bool isExceptionPtr{false};
        };
        auto ctx = std::make_shared<ExecContext>();
        ctx->holder = std::move(callbackHolder_);
        ctx->objs = std::move(objs_);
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
    auto obj = std::make_shared<std::string>(str.data(), str.length());
    parameters_.push_back(obj->data());
    lengths_.push_back(static_cast<int>(obj->length()));
    objs_.push_back(obj);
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
    auto obj = std::make_shared<std::string>(str);
    objs_.push_back(obj);
    ++parametersNumber_;
    parameters_.push_back(obj->data());
    lengths_.push_back(static_cast<int>(obj->length()));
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
    std::shared_ptr<std::string> obj =
        std::make_shared<std::string>(std::move(str));
    objs_.push_back(obj);
    ++parametersNumber_;
    parameters_.push_back((char *)obj->c_str());
    lengths_.push_back(static_cast<int>(obj->length()));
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
    std::shared_ptr<std::vector<char>> obj =
        std::make_shared<std::vector<char>>(v);
    objs_.push_back(obj);
    ++parametersNumber_;
    parameters_.push_back((char *)obj->data());
    lengths_.push_back(static_cast<int>(obj->size()));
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
    std::shared_ptr<std::vector<char>> obj =
        std::make_shared<std::vector<char>>(std::move(v));
    objs_.push_back(obj);
    ++parametersNumber_;
    parameters_.push_back((char *)obj->data());
    lengths_.push_back(static_cast<int>(obj->size()));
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
        std::regex r("\\$" + std::to_string(parametersNumber_ + 1) + "\\b");
        if (!sqlPtr_)
            sqlPtr_ = std::make_shared<std::string>();

        *sqlPtr_ = std::regex_replace(sqlViewPtr_, r, "default");
        size_t i = parametersNumber_ + 2;
        while ((sqlPtr_->find("$" + std::to_string(i))) != std::string::npos)
        {
            r = "\\$" + std::to_string(i) + "\\b";
            *sqlPtr_ = std::regex_replace(sqlPtr_->data(),
                                          r,
                                          "$" + std::to_string(i - 1),
                                          std::regex_constants::format_sed);
            ++i;
        }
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


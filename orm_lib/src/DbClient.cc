#include "DbClientImpl.h"
#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <string>
using namespace drogon::orm;
using namespace drogon;

DbClient::~DbClient() = default;

orm::internal::SqlBinder DbClient::operator<<(const std::string &sql)
{
    return orm::internal::SqlBinder(sql, *this, type_);
}

orm::internal::SqlBinder DbClient::operator<<(std::string &&sql)
{
    return orm::internal::SqlBinder(std::move(sql), *this, type_);
}

std::shared_ptr<DbClient> DbClient::newPgClient(const std::string &connInfo,
                                                size_t connNum,
                                                bool autoBatch)
{
#if USE_POSTGRESQL
    auto client = std::make_shared<DbClientImpl>(connInfo,
                                                 connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                                 ClientType::PostgreSQL,
                                                 autoBatch);
#else
                                                 ClientType::PostgreSQL);
#endif
    client->init();
    return client;
#else
    throw Failure(
        "PostgreSQL support is not compiled in. Build with "
        "BUILD_POSTGRESQL ON and install the libpq development files.");
#endif
}

std::shared_ptr<DbClient> DbClient::newMysqlClient(const std::string &connInfo,
                                                   size_t connNum)
{
#if USE_MYSQL
    auto client = std::make_shared<DbClientImpl>(connInfo,
                                                 connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                                 ClientType::Mysql,
                                                 false);
#else
                                                 ClientType::Mysql);
#endif
    client->init();
    return client;
#else
    throw Failure(
        "MySQL support is not compiled in. Build with BUILD_MYSQL ON and "
        "install the MariaDB/MySQL client development files.");
#endif
}

std::shared_ptr<DbClient> DbClient::newSqlite3Client(
    const std::string &connInfo,
    size_t connNum)
{
    return newSqlite3Client(connInfo, connNum, {});
}

std::shared_ptr<DbClient> DbClient::newSqlite3Client(
    const std::string &connInfo,
    size_t connNum,
    const std::vector<std::string> &initializationQueries)
{
#if USE_SQLITE3
    auto client = std::make_shared<DbClientImpl>(connInfo,
                                                 connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                                 ClientType::Sqlite3,
                                                 false,
                                                 initializationQueries);
#else
                                                 ClientType::Sqlite3,
                                                 initializationQueries);
#endif
    client->init();
    return client;
#else
    throw Failure(
        "SQLite3 support is not compiled in. Build with BUILD_SQLITE ON "
        "and install the sqlite3 development files.");
#endif
}

std::shared_ptr<DbClient> DbClient::newOracleClient(
    // connInfo/connNum are consumed under DROGON_USE_ODBC; CI builds
    // without ODBC, so the parameters must be marked maybe_unused.
    [[maybe_unused]] const std::string &connInfo,
    [[maybe_unused]] size_t connNum)
{
#if defined(DROGON_USE_ODBC)
    auto client = std::make_shared<DbClientImpl>(connInfo,
                                                 connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                                 ClientType::Oracle,
                                                 false);
#else
                                                 ClientType::Oracle);
#endif
    client->init();
    return client;
#else
    throw Failure(
        "Oracle ODBC support is not compiled in. Build with BUILD_ORACLE "
        "ON and install the unixODBC development files.");
#endif
}

std::shared_ptr<DbClient> DbClient::newMSSqlClient(
    [[maybe_unused]] const std::string &connInfo,
    [[maybe_unused]] size_t connNum)
{
#if defined(DROGON_USE_ODBC)
    auto client = std::make_shared<DbClientImpl>(connInfo,
                                                 connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                                 ClientType::Mssql,
                                                 false);
#else
                                                 ClientType::Mssql);
#endif
    client->init();
    return client;
#else
    throw Failure(
        "MSSQL ODBC support is not compiled in. Build with BUILD_MSSQL "
        "ON and install the unixODBC development files.");
#endif
}

#include "../../lib/src/DbClientManager.h"
#include "DbClientLockFree.h"
#include <drogon/orm/DbRouting.h>
#include <drogon/config.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <algorithm>

using namespace drogon::orm;
using namespace drogon;

// Backslash-escaped form understood by DbConnection::parseConnString, which
// parses the connection strings of the MySQL and SQLite3 drivers. Values are
// quoted only when needed; embedded ' and \ are backslash-escaped.
inline std::string escapeConnString(const std::string &str)
{
    bool beQuoted = str.empty() || (str.find(' ') != std::string::npos);

    std::string escaped;
    escaped.reserve(str.size());
    for (auto ch : str)
    {
        if (ch == '\'')
            escaped.push_back('\\');
        else if (ch == '\\')
            escaped.push_back('\\');
        escaped.push_back(ch);
    }

    if (beQuoted)
        return "'" + escaped + "'";
    return escaped;
}

// libpq does NOT interpret backslash escapes in connection strings; inside a
// quoted value a literal single quote is written by doubling it. Always
// quote so values containing spaces, quotes or backslashes survive intact.
inline std::string escapePgConnValue(const std::string &str)
{
    std::string escaped;
    escaped.reserve(str.size() + 2);
    escaped.push_back('\'');
    for (char ch : str)
    {
        if (ch == '\'')
            escaped.push_back('\'');
        escaped.push_back(ch);
    }
    escaped.push_back('\'');
    return escaped;
}

// Like escapePgConnValue but without the surrounding quotes: for values that
// are embedded inside an already-quoted libpq value (the `options` string).
inline std::string escapePgConnValueInner(const std::string &str)
{
    std::string escaped;
    escaped.reserve(str.size());
    for (char ch : str)
    {
        if (ch == '\'')
            escaped.push_back('\'');
        escaped.push_back(ch);
    }
    return escaped;
}

static void initFastDbClients(IOThreadStorage<orm::DbClientPtr> &storage,
                              const std::vector<ultrantor::EventLoop *> &ioLoops,
                              const std::string &connInfo,
                              ClientType dbType,
                              size_t connNum,
                              [[maybe_unused]] bool autoBatch,
                              double timeout,
                              double reconnectInterval,
                              size_t maxQueuedBytes)
{
    storage.init([&](orm::DbClientPtr &c, size_t idx) {
        assert(idx == ioLoops[idx]->index());
        LOG_TRACE << "create fast database client for the thread " << idx;
        c = std::shared_ptr<orm::DbClient>(
            new drogon::orm::DbClientLockFree(connInfo,
                                              ioLoops[idx],
                                              dbType,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                              connNum,
                                              autoBatch));
#else
                                              connNum));
#endif
        if (timeout > 0.0)
        {
            c->setTimeout(timeout);
        }
        c->setReconnectInterval(reconnectInterval);
        c->setMaxQueuedBytes(maxQueuedBytes);
    });
}

void DbClientManager::createDbClients(
    const std::vector<ultrantor::EventLoop *> &ioLoops)
{
    assert(dbClientsMap_.empty());
    assert(dbFastClientsMap_.empty());
    for (auto &dbInfo : dbInfos_)
    {
        if (std::holds_alternative<PostgresConfig>(dbInfo.config_))
        {
            auto &cfg = std::get<PostgresConfig>(dbInfo.config_);
            if (cfg.isFast)
            {
                dbFastClientsMap_[cfg.name] =
                    IOThreadStorage<orm::DbClientPtr>();
                initFastDbClients(dbFastClientsMap_[cfg.name],
                                  ioLoops,
                                  dbInfo.connectionInfo_,
                                  ClientType::PostgreSQL,
                                  cfg.connectionNumber,
                                  cfg.autoBatch,
                                  cfg.timeout,
                                  cfg.reconnectInterval,
                                  cfg.maxQueuedBytes);
            }
            else
            {
                dbClientsMap_[cfg.name] =
                    drogon::orm::DbClient::newPgClient(dbInfo.connectionInfo_,
                                                       cfg.connectionNumber,
                                                       cfg.autoBatch);
                if (cfg.timeout > 0.0)
                {
                    dbClientsMap_[cfg.name]->setTimeout(cfg.timeout);
                }
                dbClientsMap_[cfg.name]->setReconnectInterval(
                    cfg.reconnectInterval);
                dbClientsMap_[cfg.name]->setMaxQueuedBytes(
                    cfg.maxQueuedBytes);
                DbRouting::instance().registerPrimary(cfg.name,
                                                      dbClientsMap_[cfg.name]);
            }
        }
        else if (std::holds_alternative<MysqlConfig>(dbInfo.config_))
        {
            auto &cfg = std::get<MysqlConfig>(dbInfo.config_);

            if (cfg.isFast)
            {
                dbFastClientsMap_[cfg.name] =
                    IOThreadStorage<orm::DbClientPtr>();
                initFastDbClients(dbFastClientsMap_[cfg.name],
                                  ioLoops,
                                  dbInfo.connectionInfo_,
                                  ClientType::Mysql,
                                  cfg.connectionNumber,
                                  false,
                                  cfg.timeout,
                                  cfg.reconnectInterval,
                                  cfg.maxQueuedBytes);
            }
            else
            {
                dbClientsMap_[cfg.name] = drogon::orm::DbClient::newMysqlClient(
                    dbInfo.connectionInfo_, cfg.connectionNumber);
                if (cfg.timeout > 0.0)
                {
                    dbClientsMap_[cfg.name]->setTimeout(cfg.timeout);
                }
                dbClientsMap_[cfg.name]->setReconnectInterval(
                    cfg.reconnectInterval);
                dbClientsMap_[cfg.name]->setMaxQueuedBytes(
                    cfg.maxQueuedBytes);
                DbRouting::instance().registerPrimary(cfg.name,
                                                      dbClientsMap_[cfg.name]);
            }
        }
        else if (std::holds_alternative<Sqlite3Config>(dbInfo.config_))
        {
            auto &cfg = std::get<Sqlite3Config>(dbInfo.config_);
            dbClientsMap_[cfg.name] = drogon::orm::DbClient::newSqlite3Client(
                dbInfo.connectionInfo_,
                cfg.connectionNumber,
                cfg.initializationQueries);
            if (cfg.timeout > 0.0)
            {
                dbClientsMap_[cfg.name]->setTimeout(cfg.timeout);
            }
            dbClientsMap_[cfg.name]->setMaxQueuedBytes(cfg.maxQueuedBytes);
            DbRouting::instance().registerPrimary(cfg.name,
                                                  dbClientsMap_[cfg.name]);
        }
    }
}

[[maybe_unused]] static std::string buildConnStr(const std::string &host,
                                unsigned short port,
                                const std::string &databaseName,
                                const std::string &username,
                                const std::string &password,
                                const std::string &characterSet,
                                bool postgres)
{
    // PostgreSQL connection strings are parsed by libpq (quote + '' doubling,
    // no backslashes); MySQL strings are parsed by parseConnString (backslash
    // escapes). Each backend must get its own escaping.
    auto escape = [postgres](const std::string &value) {
        return postgres ? escapePgConnValue(value) : escapeConnString(value);
    };
    auto connStr =
        utils::formattedString("host=%s port=%u dbname=%s user=%s",
                               escape(host).c_str(),
                               port,
                               escape(databaseName).c_str(),
                               escape(username).c_str());
    if (!password.empty())
    {
        connStr += " password=";
        connStr += escape(password);
    }
    if (!characterSet.empty())
    {
        connStr += " client_encoding=";
        connStr += escape(characterSet);
    }
    return connStr;
}

void DbClientManager::addDbClient(const DbConfig &config)
{
    if (std::holds_alternative<PostgresConfig>(config))
    {
#if USE_POSTGRESQL
        auto &cfg = std::get<PostgresConfig>(config);
        auto connStr = buildConnStr(cfg.host,
                                    cfg.port,
                                    cfg.databaseName,
                                    cfg.username,
                                    cfg.password,
                                    cfg.characterSet,
                                    true);
        if (!cfg.connectOptions.empty())
        {
            // The whole options value is quoted once for libpq; embedded
            // single quotes are doubled (never backslash-escaped).
            std::string optionStr = " options='";
            for (auto const &[key, value] : cfg.connectOptions)
            {
                optionStr += " -c ";
                optionStr += escapePgConnValueInner(key);
                optionStr += "=";
                optionStr += escapePgConnValueInner(value);
            }
            optionStr += "'";
            connStr += optionStr;
        }
        dbInfos_.emplace_back(DbInfo{connStr, config});
#else
        std::cout << "The PostgreSQL is not supported in current drogon build, "
                     "please install the development library first."
                  << std::endl;
        exit(1);
#endif
    }
    else if (std::holds_alternative<MysqlConfig>(config))
    {
#if USE_MYSQL
        auto cfg = std::get<MysqlConfig>(config);
        auto connStr = buildConnStr(cfg.host,
                                    cfg.port,
                                    cfg.databaseName,
                                    cfg.username,
                                    cfg.password,
                                    cfg.characterSet,
                                    false);
        dbInfos_.emplace_back(DbInfo{connStr, config});
#else
        std::cout << "The Mysql is not supported in current drogon build, "
                     "please install the development library first."
                  << std::endl;
        exit(1);
#endif
    }
    else if (std::holds_alternative<Sqlite3Config>(config))
    {
#if USE_SQLITE3
        auto cfg = std::get<Sqlite3Config>(config);
        // parseConnString-compatible escaping so filenames with spaces or
        // quotes work.
        std::string connStr = "filename=" + escapeConnString(cfg.filename);
        dbInfos_.emplace_back(DbInfo{connStr, config});
#else
        std::cout << "The Sqlite3 is not supported in current drogon build, "
                     "please install the development library first."
                  << std::endl;
        exit(1);
#endif
    }
    else
    {
        assert(false && "Should not happen, unknown DbConfig alternatives");
    }
}

bool DbClientManager::areAllDbClientsAvailable() const noexcept
{
    for (auto const &pair : dbClientsMap_)
    {
        if (!(pair.second)->hasAvailableConnections())
            return false;
    }
    auto loop = ultrantor::EventLoop::getEventLoopOfCurrentThread();
    if (loop && loop->index() < app().getThreadNum())
    {
        for (auto const &pair : dbFastClientsMap_)
        {
            if (!(*(pair.second))->hasAvailableConnections())
                return false;
        }
    }
    return true;
}

DbClientManager::~DbClientManager()
{
    for (auto &pair : dbClientsMap_)
    {
        pair.second->closeAll();
        for (auto &replica :
             DbRouting::instance().drainReplicas(pair.first))
        {
            replica->closeAll();
        }
        DbRouting::instance().clear(pair.first);
    }
    for (auto &pair : dbFastClientsMap_)
    {
        pair.second.init([](DbClientPtr &clientPtr, size_t index) {
            std::promise<void> p;
            auto f = p.get_future();
            drogon::getIOThreadStorageLoop(index)->runInLoop(
                [&clientPtr, &p]() {
                    clientPtr->closeAll();
                    p.set_value();
                });
            f.get();
        });
    }
}

#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace drogon::orm
{
struct PostgresConfig
{
    std::string host;
    unsigned short port;
    std::string databaseName;
    std::string username;
    std::string password;
    size_t connectionNumber;
    std::string name;
    bool isFast;
    std::string characterSet;
    double timeout;
    bool autoBatch;
    std::unordered_map<std::string, std::string> connectOptions;
    double reconnectInterval{1.0};
    size_t maxQueuedBytes{128 * 1024 * 1024};
};

struct MysqlConfig
{
    std::string host;
    unsigned short port;
    std::string databaseName;
    std::string username;
    std::string password;
    size_t connectionNumber;
    std::string name;
    bool isFast;
    std::string characterSet;
    double timeout;
    double reconnectInterval{1.0};
    size_t maxQueuedBytes{128 * 1024 * 1024};
};

struct Sqlite3Config
{
    size_t connectionNumber;
    std::string filename;
    std::string name;
    double timeout;
    std::vector<std::string> initializationQueries;
    size_t maxQueuedBytes{128 * 1024 * 1024};
};

using DbConfig = std::variant<PostgresConfig, MysqlConfig, Sqlite3Config>;

}

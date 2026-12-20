#include "migrate.h"
#include "cmd.h"
#include <drogon/config.h>
#include <drogon/JsonValue.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <drogon/orm/Migrations.h>
#include <drogon/utils/Utilities.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace drogon_ctl;

namespace
{
[[noreturn]] void fail(const std::string &message)
{
    std::cerr << "migrate: " << message << std::endl;
    std::exit(1);
}

std::string describeDbError(const drogon::orm::DrogonDbException &e)
{
    const char *text = e.base().what();
    if (text != nullptr && *text != '\0')
    {
        return std::string{text};
    }
    return "database operation failed";
}
std::string escapeConnString(const std::string &str)
{
    std::string escaped;
    escaped.reserve(str.size() + 2);
    for (const auto ch : str)
    {
        if (ch == '\'')
        {
            escaped.push_back('\\');
        }
        else if (ch == '\\')
        {
            escaped.push_back('\\');
        }
        escaped.push_back(ch);
    }
    return "'" + escaped + "'";
}

long long constexpr kMigrateAdvisoryLockKey = 0x44524F474F4E4D47LL;
const char *const kMigrateMysqlLockName = "drogon_ctl_migrate";

bool acquireMigrationLock(drogon::orm::DbClient &client)
{
    switch (client.type())
    {
        case drogon::orm::ClientType::PostgreSQL:
        {
            // pg_try_advisory_lock fails fast when another migrate run holds
            // the lock; plain pg_advisory_lock would block indefinitely and
            // defeat the caller's lock-contention error path (which only
            // ever triggered on MySQL's non-blocking GET_LOCK before).
            const auto result = client.execSqlSync(
                drogon::utils::formattedString(
                    "SELECT pg_try_advisory_lock(%lld)",
                    kMigrateAdvisoryLockKey));
            return !result.empty() && !result[0][0].isNull() &&
                   result[0][0].as<int>() == 1;
        }
        case drogon::orm::ClientType::Mysql:
        {
            const auto result = client.execSqlSync(
                drogon::utils::formattedString("SELECT GET_LOCK('%s', 0)",
                                               kMigrateMysqlLockName));
            return !result.empty() && !result[0][0].isNull() &&
                   result[0][0].as<int>() == 1;
        }
        default:
            return true;
    }
}

void releaseMigrationLock(drogon::orm::DbClient &client) noexcept
{
    try
    {
        switch (client.type())
        {
            case drogon::orm::ClientType::PostgreSQL:
                client.execSqlSync(drogon::utils::formattedString(
                    "SELECT pg_advisory_unlock(%lld)",
                    kMigrateAdvisoryLockKey));
                break;
            case drogon::orm::ClientType::Mysql:
                client.execSqlSync(drogon::utils::formattedString(
                    "SELECT RELEASE_LOCK('%s')", kMigrateMysqlLockName));
                break;
            default:
                break;
        }
    }
    catch (...)
    {
    }
}

std::string toLowerCopy(std::string text)
{
    std::transform(text.begin(),
                   text.end(),
                   text.begin(),
                   [](unsigned char c) { return tolower(c); });
    return text;
}

std::string readWholeFile(const std::filesystem::path &path)
{
    std::ifstream in{path, std::ifstream::binary};
    if (!in)
    {
        fail("cannot open " + path.string());
    }
    return std::string{std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>()};
}
drogon::orm::DbClientPtr makeDbClient(const std::string &configPath,
                                      const std::string &dbName,
                                      bool dbNameExplicit)
{
    if (configPath.size() > 5 &&
        (configPath.compare(configPath.size() - 5, 5, ".yaml") == 0 ||
         configPath.compare(configPath.size() - 5, 5, ".yml") == 0))
    {
        fail("YAML configs are not supported by the migrate command; "
             "pass a JSON drogon config (e.g. config.json)");
    }
    const std::string content = readWholeFile(configPath);
    drogon::JsonValue root;
    std::string parseError;
    if (!drogon::JsonValue::tryParse(content, root, &parseError))
    {
        fail("cannot parse config " + configPath + ": " + parseError);
    }

    drogon::JsonValue entry;
    bool haveEntry = false;
    const auto dbClients = root["db_clients"];
    if (dbClients && dbClients.isArray() && dbClients.size() > 0)
    {
        drogon::JsonValue fallback;
        bool haveFallback = false;
        for (auto const &client : dbClients)
        {
            const std::string name =
                client.get("name", "default").asString();
            if (!haveFallback)
            {
                fallback = client;
                haveFallback = true;
            }
            if (name == dbName)
            {
                entry = client;
                haveEntry = true;
                break;
            }
        }
        if (!haveEntry)
        {
            if (dbNameExplicit)
            {
                fail("no db_clients entry named '" + dbName +
                     "' in " + configPath);
            }
            entry = fallback;
            haveEntry = haveFallback;
            for (auto const &client : dbClients)
            {
                if (client.get("name", "default").asString() == "default")
                {
                    entry = client;
                    break;
                }
            }
        }
    }
    else if (root.isMember("rdbms"))
    {
        entry = root;
        haveEntry = true;
    }
    if (!haveEntry)
    {
        fail("no db_clients entry found in " + configPath);
    }

    const std::string type =
        toLowerCopy(entry.get("rdbms", "postgresql").asString());
    const std::string host = entry.get("host", "127.0.0.1").asString();
    const unsigned short port = static_cast<unsigned short>(
        entry.get("port", type == "mysql" ? 3306 : 5432).asUInt());
    const std::string dbname = entry.get("dbname", "").asString();
    const std::string user = entry.get("user", "postgres").asString();
    std::string password = entry.get("passwd", "").asString();
    if (password.empty())
    {
        password = entry.get("password", "").asString();
    }
    std::string characterSet =
        entry.get("characterSet", "").asString();
    if (characterSet.empty())
    {
        characterSet = entry.get("client_encoding", "").asString();
    }
    const std::string filename = entry.get("filename", "").asString();
    const double timeout = entry.get("timeout", -1.0).asDouble();

    drogon::orm::DbClientPtr client;
    if (type == "postgresql")
    {
#if USE_POSTGRESQL
        if (dbname.empty())
        {
            fail("please configure dbname in " + configPath);
        }
        std::string connStr = drogon::utils::formattedString(
            "host=%s port=%u dbname=%s user=%s",
            escapeConnString(host).c_str(),
            static_cast<unsigned int>(port),
            escapeConnString(dbname).c_str(),
            escapeConnString(user).c_str());
        if (!password.empty())
        {
            connStr += " password=";
            connStr += escapeConnString(password);
        }
        if (!characterSet.empty())
        {
            connStr += " client_encoding=";
            connStr += escapeConnString(characterSet);
        }
        client = drogon::orm::DbClient::newPgClient(connStr, 1);
#else
        fail("drogon was built without PostgreSQL support");
#endif
    }
    else if (type == "mysql")
    {
#if USE_MYSQL
        if (dbname.empty())
        {
            fail("please configure dbname in " + configPath);
        }
        std::string connStr = drogon::utils::formattedString(
            "host=%s port=%u dbname=%s user=%s",
            escapeConnString(host).c_str(),
            static_cast<unsigned int>(port),
            escapeConnString(dbname).c_str(),
            escapeConnString(user).c_str());
        if (!password.empty())
        {
            connStr += " password=";
            connStr += escapeConnString(password);
        }
        client = drogon::orm::DbClient::newMysqlClient(connStr, 1);
#else
        fail("drogon was built without MySQL support");
#endif
    }
    else if (type == "sqlite3")
    {
#if USE_SQLITE3
        if (filename.empty())
        {
            fail("please configure filename in " + configPath);
        }
        client = drogon::orm::DbClient::newSqlite3Client(
            "filename=" + escapeConnString(filename), 1);
#else
        fail("drogon was built without SQLite3 support");
#endif
    }
    else
    {
        fail("unsupported rdbms '" + type + "' in " + configPath);
    }
    if (timeout > 0.0)
    {
        client->setTimeout(timeout);
    }
    return client;
}

struct MigrationFiles
{
    std::string version;
    std::string name;
    std::filesystem::path upPath;
    std::filesystem::path downPath;
    bool hasUp{false};
    bool hasDown{false};
};

std::string displayName(const std::string &version)
{
    const size_t underscore = version.find('_');
    if (underscore != std::string::npos && underscore + 1 < version.size())
    {
        return version.substr(underscore + 1);
    }
    return version;
}
std::map<std::string, MigrationFiles> discoverMigrations(
    const std::string &dir)
{
    std::map<std::string, MigrationFiles> found;
    std::error_code ec;
    const std::filesystem::directory_iterator it{
        std::filesystem::path{dir}, ec};
    if (ec)
    {
        fail("migration directory not found or unreadable: " + dir +
             " (" + ec.message() + ")");
    }
    for (const auto &entry : it)
    {
        if (!entry.is_regular_file())
        {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        std::string version;
        bool isUp = false;
        if (filename.size() > 7 &&
            filename.compare(filename.size() - 7, 7, ".up.sql") == 0)
        {
            version = filename.substr(0, filename.size() - 7);
            isUp = true;
        }
        else if (filename.size() > 9 &&
                 filename.compare(filename.size() - 9, 9, ".down.sql") == 0)
        {
            version = filename.substr(0, filename.size() - 9);
        }
        else
        {
            continue;
        }
        if (version.empty())
        {
            continue;
        }
        auto &files = found[version];
        files.version = version;
        files.name = displayName(version);
        if (isUp)
        {
            files.upPath = entry.path();
            files.hasUp = true;
        }
        else
        {
            files.downPath = entry.path();
            files.hasDown = true;
        }
    }
    return found;
}

drogon::orm::Migration toMigration(const MigrationFiles &files,
                                   bool readUp,
                                   bool readDown)
{
    drogon::orm::Migration migration;
    migration.version = files.version;
    migration.name = files.name;
    migration.upSql = readUp ? readWholeFile(files.upPath) : std::string{};
    migration.downSql =
        readDown ? readWholeFile(files.downPath) : std::string{};
    return migration;
}

long long parseCount(const std::string &text)
{
    try
    {
        size_t consumed = 0;
        const long long value = std::stoll(text, &consumed);
        if (consumed != text.size() || value < 1)
        {
            fail("--count must be a positive integer, got: " + text);
        }
        return value;
    }
    catch (const std::exception &)
    {
        fail("--count must be a positive integer, got: " + text);
    }
}
}

std::string migrate::detail()
{
    return "Use migrate command to run database migrations\n"
           "\n"
           "Usage: drogon_ctl migrate <up|down|status> --config <drogon.json>\n"
           "       [--dir <path>] [--count N] [--db-name <name>]\n"
           "\n"
           "  up       apply every pending migration in --dir (or the\n"
           "           first N with --count), oldest first\n"
           "  down     roll back the most recent applied migration(s)\n"
           "           (default 1, or N with --count), newest first;\n"
           "           all target files are checked before any rollback\n"
           "  status   list applied and pending migrations\n"
           "\n"
           "  --config   drogon JSON config whose db_clients entry (first\n"
           "             match for --db-name, else the \"default\" entry)\n"
           "             provides the connection; JSON only\n"
           "  --dir      migration directory (default: migrations)\n"
           "\n"
           "Migration files are <version>.up.sql / <version>.down.sql,\n"
           "as created by: drogon_ctl create-migration <name>\n"
           "Failures exit non-zero and stop at the first failing migration;\n"
           "already-applied migrations are left untouched.\n";
}

void migrate::handleCommand(std::vector<std::string> &parameters)
{
    std::string subcommand;
    std::string configPath;
    std::string dir = "migrations";
    std::string dbName = "default";
    bool dbNameExplicit = false;
    long long count = -1;

    const auto takeValue = [&parameters](
                               size_t &i, const std::string &flag) {
        if (i + 1 >= parameters.size())
        {
            fail(flag + " requires a value");
        }
        return parameters[++i];
    };

    for (size_t i = 0; i < parameters.size(); ++i)
    {
        const std::string &arg = parameters[i];
        if (arg == "--config")
        {
            configPath = takeValue(i, arg);
        }
        else if (arg.rfind("--config=", 0) == 0)
        {
            configPath = arg.substr(9);
        }
        else if (arg == "--dir")
        {
            dir = takeValue(i, arg);
        }
        else if (arg.rfind("--dir=", 0) == 0)
        {
            dir = arg.substr(6);
        }
        else if (arg == "--db-name")
        {
            dbName = takeValue(i, arg);
            dbNameExplicit = true;
        }
        else if (arg.rfind("--db-name=", 0) == 0)
        {
            dbName = arg.substr(10);
            dbNameExplicit = true;
        }
        else if (arg == "--count")
        {
            count = parseCount(takeValue(i, arg));
        }
        else if (arg.rfind("--count=", 0) == 0)
        {
            count = parseCount(arg.substr(8));
        }
        else if ((arg == "-h" || arg == "--help") && subcommand.empty())
        {
            std::cout << detail() << std::endl;
            return;
        }
        else if (!arg.empty() && arg[0] == '-')
        {
            fail("unknown option: " + arg);
        }
        else if (subcommand.empty())
        {
            subcommand = arg;
        }
        else
        {
            fail("unexpected extra argument: " + arg);
        }
    }

    if (subcommand != "up" && subcommand != "down" &&
        subcommand != "status")
    {
        fail("expected subcommand up, down or status\n" + detail());
    }
    if (configPath.empty())
    {
        fail("--config <drogon.json> is required\n" + detail());
    }

    const auto filesByVersion = discoverMigrations(dir);
    drogon::orm::DbClientPtr client;
    try
    {
        client = makeDbClient(configPath, dbName, dbNameExplicit);
    }
    catch (const drogon::orm::DrogonDbException &e)
    {
        fail(describeDbError(e));
    }
    catch (const std::exception &e)
    {
        fail(std::string{"config error: "} + e.what());
    }

    bool migrationLockHeld = false;
    if (subcommand == "up" || subcommand == "down")
    {
        try
        {
            migrationLockHeld = acquireMigrationLock(*client);
        }
        catch (const drogon::orm::DrogonDbException &e)
        {
            fail("failed to take the migration lock: " +
                 describeDbError(e));
        }
        catch (const std::exception &e)
        {
            fail(std::string{"migration lock error: "} + e.what());
        }
        if (!migrationLockHeld)
        {
            fail("another drogon_ctl migrate run holds the database "
                 "migration lock; try again later");
        }
    }

    drogon::orm::MigrationRunner runner{client};

    try
    {
        runner.ensureTable();
        const auto applied = runner.appliedVersions();
        const std::map<std::string, bool> appliedSet{
            [&applied] {
                std::map<std::string, bool> set;
                for (const auto &version : applied)
                {
                    set.emplace(version, true);
                }
                return set;
            }()};

        if (subcommand == "status")
        {
            std::cout << "Applied migrations:" << std::endl;
            for (const auto &version : applied)
            {
                std::cout << "  [applied] " << version;
                if (filesByVersion.find(version) == filesByVersion.end())
                {
                    std::cout << "  (no local file)";
                }
                std::cout << std::endl;
            }
            std::cout << "Local migration files:" << std::endl;
            for (const auto &[version, files] : filesByVersion)
            {
                const bool isApplied =
                    appliedSet.find(version) != appliedSet.end();
                std::cout << "  [" << (isApplied ? "applied" : "pending")
                          << "] " << version << " (" << files.name << ")"
                          << (files.hasUp ? "" : " [no up file]")
                          << (files.hasDown ? "" : " [no down file]")
                          << std::endl;
            }
            return;
        }

        if (subcommand == "up")
        {
            long long appliedCount = 0;
            for (const auto &[version, files] : filesByVersion)
            {
                if (appliedSet.find(version) != appliedSet.end())
                {
                    continue;
                }
                if (count >= 0 && appliedCount >= count)
                {
                    break;
                }
                if (!files.hasUp)
                {
                    std::cerr << "warning: skipping " << version
                              << ": no .up.sql file found" << std::endl;
                    continue;
                }
                const auto migration = toMigration(files, true, files.hasDown);
                if (!runner.applyUp(migration))
                {
                    fail("applying " + version +
                         " failed: " + runner.lastError());
                }
                std::cout << "Applied " << version << std::endl;
                ++appliedCount;
            }
            if (appliedCount == 0)
            {
                std::cout << "No pending migrations to apply." << std::endl;
            }
            if (migrationLockHeld)
            {
                releaseMigrationLock(*client);
            }
            return;
        }
        const long long wanted = count >= 0 ? count : 1;
        std::vector<std::string> targets;
        for (auto it = applied.rbegin();
             it != applied.rend() && static_cast<long long>(targets.size()) < wanted;
             ++it)
        {
            targets.push_back(*it);
        }
        if (targets.empty())
        {
            std::cout << "No applied migrations to roll back." << std::endl;
            return;
        }
        for (const auto &version : targets)
        {
            const auto found = filesByVersion.find(version);
            if (found == filesByVersion.end() || !found->second.hasDown)
            {
                fail("cannot roll back " + version +
                     ": no local .down.sql file");
            }
        }
        for (const auto &version : targets)
        {
            const auto &files = filesByVersion.at(version);
            const auto migration = toMigration(files, files.hasUp, true);
            if (!runner.applyDown(migration))
            {
                fail("rolling back " + version +
                     " failed: " + runner.lastError());
            }
            std::cout << "Rolled back " << version << std::endl;
        }
        if (migrationLockHeld)
        {
            releaseMigrationLock(*client);
        }
    }
    catch (const drogon::orm::DrogonDbException &e)
    {
        fail(describeDbError(e));
    }
    catch (const std::exception &e)
    {
        fail(e.what());
    }
}
template class drogon::DrObject<drogon_ctl::migrate>;

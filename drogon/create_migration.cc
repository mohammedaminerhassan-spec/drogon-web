#include "create_migration.h"
#include "cmd.h"
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace drogon_ctl;

namespace
{
std::string sanitizeName(const std::string &name)
{
    std::string cleaned;
    cleaned.reserve(name.size());
    for (const unsigned char ch : name)
    {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '_')
        {
            cleaned.push_back(static_cast<char>(ch));
        }
        else
        {
            cleaned.push_back('_');
        }
    }
    return cleaned;
}
std::string utcTimestamp()
{
    const std::time_t now = std::time(nullptr);
    std::tm tmv{};
#if defined(_WIN32)
    gmtime_s(&tmv, &now);
#else
    gmtime_r(&now, &tmv);
#endif
    char buf[32] = {};
    if (std::strftime(buf, sizeof(buf), "%Y%m%d%H%M%S", &tmv) == 0)
    {
        return "00000000000000";
    }
    return std::string{buf};
}

[[noreturn]] void failWithUsage(const std::string &message)
{
    std::cerr << "create-migration: " << message << std::endl;
    std::cerr << "usage: drogon_ctl create-migration <name> "
                 "[--dir <path>]"
              << std::endl;
    std::exit(1);
}

void writeFileOrExit(const std::filesystem::path &path,
                     const std::string &content)
{
    std::ofstream out{path, std::ofstream::out | std::ofstream::trunc};
    if (!out)
    {
        std::cerr << "create-migration: cannot create " << path << std::endl;
        std::exit(1);
    }
    out << content;
    out.flush();
    if (!out)
    {
        std::cerr << "create-migration: failed writing " << path << std::endl;
        std::exit(1);
    }
}
}

std::string create_migration::detail()
{
    return "Use create-migration command to scaffold a database migration\n"
           "\n"
           "Usage: drogon_ctl create-migration <name> [--dir <path>]\n"
           "\n"
           "Creates <dir>/<yyyymmddhhmmss>_<name>.up.sql and the matching\n"
           ".down.sql file (default dir: migrations, created if missing).\n"
           "The timestamp_name prefix becomes the migration version.\n"
           "Existing files are never overwritten.\n"
           "\n"
           "example: drogon_ctl create-migration add_users_table\n";
}

void create_migration::handleCommand(std::vector<std::string> &parameters)
{
    std::string dir = "migrations";
    std::string name;
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        const std::string &arg = parameters[i];
        if (arg == "--dir")
        {
            if (i + 1 >= parameters.size())
            {
                failWithUsage("--dir requires a path");
            }
            dir = parameters[++i];
        }
        else if (arg.rfind("--dir=", 0) == 0)
        {
            dir = arg.substr(6);
            if (dir.empty())
            {
                failWithUsage("--dir requires a path");
            }
        }
        else if (!arg.empty() && arg[0] == '-')
        {
            failWithUsage("unknown option: " + arg);
        }
        else if (name.empty())
        {
            name = arg;
        }
        else
        {
            failWithUsage("unexpected extra argument: " + arg);
        }
    }
    if (name.empty())
    {
        failWithUsage("missing migration name");
    }
    const std::string cleaned = sanitizeName(name);
    if (cleaned.empty())
    {
        failWithUsage("migration name is empty after sanitizing");
    }

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
    {
        std::cerr << "create-migration: cannot create directory " << dir
                  << ": " << ec.message() << std::endl;
        std::exit(1);
    }

    const std::string version = utcTimestamp() + "_" + cleaned;
    const auto upPath =
        std::filesystem::path{dir} / (version + ".up.sql");
    const auto downPath =
        std::filesystem::path{dir} / (version + ".down.sql");
    if (std::filesystem::exists(upPath) || std::filesystem::exists(downPath))
    {
        std::cerr << "create-migration: migration files for version "
                  << version << " already exist, refusing to overwrite"
                  << std::endl;
        std::exit(1);
    }
    const std::string upContent =
        "-- Migration: " + version + "\n"
        "-- Name: " + name + "\n"
        "-- Up migration for drogon::orm::MigrationRunner.\n"
        "-- Statements are split on ';' outside strings/comments.\n"
        "\n"
        "-- Write your up statements here, for example:\n"
        "-- CREATE TABLE example (id INTEGER PRIMARY KEY);\n";
    const std::string downContent =
        "-- Migration: " + version + "\n"
        "-- Name: " + name + "\n"
        "-- Down migration: undo exactly what the up migration did.\n"
        "\n"
        "-- Write your down statements here, for example:\n"
        "-- DROP TABLE example;\n";
    writeFileOrExit(upPath, upContent);
    writeFileOrExit(downPath, downContent);
    std::cout << "Created migration " << version << std::endl;
    std::cout << "  " << upPath << std::endl;
    std::cout << "  " << downPath << std::endl;
}
template class drogon::DrObject<drogon_ctl::create_migration>;

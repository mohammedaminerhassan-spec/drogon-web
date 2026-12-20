#include "install_plugin.h"

#include <drogon/JsonValue.h>
#include <drogon/utils/Utilities.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace drogon_ctl;

namespace
{
std::string readWholeFile(const std::filesystem::path &path, bool &ok)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        ok = false;
        return {};
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    ok = static_cast<bool>(in.good()) || in.eof();
    return buffer.str();
}

std::string manifestField(const JsonValue &root, const char *key)
{
    if (root.isObject() && root.isMember(key) && root[key].isString())
        return root[key].asString();
    return {};
}

bool isSafeRelativeName(const std::string &name)
{
    if (name.empty())
        return false;
    if (name.front() == '/' || name.front() == '\\')
        return false;
    if (name.find("..") != std::string::npos)
        return false;
    if (name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos)
        return false;
    return true;
}
}

void install_plugin::handleCommand(std::vector<std::string> &parameters)
{
    namespace fs = std::filesystem;
    std::string packageDir;
    std::string prefix;
    bool force = false;
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        const std::string &arg = parameters[i];
        if (arg == "--force")
            force = true;
        else if (arg == "--prefix" && i + 1 < parameters.size())
            prefix = parameters[++i];
        else if (!arg.empty() && arg[0] != '-' && packageDir.empty())
            packageDir = arg;
        else if (!arg.empty() && arg[0] != '-' && prefix.empty())
            prefix = arg;
        else
        {
            std::cout << "error: unrecognized argument '" << arg << "'"
                      << std::endl;
            std::cout << detail() << std::endl;
            return;
        }
    }
    if (packageDir.empty() || prefix.empty())
    {
        std::cout << detail() << std::endl;
        return;
    }

    const fs::path source(packageDir);
    std::error_code ec;
    if (!fs::is_directory(source, ec))
    {
        std::cout << "error: '" << packageDir << "' is not a directory"
                  << std::endl;
        return;
    }
    bool manifestOk = false;
    const std::string manifestText =
        readWholeFile(source / "plugin.json", manifestOk);
    if (!manifestOk)
    {
        std::cout << "error: '" << (source / "plugin.json").string()
                  << "' is missing or unreadable. Run package-plugin first."
                  << std::endl;
        return;
    }
    JsonValue manifest;
    std::string parseError;
    if (!JsonValue::tryParse(manifestText, manifest, &parseError) ||
        !manifest.isObject())
    {
        std::cout << "error: plugin.json is not a JSON object: " << parseError
                  << std::endl;
        return;
    }
    const std::string name = manifestField(manifest, "name");
    const std::string entry = manifestField(manifest, "entry");
    const std::string header = manifestField(manifest, "header");
    if (name.empty() || entry.empty() || header.empty())
    {
        std::cout << "error: plugin.json must carry name, entry, and header"
                  << std::endl;
        return;
    }
    if (!isSafeRelativeName(name) || !isSafeRelativeName(entry) ||
        !isSafeRelativeName(header))
    {
        std::cout << "error: plugin.json name, entry, and header must be "
                     "plain file names without path separators"
                  << std::endl;
        return;
    }
    const fs::path sumsPath = source / "SHA256SUMS";
    const bool sumsPresent = fs::exists(sumsPath, ec);
    std::set<std::string> verifiedPaths;
    if (sumsPresent)
    {
        bool sumsOk = false;
        const std::string sumsText = readWholeFile(sumsPath, sumsOk);
        if (!sumsOk)
        {
            std::cout << "error: cannot read '" << sumsPath.string() << "'"
                      << std::endl;
            return;
        }
        std::istringstream lines(sumsText);
        std::string line;
        while (std::getline(lines, line))
        {
            if (line.empty())
                continue;
            std::istringstream entryStream(line);
            std::string expected;
            std::string relative;
            entryStream >> expected >> relative;
            if (expected.empty() || relative.empty())
            {
                std::cout << "error: malformed SHA256SUMS line: " << line
                          << std::endl;
                return;
            }
            const fs::path relPath(relative);
            if (relPath.is_absolute() || relPath.has_root_name() ||
                relPath.has_root_directory() ||
                relative.find("..") != std::string::npos ||
                relative.find('\\') != std::string::npos)
            {
                std::cout << "error: unsafe path '" << relative
                          << "' in SHA256SUMS. Refusing to install."
                          << std::endl;
                return;
            }
            bool fileOk = false;
            const std::string bytes =
                readWholeFile(source / relPath, fileOk);
            if (!fileOk)
            {
                std::cout << "error: packaged file '" << relative
                          << "' is missing" << std::endl;
                return;
            }
            if (drogon::utils::getSha256(bytes) != expected)
            {
                std::cout << "error: checksum mismatch for '" << relative
                          << "'. Refusing to install." << std::endl;
                return;
            }
            verifiedPaths.insert(relative);
        }
    }

    const fs::path destRoot = fs::path(prefix) / "lib" / "drogon" /
                              "plugins" / name;
    if (fs::exists(destRoot / "lib" / entry, ec) && !force)
    {
        std::cout << "error: plugin '" << name << "' is already installed at '"
                  << destRoot.string() << "'. Pass --force to replace it."
                  << std::endl;
        return;
    }
    fs::create_directories(destRoot / "lib", ec);
    if (ec)
    {
        std::cout << "error: cannot create '" << (destRoot / "lib").string()
                  << "'" << std::endl;
        return;
    }
    fs::create_directories(destRoot / "include", ec);
    if (ec)
    {
        std::cout << "error: cannot create '"
                  << (destRoot / "include").string() << "'" << std::endl;
        return;
    }

    struct CopyItem
    {
        std::string from;
        std::string to;
    };
    const std::vector<CopyItem> items = {
        {"plugin.json", "plugin.json"},
        {"lib/" + entry, "lib/" + entry},
        {"include/" + header, "include/" + header},
    };
    if (sumsPresent)
    {
        // Every file that gets installed must have been covered (and
        // verified) by SHA256SUMS; a stale or partial manifest must not
        // smuggle in unverified binaries.
        for (const auto &item : items)
        {
            if (verifiedPaths.find(item.from) == verifiedPaths.end())
            {
                std::cout << "error: '" << item.from
                          << "' is not listed in SHA256SUMS; refusing to "
                             "install an unverified package"
                          << std::endl;
                return;
            }
        }
    }
    for (const auto &item : items)
    {
        const fs::path from = source / item.from;
        const fs::path to = destRoot / item.to;
        fs::copy_file(from, to,
                      fs::copy_options::overwrite_existing, ec);
        if (ec)
        {
            std::cout << "error: cannot copy '" << from.string() << "' to '"
                      << to.string() << "'" << std::endl;
            return;
        }
    }
    if (fs::exists(sumsPath, ec))
        fs::copy_file(sumsPath, destRoot / "SHA256SUMS",
                      fs::copy_options::overwrite_existing, ec);

    std::cout << "installed plugin '" << name
              << "' from version "
              << manifestField(manifest, "version") << " into '"
              << destRoot.string() << "'" << std::endl;
}

std::string install_plugin::detail()
{
    return "usage: drogon_ctl install-plugin <distDir> [<prefix>] "
           "[--prefix <prefix>] [--force]\n"
           "  When SHA256SUMS is present, verifies it and requires every "
           "installed file to be listed in it; then copies the package "
           "into <prefix>/lib/drogon/plugins/<name>/.\n"
           "  Refuses to replace an installed plugin without --force.";
}

template class drogon::DrObject<drogon_ctl::install_plugin>;

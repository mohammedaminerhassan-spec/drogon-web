#include "package_plugin.h"

#include <drogon/JsonValue.h>
#include <drogon/utils/Utilities.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>
#include <vector>

using namespace drogon_ctl;

namespace
{
constexpr const char *kManifestTemplate = R"JSON({
  "name": "example_plugin",
  "version": "0.1.0",
  "entry": "libexample_plugin.so",
  "header": "example_plugin.h",
  "description": "Replace this text with a short plugin summary."
}
)JSON";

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

bool writeWholeFile(const std::filesystem::path &path,
                    const std::string &content)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out << content;
    return static_cast<bool>(out);
}

bool copyWholeFile(const std::filesystem::path &from,
                   const std::filesystem::path &to)
{
    std::error_code ec;
    std::filesystem::copy_file(from, to,
                               std::filesystem::copy_options::overwrite_existing,
                               ec);
    return !ec;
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

struct PackageFile
{
    std::string relativePath;
    std::filesystem::path source;
};

}

void package_plugin::handleCommand(std::vector<std::string> &parameters)
{
    namespace fs = std::filesystem;
    std::string dirArg;
    bool force = false;
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        const std::string &arg = parameters[i];
        if (arg == "--force")
            force = true;
        else if (!arg.empty() && arg[0] != '-' && dirArg.empty())
            dirArg = arg;
        else
        {
            std::cout << "error: unrecognized argument '" << arg << "'"
                      << std::endl;
            std::cout << detail() << std::endl;
            return;
        }
    }
    if (dirArg.empty())
    {
        std::cout << detail() << std::endl;
        return;
    }

    const fs::path dir(dirArg);
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
    {
        std::cout << "error: '" << dirArg << "' is not a directory"
                  << std::endl;
        return;
    }

    const fs::path manifestPath = dir / "plugin.json";
    if (!fs::exists(manifestPath, ec))
    {
        if (writeWholeFile(manifestPath, kManifestTemplate))
        {
            std::cout << "wrote manifest template to '" << manifestPath
                      << "'. Fill in name, version, entry, and header, "
                         "then package again."
                      << std::endl;
        }
        else
        {
            std::cout << "error: no plugin.json in '" << dirArg
                      << "' and the template could not be written"
                      << std::endl;
        }
        return;
    }

    bool readOk = false;
    const std::string manifestText = readWholeFile(manifestPath, readOk);
    if (!readOk)
    {
        std::cout << "error: cannot read '" << manifestPath.string() << "'"
                  << std::endl;
        return;
    }
    JsonValue manifest;
    std::string parseError;
    if (!JsonValue::tryParse(manifestText, manifest, &parseError) ||
        !manifest.isObject())
    {
        std::cout << "error: plugin.json is not a JSON object: "
                  << parseError << std::endl;
        return;
    }

    const std::string name = manifestField(manifest, "name");
    const std::string version = manifestField(manifest, "version");
    const std::string entry = manifestField(manifest, "entry");
    const std::string header = manifestField(manifest, "header");
    bool valid = true;
    auto requireField = [&valid](const std::string &value, const char *key) {
        if (value.empty())
        {
            std::cout << "error: plugin.json field '" << key
                      << "' is missing or not a string" << std::endl;
            valid = false;
        }
    };
    requireField(name, "name");
    requireField(version, "version");
    requireField(entry, "entry");
    requireField(header, "header");
    if (!valid)
        return;
    if (!isSafeRelativeName(entry))
    {
        std::cout << "error: plugin.json 'entry' must be a plain file "
                     "name inside the plugin directory"
                  << std::endl;
        return;
    }
    if (!isSafeRelativeName(header))
    {
        std::cout << "error: plugin.json 'header' must be a plain file "
                     "name inside the plugin directory"
                  << std::endl;
        return;
    }
    const fs::path entryPath = dir / entry;
    const fs::path headerPath = dir / header;
    if (!fs::is_regular_file(entryPath, ec))
    {
        std::cout << "error: entry file '" << entryPath.string()
                  << "' does not exist" << std::endl;
        return;
    }
    if (!fs::is_regular_file(headerPath, ec))
    {
        std::cout << "error: header file '" << headerPath.string()
                  << "' does not exist" << std::endl;
        return;
    }

    const fs::path distDir = dir / "dist";
    if (fs::exists(distDir / "SHA256SUMS", ec) && !force)
    {
        std::cout << "error: a package already exists in '"
                  << distDir.string()
                  << "'. Pass --force to rebuild it." << std::endl;
        return;
    }
    fs::create_directories(distDir / "lib", ec);
    if (ec)
    {
        std::cout << "error: cannot create '" << (distDir / "lib").string()
                  << "'" << std::endl;
        return;
    }
    fs::create_directories(distDir / "include", ec);
    if (ec)
    {
        std::cout << "error: cannot create '"
                  << (distDir / "include").string() << "'" << std::endl;
        return;
    }

    std::vector<PackageFile> files = {
        {"plugin.json", manifestPath},
        {"lib/" + entry, entryPath},
        {"include/" + header, headerPath},
    };

    for (const auto &file : files)
    {
        const fs::path target = distDir / file.relativePath;
        if (!copyWholeFile(file.source, target))
        {
            std::cout << "error: cannot copy '" << file.source.string()
                      << "' to '" << target.string() << "'" << std::endl;
            return;
        }
    }

    std::sort(files.begin(), files.end(),
              [](const PackageFile &a, const PackageFile &b) {
                  return a.relativePath < b.relativePath;
              });
    std::ostringstream sums;
    for (const auto &file : files)
    {
        bool ok = false;
        const std::string bytes =
            readWholeFile(distDir / file.relativePath, ok);
        if (!ok)
        {
            std::cout << "error: cannot read packaged file '"
                      << file.relativePath << "'" << std::endl;
            return;
        }
        sums << drogon::utils::getSha256(bytes) << "  "
             << file.relativePath << "\n";
    }
    if (!writeWholeFile(distDir / "SHA256SUMS", sums.str()))
    {
        std::cout << "error: cannot write '" << (distDir / "SHA256SUMS").string()
                  << "'" << std::endl;
        return;
    }

    std::cout << "packaged plugin '" << name << "' version '" << version
              << "' into '" << distDir.string() << "'" << std::endl;
}

std::string package_plugin::detail()
{
    return "usage: drogon_ctl package-plugin <dir> [--force]\n"
           "  Validates plugin.json (name, version, entry, header), then "
           "writes <dir>/dist with lib/, include/, and SHA256SUMS.\n"
           "  Without plugin.json, a manifest template is written.\n"
           "  Refuses to rebuild an existing package without --force.";
}

template class drogon::DrObject<drogon_ctl::package_plugin>;

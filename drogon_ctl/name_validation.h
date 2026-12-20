#pragma once


#include <cstdlib>
#include <iostream>
#include <string>

namespace drogon_ctl
{
namespace name_validation
{
inline bool isPlainIdentifier(const std::string &name)
{
    if (name.empty())
    {
        return false;
    }
    const char first = name[0];
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
          first == '_'))
    {
        return false;
    }
    for (size_t i = 1; i < name.size(); ++i)
    {
        const char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
        {
            return false;
        }
    }
    return true;
}

inline bool isValidQualifiedName(const std::string &name)
{
    if (name.empty())
    {
        return false;
    }
    size_t start = 0;
    while (true)
    {
        const size_t sep = name.find("::", start);
        const size_t end = (sep == std::string::npos) ? name.size() : sep;
        if (end == start ||
            !isPlainIdentifier(name.substr(start, end - start)))
        {
            return false;
        }
        if (sep == std::string::npos)
        {
            return true;
        }
        start = sep + 2;
    }
}

inline void requireValidQualifiedName(const std::string &command,
                                      const std::string &name)
{
    if (!isValidQualifiedName(name))
    {
        std::cerr << command << ": invalid name '" << name << "'; "
                  << "expected a C++ identifier, optionally '::'-qualified "
                     "(e.g. 'MyClass' or 'ns::MyClass')" << std::endl;
        std::exit(1);
    }
}

// Path-safe variant for values that become directories or file-name pieces
// (project names, view stems) rather than C++ identifiers: hyphens and dots
// stay allowed, but separators, '..', and control characters are rejected so
// generated output cannot be redirected outside the intended directory.
inline bool isPathSafeName(const std::string &name)
{
    if (name.empty() || name.find("..") != std::string::npos)
    {
        return false;
    }
    for (const char c : name)
    {
        if (c == '/' || c == '\\' || static_cast<unsigned char>(c) < 32)
        {
            return false;
        }
    }
    return true;
}

inline void requirePathSafeName(const std::string &command,
                                const std::string &name)
{
    if (!isPathSafeName(name))
    {
        std::cerr << command << ": invalid name '" << name << "'; must be "
                  << "non-empty and must not contain path separators, '..', "
                  << "or control characters" << std::endl;
        std::exit(1);
    }
}
}
}
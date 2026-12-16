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
        std::cerr << command << ": invalid class name '" << name << "'; "
                  << "expected a C++ identifier, optionally '::'-qualified "
                     "(e.g. 'MyClass' or 'ns::MyClass')" << std::endl;
        std::exit(1);
    }
}
}
}
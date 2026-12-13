#pragma once
#include <drogon/JsonValue.h>
#include <vector>
#include <string>
#include <memory>
#include <fstream>

namespace drogon
{
class ConfigAdapter
{
  public:
    virtual ~ConfigAdapter() = default;
    virtual JsonValue getJson(const std::string &content) const
        noexcept(false) = 0;
    virtual std::vector<std::string> getExtensions() const = 0;
};

using ConfigAdapterPtr = std::shared_ptr<ConfigAdapter>;

}

#pragma once

#include <drogon/JsonValue.h>
#include <string>
#include <trantor/utils/NonCopyable.h>

namespace drogon
{
class ConfigLoader : public trantor::NonCopyable
{
  public:
    explicit ConfigLoader(const std::string &configFile) noexcept(false);
    explicit ConfigLoader(const JsonValue &data);
    explicit ConfigLoader(JsonValue &&data);
    ~ConfigLoader();

    const JsonValue &jsonValue() const
    {
        return configJsonRoot_;
    }

    void load() noexcept(false);

  private:
    std::string configFile_;
    JsonValue configJsonRoot_;
};
}

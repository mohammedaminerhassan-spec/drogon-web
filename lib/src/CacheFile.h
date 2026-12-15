#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <string>
#include <string_view>
#include <stdio.h>

namespace drogon
{
class CacheFile : public ultrantor::NonCopyable
{
  public:
    explicit CacheFile(const std::string &path, bool autoDelete = true);
    ~CacheFile();

    bool append(const std::string &data)
    {
        return append(data.data(), data.length());
    }

    bool append(const char *data, size_t length);

    bool isValid() const
    {
        return file_ != nullptr;
    }
    bool hasReadError() const
    {
        return dataFailed_;
    }

    std::string_view getStringView()
    {
        if (data())
            return std::string_view(data_, dataLength_);
        return std::string_view();
    }

  private:
    char *data();
    size_t length();
    FILE *file_{nullptr};
    bool autoDelete_{true};
    std::string path_;
    char *data_{nullptr};
    size_t dataLength_{0};
    bool dataFailed_{false};
};
}

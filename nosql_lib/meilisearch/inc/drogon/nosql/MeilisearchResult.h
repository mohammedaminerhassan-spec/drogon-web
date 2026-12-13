#pragma once

#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace nosql
{
class MeilisearchClientImpl;
class DROGON_EXPORT MeilisearchResult
{
  public:
    MeilisearchResult() = default;
    explicit MeilisearchResult(JsonValue body)
        : body_(std::move(body)), ok_(true)
    {
    }

    bool ok() const noexcept
    {
        return ok_;
    }
    explicit operator bool() const noexcept
    {
        return ok_;
    }
    const JsonValue &body() const noexcept
    {
        return body_;
    }
    JsonValue &body() noexcept
    {
        return body_;
    }
    int httpStatusCode() const noexcept
    {
        return httpStatus_;
    }

    friend class MeilisearchClientImpl;
    void setOk(bool ok) noexcept
    {
        ok_ = ok;
    }
    void setBody(JsonValue body)
    {
        body_ = std::move(body);
    }
    void setHttpStatusCode(int status) noexcept
    {
        httpStatus_ = status;
    }

  private:
    JsonValue body_;
    int httpStatus_{0};
    bool ok_{false};
};

using MeilisearchResultCallback =
    std::function<void(const MeilisearchResult &)>;
}
}

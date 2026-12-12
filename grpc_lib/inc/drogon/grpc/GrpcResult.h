#pragma once

#include <drogon/exports.h>
#include <drogon/grpc/GrpcException.h>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace grpc
{
class GrpcClientImpl;
class DROGON_EXPORT GrpcResult
{
  public:
    GrpcResult() = default;
    static GrpcResult fromStatusCode(int rawStatusCode, std::string message)
    {
        GrpcResult result;
        result.rawStatusCode_ = rawStatusCode;
        result.message_ = std::move(message);
        return result;
    }

    bool ok() const noexcept
    {
        return rawStatusCode_ == 0;
    }
    explicit operator bool() const noexcept
    {
        return ok();
    }
    int rawStatusCode() const noexcept
    {
        return rawStatusCode_;
    }
    GrpcErrorCode code() const noexcept
    {
        return grpcErrorCodeFromRawStatusCode(rawStatusCode_);
    }
    const char *codeName() const noexcept
    {
        return grpcErrorCodeName(code());
    }
    const std::string &message() const noexcept
    {
        return message_;
    }
    bool isRetryable() const noexcept
    {
        return grpcErrorIsRetryable(code());
    }
    bool isServerError() const noexcept
    {
        return grpcErrorIsServerError(code());
    }

  private:
    friend class GrpcClientImpl;
    int rawStatusCode_{0};
    std::string message_;
};

inline GrpcResult GrpcException::result() const
{
    return GrpcResult::fromStatusCode(rawStatusCode_ >= 0 ? rawStatusCode_ : 2,
                                     message_);
}

using GrpcResultCallback = std::function<void(const GrpcResult &)>;
}
}

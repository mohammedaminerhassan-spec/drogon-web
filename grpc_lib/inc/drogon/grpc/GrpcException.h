#pragma once

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace drogon
{
namespace grpc
{
class GrpcResult;
enum class GrpcErrorCode
{
    kOk = 0,
    kCancelled,
    kUnknown,
    kInvalidArgument,
    kDeadlineExceeded,
    kNotFound,
    kAlreadyExists,
    kPermissionDenied,
    kResourceExhausted,
    kFailedPrecondition,
    kAborted,
    kOutOfRange,
    kUnimplemented,
    kInternal,
    kUnavailable,
    kDataLoss,
    kUnauthenticated,
    kConnection,
    kSerialization,
    kInvalidTarget,
    kFeatureNotSupported,
    kInternalError
};
inline GrpcErrorCode grpcErrorCodeFromRawStatusCode(int rawStatusCode) noexcept
{
    switch (rawStatusCode)
    {
        case 0:
            return GrpcErrorCode::kOk;
        case 1:
            return GrpcErrorCode::kCancelled;
        case 2:
            return GrpcErrorCode::kUnknown;
        case 3:
            return GrpcErrorCode::kInvalidArgument;
        case 4:
            return GrpcErrorCode::kDeadlineExceeded;
        case 5:
            return GrpcErrorCode::kNotFound;
        case 6:
            return GrpcErrorCode::kAlreadyExists;
        case 7:
            return GrpcErrorCode::kPermissionDenied;
        case 8:
            return GrpcErrorCode::kResourceExhausted;
        case 9:
            return GrpcErrorCode::kFailedPrecondition;
        case 10:
            return GrpcErrorCode::kAborted;
        case 11:
            return GrpcErrorCode::kOutOfRange;
        case 12:
            return GrpcErrorCode::kUnimplemented;
        case 13:
            return GrpcErrorCode::kInternal;
        case 14:
            return GrpcErrorCode::kUnavailable;
        case 15:
            return GrpcErrorCode::kDataLoss;
        case 16:
            return GrpcErrorCode::kUnauthenticated;
        default:
            return GrpcErrorCode::kUnknown;
    }
}
inline const char *grpcErrorCodeName(GrpcErrorCode code) noexcept
{
    switch (code)
    {
        case GrpcErrorCode::kOk:
            return "OK";
        case GrpcErrorCode::kCancelled:
            return "CANCELLED";
        case GrpcErrorCode::kUnknown:
            return "UNKNOWN";
        case GrpcErrorCode::kInvalidArgument:
            return "INVALID_ARGUMENT";
        case GrpcErrorCode::kDeadlineExceeded:
            return "DEADLINE_EXCEEDED";
        case GrpcErrorCode::kNotFound:
            return "NOT_FOUND";
        case GrpcErrorCode::kAlreadyExists:
            return "ALREADY_EXISTS";
        case GrpcErrorCode::kPermissionDenied:
            return "PERMISSION_DENIED";
        case GrpcErrorCode::kResourceExhausted:
            return "RESOURCE_EXHAUSTED";
        case GrpcErrorCode::kFailedPrecondition:
            return "FAILED_PRECONDITION";
        case GrpcErrorCode::kAborted:
            return "ABORTED";
        case GrpcErrorCode::kOutOfRange:
            return "OUT_OF_RANGE";
        case GrpcErrorCode::kUnimplemented:
            return "UNIMPLEMENTED";
        case GrpcErrorCode::kInternal:
            return "INTERNAL";
        case GrpcErrorCode::kUnavailable:
            return "UNAVAILABLE";
        case GrpcErrorCode::kDataLoss:
            return "DATA_LOSS";
        case GrpcErrorCode::kUnauthenticated:
            return "UNAUTHENTICATED";
        case GrpcErrorCode::kConnection:
            return "LOCAL_CONNECTION";
        case GrpcErrorCode::kSerialization:
            return "LOCAL_SERIALIZATION";
        case GrpcErrorCode::kInvalidTarget:
            return "LOCAL_INVALID_TARGET";
        case GrpcErrorCode::kFeatureNotSupported:
            return "LOCAL_FEATURE_NOT_SUPPORTED";
        case GrpcErrorCode::kInternalError:
            return "LOCAL_INTERNAL_ERROR";
    }
    return "UNKNOWN";
}
inline bool grpcErrorIsRetryable(GrpcErrorCode code) noexcept
{
    switch (code)
    {
        case GrpcErrorCode::kCancelled:
        case GrpcErrorCode::kUnknown:
        case GrpcErrorCode::kDeadlineExceeded:
        case GrpcErrorCode::kInternal:
        case GrpcErrorCode::kUnavailable:
        case GrpcErrorCode::kConnection:
            return true;
        default:
            return false;
    }
}
inline bool grpcErrorIsServerError(GrpcErrorCode code) noexcept
{
    switch (code)
    {
        case GrpcErrorCode::kUnknown:
        case GrpcErrorCode::kUnimplemented:
        case GrpcErrorCode::kInternal:
        case GrpcErrorCode::kUnavailable:
        case GrpcErrorCode::kDataLoss:
            return true;
        default:
            return false;
    }
}
class GrpcException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }

    GrpcErrorCode code() const noexcept
    {
        return code_;
    }
    int rawStatusCode() const noexcept
    {
        return rawStatusCode_;
    }
    const std::string &method() const noexcept
    {
        return method_;
    }
    GrpcResult result() const;

    GrpcException(GrpcErrorCode code, const std::string &message)
        : message_(message), rawStatusCode_(-1), code_(code)
    {
    }

    GrpcException(GrpcErrorCode code, std::string &&message)
        : message_(std::move(message)), rawStatusCode_(-1), code_(code)
    {
    }
    GrpcException(GrpcErrorCode code,
                  int rawStatusCode,
                  std::string method,
                  std::string &&message)
        : message_(std::move(message)),
          method_(std::move(method)),
          rawStatusCode_(rawStatusCode),
          code_(code)
    {
    }

    GrpcException() = delete;

  private:
    std::string message_;
    std::string method_;
    int rawStatusCode_{-1};
    GrpcErrorCode code_{GrpcErrorCode::kUnknown};
};

using GrpcExceptionCallback = std::function<void(const GrpcException &)>;
}
}

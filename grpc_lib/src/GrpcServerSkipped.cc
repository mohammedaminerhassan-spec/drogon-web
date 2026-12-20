#include <drogon/grpc/GrpcServer.h>
#include <drogon/grpc/GrpcException.h>
#include <ultrantor/utils/Logger.h>
#include <utility>
namespace grpc
{
class Server
{
  public:
    virtual ~Server() = default;
};
class ResourceQuota
{
  public:
    virtual ~ResourceQuota() = default;
};
// GrpcServer holds this in a unique_ptr member, so it must be complete
// where ~GrpcServer is defined (incomplete-type sizeof is ill-formed).
class ServerCompletionQueue
{
  public:
    virtual ~ServerCompletionQueue() = default;
};
}

namespace drogon
{
namespace grpc
{

GrpcServer::GrpcServer(std::string address, GrpcServerOptions options)
    : address_(std::move(address)), options_(std::move(options))
{
}

GrpcServer::~GrpcServer() = default;

bool GrpcServer::addService(::grpc::Service *)
{
    return false;
}

bool GrpcServer::setCredentials(
    std::shared_ptr<::grpc::ServerCredentials>)
{
    return false;
}

bool GrpcServer::setMaxThreads(int)
{
    return false;
}

bool GrpcServer::start()
{
    LOG_ERROR << "gRPC server support is not compiled in: install the "
                 "libgrpc++ development package (libgrpc++-dev, plus "
                 "libprotobuf-dev) and rebuild with USE_GRPC";
    throw GrpcException(
        GrpcErrorCode::kFeatureNotSupported,
        "gRPC server support is not compiled in (install libgrpc++-dev "
        "and libprotobuf-dev, rebuild with USE_GRPC)");
}

void GrpcServer::shutdown(std::chrono::milliseconds)
{
}

std::optional<utils::TraceContext> traceContextForServerCall(
    const ::grpc::ServerContextBase &)
{
    return std::nullopt;
}

std::optional<Deadline> deadlineForServerCall(
    const ::grpc::ServerContextBase &)
{
    return std::nullopt;
}

}
}

#include <drogon/grpc/GrpcClient.h>
#include <ultrantor/utils/Logger.h>

namespace drogon
{
namespace grpc
{

std::shared_ptr<GrpcClient> GrpcClient::newGrpcClient(const std::string &,
                                                      const GrpcClientOptions &)
{
    LOG_ERROR << "gRPC support is not compiled in: install the libgrpc++ "
                 "development package (libgrpc++-dev, plus "
                 "libprotobuf-dev) and rebuild with USE_GRPC";
    throw GrpcException(
        GrpcErrorCode::kFeatureNotSupported,
        "gRPC support is not compiled in (install libgrpc++-dev and "
        "libprotobuf-dev, rebuild with USE_GRPC)");
}

}
}

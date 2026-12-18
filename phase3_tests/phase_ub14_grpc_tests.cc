
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        ++g_checks;                                                          \
        if (!(cond))                                                         \
        {                                                                    \
            ++g_failures;                                                    \
            std::cerr << "FAIL phase_ub14_grpc " << __FILE__ << ":"          \
                      << __LINE__ << "  " << #cond << "\n";                  \
        }                                                                    \
    } while (0)

#if defined(USE_GRPC)
#include <drogon/grpc/GrpcClient.h>
#include <drogon/grpc/GrpcServer.h>
#include <google/protobuf/empty.pb.h>
#include <ultrantor/net/EventLoopThread.h>
#include <grpcpp/impl/codegen/service_type.h>

class Ub14DummyService final : public ::grpc::Service
{
};

static void grpcServerShutdownGraceTests()
{
    CHECK(drogon::grpc::GrpcServer::kDefaultShutdownGrace ==
          std::chrono::milliseconds(5000));

    {
        Ub14DummyService dummy;
        drogon::grpc::GrpcServer server("127.0.0.1:0");
        CHECK(server.addService(&dummy));
        CHECK(server.start());
        CHECK(server.isRunning());
        CHECK(server.port() != 0);
        const auto t0 = std::chrono::steady_clock::now();
        server.shutdown();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        CHECK(!server.isRunning());
        CHECK(elapsed < std::chrono::seconds(4));
    }
    {
        Ub14DummyService dummy;
        auto server = std::make_unique<drogon::grpc::GrpcServer>(
            "127.0.0.1:0");
        CHECK(server->addService(&dummy));
        CHECK(server->start());
        server.reset();
        CHECK(true);
    }
}

static void grpcSyncCallGuardTests()
{
    auto client = drogon::grpc::GrpcClient::newGrpcClient("127.0.0.1:1", {});
    CHECK(client != nullptr);

    ultrantor::EventLoopThread elt{"ub14-grpc-guard"};
    elt.run();
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&client, &prom]() {
            try
            {
                (void)client->callUnarySync<google::protobuf::Empty,
                                            google::protobuf::Empty>(
                    "/ub14.Svc/Method", google::protobuf::Empty());
                prom.set_value(0);
            }
            catch (const drogon::grpc::GrpcException &e)
            {
                prom.set_value(e.code() ==
                                       drogon::grpc::GrpcErrorCode::
                                           kInvalidArgument
                                   ? 1
                                   : 2);
            }
            catch (...)
            {
                prom.set_value(3);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        CHECK(fut.get() == 1);
    }
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&client, &prom]() {
            try
            {
                drogon::grpc::GrpcCallOptions options;
                options.withDeadline(
                    drogon::Deadline::after(std::chrono::milliseconds(200)));
                (void)client->callUnarySync<google::protobuf::Empty,
                                            google::protobuf::Empty>(
                    "/ub14.Svc/Method", google::protobuf::Empty(), options);
                prom.set_value(0);
            }
            catch (const drogon::grpc::GrpcException &)
            {
                prom.set_value(1);
            }
            catch (...)
            {
                prom.set_value(2);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(15)) ==
              std::future_status::ready);
        const int result = fut.get();
        CHECK(result == 0 || result == 1);
    }
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&client, &prom]() {
            try
            {
                (void)client->callServerStreamSync<google::protobuf::Empty,
                                                   google::protobuf::Empty>(
                    "/ub14.Svc/Stream", google::protobuf::Empty());
                prom.set_value(0);
            }
            catch (const drogon::grpc::GrpcException &e)
            {
                prom.set_value(e.code() ==
                                       drogon::grpc::GrpcErrorCode::
                                           kInvalidArgument
                                   ? 1
                                   : 2);
            }
            catch (...)
            {
                prom.set_value(3);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        CHECK(fut.get() == 1);
    }
    {
        std::promise<int> prom;
        auto fut = prom.get_future();
        elt.getLoop()->queueInLoop([&client, &prom]() {
            try
            {
                (void)client->callClientStreamSync<
                    google::protobuf::Empty,
                    google::protobuf::Empty>("/ub14.Svc/CStream",
                                             std::vector<
                                                 google::protobuf::Empty>{});
                prom.set_value(0);
            }
            catch (const drogon::grpc::GrpcException &e)
            {
                prom.set_value(e.code() ==
                                       drogon::grpc::GrpcErrorCode::
                                           kInvalidArgument
                                   ? 1
                                   : 2);
            }
            catch (...)
            {
                prom.set_value(3);
            }
        });
        CHECK(fut.wait_for(std::chrono::seconds(10)) ==
              std::future_status::ready);
        CHECK(fut.get() == 1);
    }
}
#endif

int main()
{
    try
    {
#if defined(USE_GRPC)
        grpcServerShutdownGraceTests();
        grpcSyncCallGuardTests();
#else
        std::cout << "USE_GRPC not defined: no gRPC tests to run\n";
#endif
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_failures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_failures;
    }
    std::cout << "phase_ub14_grpc_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
    {
        std::cout << " (" << g_failures << " FAILED)";
    }
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}
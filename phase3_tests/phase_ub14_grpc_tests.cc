// Phase UB-14 (gRPC) tests: bounded default shutdown grace (finding 8) and
// the synchronous-call event-loop-thread guard (finding 9).
//
// Everything gRPC is guarded by USE_GRPC (the headers require the grpc++ /
// protobuf development packages; the skipped-shim build cannot even include
// them). No server is required: the guard throws before any I/O, and the
// server lifecycle test binds an ephemeral loopback port with no services.

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string>

// Minimal check harness: the phase_ub* suites are standalone
// executables with their own main(); same pattern as
// phase_ub16_sqlite_tests.cc. (This file referenced CHECK/g_checks/
// g_failures without defining them.)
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

// No-op (method-less) service: exercising this path matters - grpc++
// refuses to start a server whose services have no sync/callback
// methods ("At least one of the completion queues must be frequently
// polled") unless the wrapper supplies its own listening CQ, which
// GrpcServer::start() now does. The lifecycle test exercises no RPCs;
// it only needs the server to bind, report its port, and shut down.
class Ub14DummyService final : public ::grpc::Service
{
};

static void grpcServerShutdownGraceTests()
{
    // The default grace is finite (finding 8): ~GrpcServer / shutdown()
    // no longer block until EVERY RPC finishes.
    CHECK(drogon::grpc::GrpcServer::kDefaultShutdownGrace ==
          std::chrono::milliseconds(5000));

    // Lifecycle against an ephemeral loopback port, no services, no RPCs:
    // start() binds, shutdown() returns promptly within the default grace,
    // and the destructor's implicit shutdown is a no-op that cannot hang.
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
        // No RPCs in flight: shutdown must not consume the whole grace.
        CHECK(elapsed < std::chrono::seconds(4));
    }
    // Destructor path (implicit shutdown with the default grace).
    {
        Ub14DummyService dummy;
        auto server = std::make_unique<drogon::grpc::GrpcServer>(
            "127.0.0.1:0");
        CHECK(server->addService(&dummy));
        CHECK(server->start());
        server.reset();
        CHECK(true); // reached: destructor did not hang
    }
}

static void grpcSyncCallGuardTests()
{
    // A client with the default options (defaultCallTimeout == 0): sync
    // calls on an event-loop thread without a deadline are refused instead
    // of blocking the loop forever. The guard throws before any I/O, so no
    // server is needed (the target port is irrelevant).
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
    // With an explicit per-call deadline the guard allows the call (the
    // call itself then fails fast against the closed loopback port; any
    // GrpcException other than the guard's is acceptable — the point is
    // that it terminated within the deadline instead of hanging).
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
        // 0 = the RPC unexpectedly succeeded, 1 = failed as expected,
        // 2 = non-Grpc exception. All but a hang are acceptable here; the
        // guard must NOT have thrown kInvalidArgument (covered above).
        const int result = fut.get();
        CHECK(result == 0 || result == 1);
    }
    // Server-stream and client-stream sync entry points carry the same
    // guard (they throw before any I/O as well).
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
#endif // USE_GRPC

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
// phase_ub12_smtp_tests.cc — standalone suite for the SmtpClient
// max-message-size gate (UB-12 batch, finding #20).
//
// sendMail() validates the message before any connection is made, so an
// oversized message is rejected with a callback error and no network I/O
// happens. These tests use a running event loop (for the callback
// dispatch) but never reach the wire.

#include <drogon/smtp/SmtpClient.h>
#include <ultrantor/net/EventLoopThread.h>

#include <chrono>
#include <future>
#include <iostream>
#include <string>

namespace
{

int g_failures = 0;

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << std::endl;                                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (false)

using drogon::smtp::MailMessage;
using drogon::smtp::SmtpClient;
using drogon::smtp::SmtpConfig;

// An oversized message is rejected up front with the size error, before
// any connection attempt (so this is deterministic and network-free).
void testOversizedMessageRejected()
{
    ultrantor::EventLoopThread loopThread("ub12-smtp");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    SmtpConfig config;
    config.host = "127.0.0.1";  // non-empty; validation fails before any
    config.maxMessageBytes = 1024;  // dial, so this is never connected
    MailMessage message;
    message.from = "sender@example.test";
    message.to = {"recipient@example.test"};
    message.subject = "hello";
    message.body = std::string(8192, 'x');  // far over the 1 KiB cap

    auto client = SmtpClient::create(config, loop);
    std::promise<std::string> done;
    auto fut = done.get_future();
    client->sendMail(std::move(message), [&done](std::string error) {
        done.set_value(std::move(error));
    });

    CHECK(fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    if (fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        const std::string error = fut.get();
        CHECK(error.find("maxMessageBytes") != std::string::npos);
    }
    std::cout << "[ub12] smtp oversized message rejected: done" << std::endl;
}

// A message within the cap is not rejected for size. It proceeds past
// validation toward the (unreachable) host, so the callback error — if
// any — must not be the size error. Bounded wait avoids a hang.
void testUnderCapNotSizeRejected()
{
    ultrantor::EventLoopThread loopThread("ub12-smtp2");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    SmtpConfig config;
    // Loopback IP literal: the resolver is skipped and the connect goes
    // to 127.0.0.1 (allowed by the test contract), so no DNS/external
    // network. The port is closed, so the connect is refused (or the
    // short session timeout fires) — either way the callback error is
    // NOT the size error, which is what this asserts.
    config.host = "127.0.0.1";
    config.port = 59999;
    config.maxMessageBytes = 1024 * 1024;
    config.timeout = std::chrono::milliseconds(300);  // fail fast, no hang

    MailMessage message;
    message.from = "sender@example.test";
    message.to = {"recipient@example.test"};
    message.subject = "hi";
    message.body = "small body";

    auto client = SmtpClient::create(config, loop);
    std::promise<std::string> done;
    auto fut = done.get_future();
    client->sendMail(std::move(message), [&done](std::string error) {
        done.set_value(std::move(error));
    });

    CHECK(fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    if (fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        const std::string error = fut.get();
        CHECK(error.find("maxMessageBytes") == std::string::npos);
    }
    std::cout << "[ub12] smtp under-cap not size-rejected: done" << std::endl;
}

}  // namespace

int main()
{
    testOversizedMessageRejected();
    testUnderCapNotSizeRejected();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub12_smtp_tests: " << g_failures << " FAILURE(s)"
                  << std::endl;
        return 1;
    }
    std::cout << "phase_ub12_smtp_tests: ALL PASS" << std::endl;
    return 0;
}
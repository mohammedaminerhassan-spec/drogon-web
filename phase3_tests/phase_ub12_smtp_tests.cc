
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

void testOversizedMessageRejected()
{
    ultrantor::EventLoopThread loopThread("ub12-smtp");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    SmtpConfig config;
    config.host = "127.0.0.1";
    config.maxMessageBytes = 1024;
    MailMessage message;
    message.from = "sender@example.test";
    message.to = {"recipient@example.test"};
    message.subject = "hello";
    message.body = std::string(8192, 'x');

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

void testUnderCapNotSizeRejected()
{
    ultrantor::EventLoopThread loopThread("ub12-smtp2");
    loopThread.run();
    ultrantor::EventLoop *loop = loopThread.getLoop();
    CHECK(loop != nullptr);
    if (loop == nullptr)
        return;

    SmtpConfig config;
    config.host = "127.0.0.1";
    config.port = 59999;
    config.maxMessageBytes = 1024 * 1024;
    config.timeout = std::chrono::milliseconds(300);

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

}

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
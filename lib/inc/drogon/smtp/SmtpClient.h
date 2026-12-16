#pragma once

#include <drogon/exports.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>
#endif

namespace ultrantor
{
class EventLoop;
}

namespace drogon
{
namespace smtp
{

struct SmtpConfig
{
    std::string host;
    uint16_t port{25};
    bool useTls{false};
    bool validateCertificate{true};
    std::string username;
    std::string password;
    std::string clientName{"drogon-smtp"};
    std::chrono::milliseconds timeout{30000};
    size_t maxReplySize{64 * 1024};
    // Upper bound on the total message size (headers + body) accepted by
    // sendMail. The body is dot-stuffed into the transmit buffer, which
    // can otherwise double memory for a large body in a single
    // allocation; messages above this cap are rejected up front. 0
    // disables the check (unbounded). Default 25 MiB, a common SMTP
    // limit; raise it for large attachments or set 0 to opt out.
    size_t maxMessageBytes{25 * 1024 * 1024};
};

struct MailMessage
{
    std::string from;
    std::vector<std::string> to;
    std::string subject;
    std::string body;
    std::string contentType{"text/plain; charset=utf-8"};
    std::vector<std::pair<std::string, std::string>> extraHeaders;
};
using SmtpCallback = std::function<void(std::string error)>;
class DROGON_EXPORT SmtpClient
{
  public:
    explicit SmtpClient(SmtpConfig config,
                        ultrantor::EventLoop *loop = nullptr);
    static std::shared_ptr<SmtpClient> create(SmtpConfig config,
                                              ultrantor::EventLoop *loop = nullptr);
    ~SmtpClient();

    SmtpClient(const SmtpClient &) = delete;
    SmtpClient &operator=(const SmtpClient &) = delete;

    const SmtpConfig &config() const;
    void sendMail(MailMessage message, SmtpCallback callback);

#if defined(__cpp_impl_coroutine)
    Task<void> sendMailCoro(MailMessage message);
#endif

    struct Impl;

  private:
    std::shared_ptr<Impl> impl_;
};

using SmtpClientPtr = std::shared_ptr<SmtpClient>;

}
}

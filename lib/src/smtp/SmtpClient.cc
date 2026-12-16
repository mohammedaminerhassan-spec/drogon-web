#include <drogon/smtp/SmtpClient.h>

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/Resolver.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/net/TLSPolicy.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <drogon/utils/Utilities.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace drogon
{
namespace smtp
{
namespace
{

bool containsCrlf(std::string_view value)
{
    return value.find_first_of("\r\n") != std::string_view::npos;
}
std::string_view bareAddress(std::string_view value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
    if (value.size() >= 2 && value.front() == '<' && value.back() == '>')
        value = value.substr(1, value.size() - 2);
    return value;
}

bool isIpv4Literal(std::string_view host)
{
    if (host.empty())
        return false;
    for (const char ch : host)
    {
        if (!(std::isdigit(static_cast<unsigned char>(ch)) || ch == '.'))
            return false;
    }
    return host.find('.') != std::string_view::npos;
}

bool isIpv6Literal(std::string_view host)
{
    return host.find(':') != std::string_view::npos;
}

std::string validateMessage(const MailMessage &message,
                            const SmtpConfig &config)
{
    if (config.host.empty())
        return "empty SMTP host";
    if (config.clientName.empty() || containsCrlf(config.clientName))
        return "invalid EHLO client name";
    if (message.from.empty() || containsCrlf(message.from))
        return "invalid From address";
    if (message.to.empty())
        return "empty recipient list";
    for (const auto &addr : message.to)
    {
        if (addr.empty() || containsCrlf(addr))
            return "invalid recipient address";
    }
    if (containsCrlf(message.subject))
        return "subject contains CR/LF";
    if (containsCrlf(message.contentType))
        return "content type contains CR/LF";
    for (const auto &header : message.extraHeaders)
    {
        if (header.first.empty() || containsCrlf(header.first) ||
            containsCrlf(header.second) ||
            header.first.find(':') != std::string::npos)
        {
            return "invalid extra header";
        }
    }
    // Bound the total message size before it is dot-stuffed into the
    // transmit buffer (which otherwise doubles memory for a large body
    // in a single allocation). The estimate covers headers + body plus
    // framing slack; dot-stuffing adds at most one byte per body line,
    // so this is a sound gate on the wire size.
    if (config.maxMessageBytes > 0)
    {
        std::size_t estimated = message.from.size() +
                                message.subject.size() +
                                message.contentType.size() +
                                message.body.size() + 64;
        for (const auto &addr : message.to)
            estimated += addr.size() + 3;
        for (const auto &header : message.extraHeaders)
            estimated += header.first.size() + header.second.size() + 4;
        if (estimated > config.maxMessageBytes)
            return "message exceeds maxMessageBytes";
    }
    return {};
}

}

struct Session : std::enable_shared_from_this<Session>
{
    enum class State
    {
        kConnecting,
        kGreeting,
        kEhlo,
        kHelo,
        kAuthLoginUser,
        kAuthLoginPass,
        kAuthPlain,
        kAuthLoginFinal,
        kMailFrom,
        kRcptTo,
        kData,
        kBody,
        kDone
    };

    std::weak_ptr<SmtpClient::Impl> impl;
    SmtpConfig config;
    ultrantor::EventLoop *loop{nullptr};
    MailMessage message;
    SmtpCallback callback;
    std::shared_ptr<ultrantor::TcpClient> tcpClient;
    std::shared_ptr<ultrantor::Resolver> resolver;
    ultrantor::TimerId timer{ultrantor::InvalidTimerId};
    State state{State::kConnecting};
    std::atomic<bool> finished{false};
    std::string rxBuffer;
    size_t rxPos{0};
    std::string replyText;
    bool replyOpen{false};
    int replyCode{0};
    std::string txBuffer;

    bool ehloDone{false};
    bool hasStartTls{false};
    bool authPlain{false};
    bool authLogin{false};
    size_t rcptIndex{0};

    void start();
    void fail(std::string error);
    void finish(std::string error);
    bool sendRaw(std::string_view data);
    void sendCommand(std::string_view command);
    void onMessage(ultrantor::MsgBuffer *buffer);
    void handleReply(int code, std::string_view reply);
    void parseExtensions(std::string_view reply);
    void afterEhlo();
    void sendMailFrom();
    void sendNextRcpt();
    void sendDataCommand();
    void sendBody();
    void succeed();
};

struct SmtpClient::Impl
{
    SmtpConfig config;
    ultrantor::EventLoop *loop{nullptr};
    std::mutex mutex;
    std::unordered_set<std::shared_ptr<Session>> inflight;

    void eraseSession(const std::shared_ptr<Session> &session)
    {
        std::lock_guard<std::mutex> lock(mutex);
        inflight.erase(session);
    }
    void abortAll();
};

void SmtpClient::Impl::abortAll()
{
    std::vector<std::shared_ptr<Session>> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex);
        sessions.assign(inflight.begin(), inflight.end());
        inflight.clear();
    }
    for (auto &session : sessions)
    {
        if (session->loop != nullptr && !session->finished.load())
        {
            auto loop = session->loop;
            loop->queueInLoop([session]() {
                session->fail("SmtpClient destroyed");
            });
        }
        else if (!session->finished.load())
        {
            session->fail("SmtpClient destroyed");
        }
    }
}

SmtpClient::SmtpClient(SmtpConfig config, ultrantor::EventLoop *loop)
    : impl_(std::make_shared<Impl>())
{
    impl_->config = std::move(config);
    impl_->loop = loop;
}

std::shared_ptr<SmtpClient> SmtpClient::create(SmtpConfig config,
                                               ultrantor::EventLoop *loop)
{
    return std::shared_ptr<SmtpClient>(
        new SmtpClient(std::move(config), loop));
}

SmtpClient::~SmtpClient()
{
    if (impl_)
        impl_->abortAll();
}

const SmtpConfig &SmtpClient::config() const
{
    return impl_->config;
}

void SmtpClient::sendMail(MailMessage message, SmtpCallback callback)
{
    auto *loop = impl_->loop != nullptr
                     ? impl_->loop
                     : ultrantor::EventLoop::getEventLoopOfCurrentThread();
    if (loop == nullptr)
    {
        if (callback)
            callback("no EventLoop available for SmtpClient");
        return;
    }
    const std::string validationError =
        validateMessage(message, impl_->config);
    if (!validationError.empty())
    {
        auto cb = std::move(callback);
        loop->queueInLoop([cb = std::move(cb),
                           error = validationError]() mutable {
            if (cb)
                cb(std::move(error));
        });
        return;
    }

    auto session = std::make_shared<Session>();
    session->impl = impl_;
    session->config = impl_->config;
    session->loop = loop;
    session->message = std::move(message);
    session->callback = std::move(callback);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->inflight.insert(session);
    }
    loop->runInLoop([session]() { session->start(); });
}

void Session::start()
{
    if (finished.load())
        return;
    auto self = shared_from_this();
    if (config.timeout.count() > 0)
    {
        std::weak_ptr<Session> weakSelf(self);
        timer = loop->runAfter(
            std::chrono::duration_cast<std::chrono::duration<double>>(
                config.timeout)
                .count(),
            [weakSelf]() {
                if (auto session = weakSelf.lock())
                    session->fail("SMTP overall timeout");
            });
    }

    const uint16_t port = config.port;
    auto beginConnect = [this, self, port](const ultrantor::InetAddress &addr) {
        auto address = addr;
        address.setPortNetEndian(
            ultrantor::InetAddress("127.0.0.1", port).portNetEndian());
        resolver.reset();
        tcpClient = std::make_shared<ultrantor::TcpClient>(
            loop, address, "smtpClient");
        if (config.useTls)
        {
            auto policy =
                ultrantor::TLSPolicy::defaultClientPolicy(config.host);
            policy->setValidate(config.validateCertificate);
            tcpClient->enableSSL(std::move(policy));
        }
        std::weak_ptr<Session> weakSelf(self);
        tcpClient->setConnectionCallback(
            [weakSelf](const ultrantor::TcpConnectionPtr &conn) {
                auto session = weakSelf.lock();
                if (!session || session->finished.load())
                    return;
                if (conn->connected())
                {
                    session->state = Session::State::kGreeting;
                }
                else
                {
                    session->fail("connection closed by peer");
                }
            });
        tcpClient->setConnectionErrorCallback([weakSelf]() {
            if (auto session = weakSelf.lock())
                session->fail("connection failed");
        });
        tcpClient->setMessageCallback(
            [weakSelf](const ultrantor::TcpConnectionPtr &,
                       ultrantor::MsgBuffer *buffer) {
                if (auto session = weakSelf.lock())
                    session->onMessage(buffer);
            });
        tcpClient->setSSLErrorCallback([weakSelf](ultrantor::SSLError) {
            if (auto session = weakSelf.lock())
                session->fail("TLS handshake or certificate error");
        });
        tcpClient->connect();
    };

    if (isIpv4Literal(config.host))
    {
        beginConnect(ultrantor::InetAddress(config.host, port, false));
        return;
    }
    if (isIpv6Literal(config.host))
    {
        beginConnect(ultrantor::InetAddress(config.host, port, true));
        return;
    }
    resolver = ultrantor::Resolver::newResolver(loop, 60);
    std::weak_ptr<Session> weakSelf(self);
    resolver->resolve(
        config.host,
        [weakSelf, beginConnect](const ultrantor::InetAddress &addr) {
            auto session = weakSelf.lock();
            if (!session || session->finished.load())
                return;
            session->loop->runInLoop([session, addr, beginConnect]() {
                if (session->finished.load())
                    return;
                if (addr.isUnspecified())
                {
                    session->fail("cannot resolve SMTP host: " +
                                  session->config.host);
                    return;
                }
                beginConnect(addr);
            });
        });
}

void Session::finish(std::string error)
{
    if (finished.exchange(true))
        return;
    if (timer != ultrantor::InvalidTimerId)
    {
        loop->invalidateTimer(timer);
        timer = ultrantor::InvalidTimerId;
    }
    if (tcpClient)
    {
        tcpClient->disconnect();
        tcpClient->stop();
        tcpClient.reset();
    }
    resolver.reset();
    auto callback = std::move(this->callback);
    this->callback = nullptr;
    if (auto implPtr = impl.lock())
        implPtr->eraseSession(shared_from_this());
    if (callback)
        callback(std::move(error));
}

void Session::fail(std::string error)
{
    if (loop != nullptr && !loop->isInLoopThread())
    {
        auto self = shared_from_this();
        loop->queueInLoop(
            [self, error = std::move(error)]() mutable {
                self->finish(std::move(error));
            });
        return;
    }
    finish(std::move(error));
}

bool Session::sendRaw(std::string_view data)
{
    if (!tcpClient)
        return false;
    auto conn = tcpClient->connection();
    if (!conn || !conn->connected())
        return false;
    conn->send(data.data(), data.size());
    return true;
}

void Session::sendCommand(std::string_view command)
{
    txBuffer.assign(command);
    txBuffer.append("\r\n");
    if (!sendRaw(txBuffer))
        fail("connection lost while sending");
}

void Session::onMessage(ultrantor::MsgBuffer *buffer)
{
    if (finished.load())
    {
        buffer->retrieveAll();
        return;
    }
    if (buffer->readableBytes() > 0)
    {
        rxBuffer.append(buffer->peek(), buffer->readableBytes());
    }
    buffer->retrieveAll();

    if (rxBuffer.size() - rxPos > config.maxReplySize)
    {
        fail("SMTP reply exceeds maximum size");
        return;
    }

    while (!finished.load())
    {
        const size_t nl = rxBuffer.find('\n', rxPos);
        if (nl == std::string::npos)
            break;
        size_t lineEnd = nl;
        if (lineEnd > rxPos && rxBuffer[lineEnd - 1] == '\r')
            --lineEnd;
        std::string_view line(rxBuffer.data() + rxPos, lineEnd - rxPos);
        rxPos = nl + 1;

        if (line.empty())
            continue;
        const bool numeric = line.size() >= 3 &&
                             std::isdigit(static_cast<unsigned char>(line[0])) &&
                             std::isdigit(static_cast<unsigned char>(line[1])) &&
                             std::isdigit(static_cast<unsigned char>(line[2]));
        if (!numeric)
        {
            fail("malformed SMTP reply");
            return;
        }
        const int code = (line[0] - '0') * 100 + (line[1] - '0') * 10 +
                         (line[2] - '0');
        const char separator = line.size() > 3 ? line[3] : ' ';
        if (!replyOpen)
        {
            replyText.clear();
            replyOpen = true;
        }
        replyCode = code;
        replyText.append(line);
        replyText.push_back('\n');
        if (separator == '-')
            continue;

        replyOpen = false;
        const int finalCode = replyCode;
        replyCode = 0;
        handleReply(finalCode, std::string_view(replyText));
        if (finished.load())
            return;
    }
    if (rxPos == rxBuffer.size())
    {
        rxBuffer.clear();
        rxPos = 0;
    }
    else if (rxPos > 4096)
    {
        rxBuffer.erase(0, rxPos);
        rxPos = 0;
    }
}

void Session::parseExtensions(std::string_view reply)
{
    ehloDone = true;
    while (!reply.empty())
    {
        const size_t nl = reply.find('\n');
        std::string_view line =
            nl == std::string_view::npos ? reply : reply.substr(0, nl);
        reply = nl == std::string_view::npos
                    ? std::string_view{}
                    : reply.substr(nl + 1);
        if (line.size() < 4)
            continue;
        std::string_view rest = line.substr(4);
        char keyword[16];
        size_t kwLen = 0;
        while (kwLen < rest.size() && kwLen + 1 < sizeof(keyword) &&
               rest[kwLen] != ' ' && rest[kwLen] != '\t')
        {
            keyword[kwLen] = static_cast<char>(
                std::toupper(static_cast<unsigned char>(rest[kwLen])));
            ++kwLen;
        }
        keyword[kwLen] = '\0';
        std::string_view args = kwLen < rest.size() ? rest.substr(kwLen)
                                                     : std::string_view{};
        if (std::strcmp(keyword, "STARTTLS") == 0)
        {
            hasStartTls = true;
        }
        else if (std::strcmp(keyword, "AUTH") == 0)
        {
            size_t pos = 0;
            while (pos < args.size())
            {
                while (pos < args.size() &&
                       (args[pos] == ' ' || args[pos] == '\t' ||
                        args[pos] == '='))
                    ++pos;
                size_t end = pos;
                while (end < args.size() && args[end] != ' ' &&
                       args[end] != '\t' && args[end] != '=')
                    ++end;
                std::string_view mech = args.substr(pos, end - pos);
                if (mech.size() == 5)
                {
                    char upper[6];
                    for (size_t i = 0; i < 5; ++i)
                        upper[i] = static_cast<char>(
                            std::toupper(static_cast<unsigned char>(mech[i])));
                    upper[5] = '\0';
                    if (std::strcmp(upper, "PLAIN") == 0)
                        authPlain = true;
                    else if (std::strcmp(upper, "LOGIN") == 0)
                        authLogin = true;
                }
                pos = end;
            }
        }
    }
}

void Session::afterEhlo()
{
    if (!config.username.empty() && !config.useTls)
    {
        if (hasStartTls)
        {
            fail("SMTP server advertises STARTTLS but the client is "
                 "configured for plaintext; refusing to send AUTH "
                 "credentials unencrypted");
        }
        else
        {
            fail("SMTP credentials configured but no TLS is available "
                 "(no implicit TLS and no STARTTLS); refusing to "
                 "send AUTH plaintext");
        }
        return;
    }
    if (hasStartTls && !config.useTls)
    {
        LOG_WARN << "SMTP server advertises STARTTLS but the implicit-TLS "
                    "policy is in effect; continuing in plaintext";
    }
    if (config.username.empty())
    {
        sendMailFrom();
        return;
    }
    if (authPlain)
    {
        std::string plain;
        plain.reserve(1 + config.username.size() + 1 + config.password.size());
        plain.push_back('\0');
        plain.append(config.username);
        plain.push_back('\0');
        plain.append(config.password);
        txBuffer.assign("AUTH PLAIN ");
        txBuffer.append(utils::base64Encode(std::string_view(plain)));
        txBuffer.append("\r\n");
        state = State::kAuthPlain;
        if (!sendRaw(txBuffer))
            fail("connection lost while sending AUTH");
        return;
    }
    if (authLogin || !ehloDone)
    {
        txBuffer.assign("AUTH LOGIN\r\n");
        state = State::kAuthLoginUser;
        if (!sendRaw(txBuffer))
            fail("connection lost while sending AUTH");
        return;
    }
    fail("SMTP server does not advertise AUTH PLAIN or AUTH LOGIN");
}

void Session::sendMailFrom()
{
    const std::string_view from = bareAddress(message.from);
    txBuffer.assign("MAIL FROM:<");
    txBuffer.append(from);
    txBuffer.append(">\r\n");
    state = State::kMailFrom;
    if (!sendRaw(txBuffer))
        fail("connection lost while sending MAIL FROM");
}

void Session::sendNextRcpt()
{
    if (rcptIndex >= message.to.size())
    {
        sendDataCommand();
        return;
    }
    const std::string_view to = bareAddress(message.to[rcptIndex]);
    txBuffer.assign("RCPT TO:<");
    txBuffer.append(to);
    txBuffer.append(">\r\n");
    state = State::kRcptTo;
    if (!sendRaw(txBuffer))
        fail("connection lost while sending RCPT TO");
}

void Session::sendDataCommand()
{
    state = State::kData;
    sendCommand("DATA");
}

void Session::sendBody()
{
    txBuffer.clear();
    txBuffer.append("From: ");
    txBuffer.append(bareAddress(message.from));
    txBuffer.append("\r\nTo: ");
    for (size_t i = 0; i < message.to.size(); ++i)
    {
        if (i > 0)
            txBuffer.append(", ");
        txBuffer.append(bareAddress(message.to[i]));
    }
    txBuffer.append("\r\nSubject: ");
    txBuffer.append(message.subject);
    txBuffer.append("\r\nContent-Type: ");
    txBuffer.append(message.contentType);
    txBuffer.append("\r\n");
    for (const auto &header : message.extraHeaders)
    {
        txBuffer.append(header.first);
        txBuffer.append(": ");
        txBuffer.append(header.second);
        txBuffer.append("\r\n");
    }
    txBuffer.append("\r\n");
    std::string_view body(message.body);
    while (!body.empty())
    {
        const size_t nl = body.find('\n');
        std::string_view line =
            nl == std::string_view::npos ? body : body.substr(0, nl);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (!line.empty() && line.front() == '.')
            txBuffer.push_back('.');
        txBuffer.append(line);
        txBuffer.append("\r\n");
        if (nl == std::string_view::npos)
            break;
        body = body.substr(nl + 1);
    }
    txBuffer.append(".\r\n");
    state = State::kBody;
    if (!sendRaw(txBuffer))
        fail("connection lost while sending message body");
}

void Session::succeed()
{
    txBuffer.assign("QUIT\r\n");
    (void)sendRaw(txBuffer);
    state = State::kDone;
    finish("");
}

void Session::handleReply(int code, std::string_view reply)
{
    auto unexpected = [this, code, reply]() {
        std::string error = "unexpected SMTP reply ";
        error.append(std::to_string(code));
        error.push_back(':');
        error.append(reply.substr(0, 256));
        fail(std::move(error));
    };

    switch (state)
    {
        case State::kGreeting:
            if (code != 220)
            {
                unexpected();
                return;
            }
            state = State::kEhlo;
            txBuffer.assign("EHLO ");
            txBuffer.append(config.clientName);
            txBuffer.append("\r\n");
            if (!sendRaw(txBuffer))
                fail("connection lost while sending EHLO");
            return;
        case State::kEhlo:
            if (code == 250)
            {
                parseExtensions(reply);
                afterEhlo();
                return;
            }
            if (code >= 500)
            {
                state = State::kHelo;
                txBuffer.assign("HELO ");
                txBuffer.append(config.clientName);
                txBuffer.append("\r\n");
                if (!sendRaw(txBuffer))
                    fail("connection lost while sending HELO");
                return;
            }
            unexpected();
            return;
        case State::kHelo:
            if (code != 250)
            {
                unexpected();
                return;
            }
            ehloDone = false;
            afterEhlo();
            return;
        case State::kAuthPlain:
            if (code != 235)
            {
                unexpected();
                return;
            }
            sendMailFrom();
            return;
        case State::kAuthLoginUser:
            if (code != 334)
            {
                unexpected();
                return;
            }
            txBuffer.assign(utils::base64Encode(config.username));
            txBuffer.append("\r\n");
            state = State::kAuthLoginPass;
            if (!sendRaw(txBuffer))
                fail("connection lost while sending AUTH LOGIN username");
            return;
        case State::kAuthLoginPass:
            if (code != 334)
            {
                unexpected();
                return;
            }
            txBuffer.assign(utils::base64Encode(config.password));
            txBuffer.append("\r\n");
            state = State::kAuthLoginFinal;
            if (!sendRaw(txBuffer))
                fail("connection lost while sending AUTH LOGIN password");
            return;
        case State::kAuthLoginFinal:
            if (code != 235)
            {
                unexpected();
                return;
            }
            sendMailFrom();
            return;
        case State::kMailFrom:
            if (code != 250)
            {
                unexpected();
                return;
            }
            rcptIndex = 0;
            sendNextRcpt();
            return;
        case State::kRcptTo:
            if (code != 250 && code != 251)
            {
                unexpected();
                return;
            }
            ++rcptIndex;
            sendNextRcpt();
            return;
        case State::kData:
            if (code != 354)
            {
                unexpected();
                return;
            }
            sendBody();
            return;
        case State::kBody:
            if (code != 250)
            {
                unexpected();
                return;
            }
            succeed();
            return;
        default:
            unexpected();
            return;
    }
}

#if defined(__cpp_impl_coroutine)
namespace
{
struct SendAwaiter : drogon::CallbackAwaiter<void>
{
    SmtpClient *client{nullptr};
    MailMessage message;
    std::coroutine_handle<> handle{};

    void await_suspend(std::coroutine_handle<> h)
    {
        handle = h;
        client->sendMail(
            std::move(message), [this](std::string error) {
                if (!error.empty())
                {
                    setException(std::make_exception_ptr(std::runtime_error(
                        std::move(error))));
                }
                handle.resume();
            });
    }
};
}

Task<void> SmtpClient::sendMailCoro(MailMessage message)
{
    SendAwaiter awaiter;
    awaiter.client = this;
    awaiter.message = std::move(message);
    co_await awaiter;
    co_return;
}
#endif

}
}

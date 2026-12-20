#include "SubscribeContext.h"
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <utility>

using namespace drogon::nosql;

std::atomic<unsigned long long> SubscribeContext::maxContextId_{0};

enum class SubCommandType
{
    Subscribe,
    Unsubscribe,
    Psubscribe,
    Punsubscribe
};

static void appendDecimal(std::string &out, size_t value)
{
    char buf[24];
    const int len =
        std::snprintf(buf, sizeof(buf), "%zu", value);
    out.append(buf, static_cast<size_t>(len));
}

static std::string formatSubscribeCommand(const std::string &channel,
                                          SubCommandType type)
{
    const char *verb = nullptr;
    switch (type)
    {
        case SubCommandType::Subscribe:
            verb = "subscribe";
            break;
        case SubCommandType::Unsubscribe:
            verb = "unsubscribe";
            break;
        case SubCommandType::Psubscribe:
            verb = "psubscribe";
            break;
        case SubCommandType::Punsubscribe:
            verb = "punsubscribe";
            break;
    }
    const size_t verbLen = std::strlen(verb);
    std::string command;
    command.reserve(4 + 1 + 2 + 2 + verbLen + 2 + 1 + 20 + 2 +
                    channel.size() + 2);
    command.append("*2\r\n$");
    appendDecimal(command, verbLen);
    command.append("\r\n");
    command.append(verb, verbLen);
    command.append("\r\n$");
    appendDecimal(command, channel.size());
    command.append("\r\n");
    command.append(channel);
    command.append("\r\n");
    return command;
}

SubscribeContext::SubscribeContext(std::weak_ptr<RedisSubscriber> &&weakSub,
                                   const std::string &channel,
                                   bool isPattern)
    : contextId_(++maxContextId_), weakSub_(std::move(weakSub))
{
    if (isPattern)
    {
        subscribeCommand_ =
            formatSubscribeCommand(channel, SubCommandType::Psubscribe);
        unsubscribeCommand_ =
            formatSubscribeCommand(channel, SubCommandType::Punsubscribe);
    }
    else
    {
        subscribeCommand_ =
            formatSubscribeCommand(channel, SubCommandType::Subscribe);
        unsubscribeCommand_ =
            formatSubscribeCommand(channel, SubCommandType::Unsubscribe);
    }
}

void SubscribeContext::onMessage(const std::string &channel,
                                 const std::string &message)
{
    std::list<RedisMessageCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacks.splice(callbacks.begin(), messageCallbacks_);
    }
    // messageCallbacks_ is a persistent registry: every registered callback
    // must be invoked for every message and must remain registered afterwards
    // (the splice-out above only stabilizes iteration against re-entrant
    // addMessageCallback/disable). Deliver to all callbacks even if one
    // throws, so a single misbehaving handler cannot permanently starve the
    // callbacks queued after it; rethrow the first failure so the caller
    // still observes it, and log any later ones so nothing is lost.
    std::exception_ptr firstError;
    for (auto &callback : callbacks)
    {
        if (!callback)
        {
            continue;
        }
        try
        {
            callback(channel, message);
        }
        catch (const std::exception &e)
        {
            if (!firstError)
            {
                firstError = std::current_exception();
            }
            else
            {
                LOG_ERROR
                    << "Redis subscribe message callback threw (suppressed "
                       "after an earlier failure): "
                    << e.what();
            }
        }
        catch (...)
        {
            if (!firstError)
            {
                firstError = std::current_exception();
            }
            else
            {
                LOG_ERROR << "Redis subscribe message callback threw "
                             "(suppressed after an earlier failure): "
                             "unknown exception";
            }
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!disabled_)
    {
        messageCallbacks_.splice(messageCallbacks_.begin(), callbacks);
    }
    if (firstError)
    {
        std::rethrow_exception(firstError);
    }
}

void SubscribeContext::onSubscribe(const std::string &channel,
                                   long long numChannels)
{
    markSubscribed();
    LOG_DEBUG << "Subscribe success to [" << channel << "], total "
              << numChannels;
}

void SubscribeContext::onUnsubscribe(const std::string &channel,
                                     long long numChannels)
{
    markUnsubscribed();
    LOG_DEBUG << "Unsubscribe success from [" << channel << "], total "
              << numChannels;
}

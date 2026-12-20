#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <memory>

namespace ultrantor
{
class ULTRANTOR_EXPORT AsyncStream : public NonCopyable
{
  public:
    virtual ~AsyncStream() = default;
    virtual bool send(const char *data, size_t len) = 0;
    bool send(const std::string &data)
    {
        return send(data.data(), data.length());
    }
    virtual void close() = 0;
    virtual std::size_t pendingBytes() const
    {
        return 0;
    }
    // Whether the underlying transport is still usable. Producers polling
    // an idle stream use this to detect a vanished peer instead of leaking
    // timers/state until the next failed send.
    virtual bool alive() const
    {
        return true;
    }
};
using AsyncStreamPtr = std::unique_ptr<AsyncStream>;
}
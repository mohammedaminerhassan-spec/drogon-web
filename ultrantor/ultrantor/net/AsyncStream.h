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
};
using AsyncStreamPtr = std::unique_ptr<AsyncStream>;
}
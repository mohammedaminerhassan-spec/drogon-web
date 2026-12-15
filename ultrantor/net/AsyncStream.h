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
    // Queued, not yet sent bytes backing this stream. For streams
    // backed by a TcpConnection this is the connection-wide queued
    // byte count (TcpConnection::sendPendingBytes()). Streams that
    // cannot report a queue return 0.
    virtual std::size_t pendingBytes() const
    {
        return 0;
    }
};
using AsyncStreamPtr = std::unique_ptr<AsyncStream>;
}
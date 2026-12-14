#pragma once
#ifdef _WIN32
#include <stdio.h>
#endif
#include <trantor/utils/MsgBuffer.h>
#include <trantor/utils/NonCopyable.h>
#include <trantor/utils/Logger.h>
#include <functional>
#include <memory>
#include <string>

namespace trantor
{
class BufferNode;
using BufferNodePtr = std::shared_ptr<BufferNode>;
using StreamCallback = std::function<std::size_t(char *, std::size_t)>;
class BufferNode : public NonCopyable
{
  public:
    virtual bool isFile() const
    {
        return false;
    }
    virtual ~BufferNode() = default;
    virtual bool isStream() const
    {
        return false;
    }
    virtual void getData(const char *&data, size_t &len) = 0;
    virtual void append(const char *, size_t)
    {
        LOG_FATAL << "Not a memory buffer node";
    }
    virtual void retrieve(size_t len) = 0;
    virtual long long remainingBytes() const = 0;
    // Retained allocation size (memory nodes only); used by the
    // per-thread node pool to avoid pinning oversized buffers.
    virtual size_t capacityBytes() const
    {
        return 0;
    }
    virtual int getFd() const
    {
        LOG_FATAL << "Not a file buffer node";
        return -1;
    }
    virtual bool available() const
    {
        return true;
    }
    virtual bool isAsync() const
    {
        return false;
    }
    virtual bool isPending() const
    {
        return false;
    }
    void done()
    {
        isDone_ = true;
    }
    void prepareForReuse()
    {
        isDone_ = false;
    }
    static BufferNodePtr newMemBufferNode();

    static BufferNodePtr newStreamBufferNode(StreamCallback &&cb);
#ifdef _WIN32
    static BufferNodePtr newFileBufferNode(const wchar_t *fileName,
                                           long long offset,
                                           long long length);
#else
    static BufferNodePtr newFileBufferNode(const char *fileName,
                                           long long offset,
                                           long long length);
#endif
    static BufferNodePtr newAsyncStreamBufferNode();

  protected:
    bool isDone_{false};
};

}
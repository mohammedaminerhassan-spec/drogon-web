#pragma once
#ifdef _WIN32
#include <stdio.h>
#endif
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/net/TcpConnection.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ultrantor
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
    virtual size_t fillSlices(IoSlice *out, size_t limit)
    {
        if (out == nullptr || limit == 0)
            return 0;
        const char *data = nullptr;
        size_t len = 0;
        getData(data, len);
        if (data == nullptr || len == 0)
            return 0;
        out[0] = IoSlice{data, len};
        return 1;
    }
    virtual std::vector<IoSlice> getSlices()
    {
        std::vector<IoSlice> slices;
        IoSlice batch[32];
        const size_t count = fillSlices(batch, 32);
        slices.insert(slices.end(), batch, batch + count);
        return slices;
    }
    virtual void pinSlices(const IoSlice * , size_t )
    {
    }
    virtual void unpinSlices(const IoSlice * , size_t )
    {
    }
    virtual long long currentOffset() const
    {
        return -1;
    }
    virtual void append(const char *, size_t)
    {
        LOG_FATAL << "Not a memory buffer node";
    }
    virtual void retrieve(size_t len) = 0;
    virtual long long remainingBytes() const = 0;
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
    virtual void prepareForReuse()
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
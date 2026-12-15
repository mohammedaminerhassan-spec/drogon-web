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
    // Multi-slice view of the currently buffered data, in order.
    // Writes up to limit slices into out (no allocation) and returns
    // the count written; the caller stops at limit and re-calls after
    // consuming if more remain. The default implementation exposes
    // the single getData() span; slab-backed memory nodes override
    // it to expose one slice per slab without copying. The returned
    // pointers stay valid until the next retrieve()/append() on this
    // node, or until a pinned kernel send completes (see below).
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
    // Compatibility wrapper for out-of-partition callers still using
    // the allocating API. Hot paths in this partition must use
    // fillSlices() with a stack array instead.
    virtual std::vector<IoSlice> getSlices()
    {
        std::vector<IoSlice> slices;
        IoSlice batch[32];
        // Single-span nodes need at most one batch. Slab nodes
        // override getSlices() directly for the multi-slice case.
        const size_t count = fillSlices(batch, 32);
        slices.insert(slices.end(), batch, batch + count);
        return slices;
    }
    // Pin/unpin slices handed to an asynchronous kernel send
    // (MSG_ZEROCOPY, io_uring SEND/SEND_ZC). While a slice is pinned
    // its backing slab must not be unlinked by retrieve(). Synchronous
    // sends (write/writev/SSL_write) copy before returning and never
    // pin. Default: no-op (non-memory nodes own no slabs to pin).
    virtual void pinSlices(const IoSlice * /*slices*/, size_t /*count*/)
    {
    }
    virtual void unpinSlices(const IoSlice * /*slices*/, size_t /*count*/)
    {
    }
    // Offset of the next byte to be sent, for file nodes. Other
    // node types return -1.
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
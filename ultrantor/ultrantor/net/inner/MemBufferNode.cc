#include <ultrantor/net/inner/BufferNode.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace ultrantor
{
// Slab-backed memory node. Appends only ever fill the tail slab or
// link a fresh slab, so the storage (and therefore the address) of
// bytes already handed to the kernel -- MSG_ZEROCOPY or io_uring --
// never moves.
//
// Slab size classes keep small queued sends from pinning a 64KiB
// slab: the tail slab is sized by the append that creates it
// (4KiB for small appends, 16KiB medium, 64KiB only when at least
// 32KiB remains to append in this call).
//
// Consumed prefix slabs are unlinked by retrieve() once their
// in-flight count is zero. A slab's in-flight count is incremented
// via pinSlices() before its bytes go to an asynchronous kernel
// send (MSG_ZEROCOPY or io_uring SEND/SEND_ZC) and decremented via
// unpinSlices() on completion; synchronous sends (write/writev/
// SSL_write) copy out before returning and never pin. The tail
// slab is always retained (even when fully consumed) so appends
// can keep filling it; only slabs strictly before the read cursor
// (or before the retained tail) are unlinked.
class MemBufferNode : public BufferNode
{
  public:
    MemBufferNode() = default;
    ~MemBufferNode() override
    {
        unlinkAllSlabs();
    }

    void getData(const char *&data, size_t &len) override
    {
        if (totalReadable_ == 0 || headSlab_ == nullptr)
        {
            data = nullptr;
            len = 0;
            return;
        }
        data = headSlab_->storage.get() + headOffset_;
        len = headSlab_->used - headOffset_;
    }
    size_t fillSlices(IoSlice *out, size_t limit) override
    {
        if (out == nullptr || limit == 0)
            return 0;
        size_t count = 0;
        bool first = true;
        for (auto slab = headSlab_; slab != nullptr && count < limit;
             slab = slab->next)
        {
            const size_t begin = first ? headOffset_ : 0;
            first = false;
            if (slab->used > begin)
            {
                out[count++] = IoSlice{slab->storage.get() + begin,
                                       slab->used - begin};
            }
        }
        return count;
    }
    // Compatibility override (allocating snapshot) for callers
    // outside this partition; hot paths use fillSlices().
    std::vector<IoSlice> getSlices() override
    {
        std::vector<IoSlice> slices;
        bool first = true;
        for (auto slab = headSlab_; slab != nullptr; slab = slab->next)
        {
            const size_t begin = first ? headOffset_ : 0;
            first = false;
            if (slab->used > begin)
            {
                slices.push_back(IoSlice{slab->storage.get() + begin,
                                         slab->used - begin});
            }
        }
        return slices;
    }
    void pinSlices(const IoSlice *slices, size_t count) override
    {
        adjustInflight(slices, count, 1);
    }
    void unpinSlices(const IoSlice *slices, size_t count) override
    {
        adjustInflight(slices, count, -1);
        unlinkConsumedPrefix();
    }
    void retrieve(size_t len) override
    {
        size_t drop = (std::min)(len, totalReadable_);
        totalReadable_ -= drop;
        while (drop > 0 && headSlab_ != nullptr)
        {
            const size_t available = headSlab_->used - headOffset_;
            if (drop < available)
            {
                headOffset_ += drop;
                drop = 0;
            }
            else
            {
                drop -= available;
                headSlab_ = headSlab_->next;
                headOffset_ = 0;
            }
        }
        unlinkConsumedPrefix();
    }
    long long remainingBytes() const override
    {
        if (isDone_)
            return 0;
        return static_cast<long long>(totalReadable_);
    }
    void append(const char *data, size_t len) override
    {
        while (len > 0)
        {
            if (tailSlab_ == nullptr ||
                tailSlab_->used >= tailSlab_->capacity)
            {
                auto slab = std::make_shared<Slab>(pickSlabCapacity(len));
                if (tailSlab_ != nullptr)
                    tailSlab_->next = slab;
                else
                    firstSlab_ = slab;
                tailSlab_ = slab;
                retainedBytes_ += slab->capacity;
            }
            if (headSlab_ == nullptr)
            {
                // Fully consumed chain: the read cursor sits at the
                // fill end of the tail slab.
                headSlab_ = tailSlab_;
                headOffset_ = tailSlab_->used;
            }
            const size_t space = tailSlab_->capacity - tailSlab_->used;
            const size_t take = (std::min)(space, len);
            std::memcpy(tailSlab_->storage.get() + tailSlab_->used,
                        data,
                        take);
            tailSlab_->used += take;
            totalReadable_ += take;
            data += take;
            len -= take;
        }
    }
    size_t capacityBytes() const override
    {
        return retainedBytes_;
    }
    void prepareForReuse() override
    {
        BufferNode::prepareForReuse();
        unlinkAllSlabs();
        headOffset_ = 0;
        totalReadable_ = 0;
    }

  private:
    static constexpr size_t kSmallSlabSize = 4 * 1024;
    static constexpr size_t kMediumSlabSize = 16 * 1024;
    static constexpr size_t kLargeSlabSize = 64 * 1024;
    static size_t pickSlabCapacity(size_t remainingAppend)
    {
        if (remainingAppend >= 32 * 1024)
            return kLargeSlabSize;
        if (remainingAppend >= 4096)
            return kMediumSlabSize;
        return kSmallSlabSize;
    }
    struct Slab
    {
        explicit Slab(size_t cap)
            : capacity(cap), storage(new char[cap])
        {
        }
        size_t capacity;
        std::unique_ptr<char[]> storage;
        size_t used{0};
        // Outstanding asynchronous kernel sends referencing bytes
        // in this slab; the slab may only be unlinked at zero.
        size_t inflight{0};
        std::shared_ptr<Slab> next;
    };
    Slab *findSlab(const char *ptr)
    {
        for (auto slab = firstSlab_; slab != nullptr; slab = slab->next)
        {
            const char *begin = slab->storage.get();
            if (ptr >= begin && ptr < begin + slab->capacity)
                return slab.get();
        }
        return nullptr;
    }
    void adjustInflight(const IoSlice *slices, size_t count, int delta)
    {
        if (slices == nullptr)
            return;
        for (size_t i = 0; i < count; ++i)
        {
            if (slices[i].data == nullptr || slices[i].size == 0)
                continue;
            Slab *slab = findSlab(static_cast<const char *>(slices[i].data));
            if (slab == nullptr)
                continue;
            if (delta > 0)
                ++slab->inflight;
            else if (slab->inflight > 0)
                --slab->inflight;
        }
    }
    // Iteratively detach and drop prefix slabs that are fully
    // consumed and not in flight. One slab at a time so destruction
    // never recurses down the shared_ptr chain.
    void unlinkConsumedPrefix()
    {
        while (firstSlab_ != nullptr && firstSlab_ != headSlab_ &&
               firstSlab_ != tailSlab_ && firstSlab_->inflight == 0)
        {
            auto old = firstSlab_;
            firstSlab_ = old->next;
            old->next.reset();
            retainedBytes_ -= old->capacity;
        }
    }
    void unlinkAllSlabs()
    {
        while (firstSlab_ != nullptr)
        {
            auto old = firstSlab_;
            firstSlab_ = old->next;
            old->next.reset();
        }
        headSlab_.reset();
        tailSlab_.reset();
        retainedBytes_ = 0;
    }
    std::shared_ptr<Slab> firstSlab_;
    std::shared_ptr<Slab> headSlab_;
    std::shared_ptr<Slab> tailSlab_;
    size_t headOffset_{0};
    size_t totalReadable_{0};
    size_t retainedBytes_{0};
};
BufferNodePtr BufferNode::newMemBufferNode()
{
    return std::make_shared<MemBufferNode>();
}
}

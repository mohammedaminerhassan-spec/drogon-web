#include <trantor/net/inner/BufferNode.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace trantor
{
// Slab-backed memory node. Appends only ever fill the tail slab or
// link a fresh slab, so the storage (and therefore the address) of
// bytes already handed to the kernel -- MSG_ZEROCOPY or io_uring --
// never moves. Consumed slabs are retained in the chain (retrieve()
// only advances the read cursor) until prepareForReuse() drops the
// whole chain, which is exactly the lifetime the old contiguous
// MsgBuffer provided: pending lists pin the node, and the node pins
// every slab it ever allocated.
class MemBufferNode : public BufferNode
{
  public:
    MemBufferNode() = default;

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
            if (tailSlab_ == nullptr || tailSlab_->used >= kSlabSize)
            {
                auto slab = std::make_shared<Slab>();
                if (tailSlab_ != nullptr)
                    tailSlab_->next = slab;
                else
                    firstSlab_ = slab;
                tailSlab_ = slab;
                ++retainedSlabCount_;
            }
            if (headSlab_ == nullptr)
            {
                // Fully consumed chain: the read cursor sits at the
                // fill end of the tail slab.
                headSlab_ = tailSlab_;
                headOffset_ = tailSlab_->used;
            }
            const size_t space = kSlabSize - tailSlab_->used;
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
        return retainedSlabCount_ * kSlabSize;
    }
    void prepareForReuse() override
    {
        BufferNode::prepareForReuse();
        firstSlab_.reset();
        headSlab_.reset();
        tailSlab_.reset();
        headOffset_ = 0;
        totalReadable_ = 0;
        retainedSlabCount_ = 0;
    }

  private:
    static constexpr size_t kSlabSize = 64 * 1024;
    struct Slab
    {
        std::unique_ptr<char[]> storage{new char[kSlabSize]};
        size_t used{0};
        std::shared_ptr<Slab> next;
    };
    std::shared_ptr<Slab> firstSlab_;
    std::shared_ptr<Slab> headSlab_;
    std::shared_ptr<Slab> tailSlab_;
    size_t headOffset_{0};
    size_t totalReadable_{0};
    size_t retainedSlabCount_{0};
};
BufferNodePtr BufferNode::newMemBufferNode()
{
    return std::make_shared<MemBufferNode>();
}
}

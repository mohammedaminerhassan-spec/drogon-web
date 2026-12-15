#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <vector>
#include <memory>
#include <type_traits>
#include <mutex>

namespace ultrantor
{
template <typename T>
class ObjectPool : public NonCopyable,
                   public std::enable_shared_from_this<ObjectPool<T>>
{
  public:
    // Pooled (idle) objects are owned by the pool; checked-out
    // objects are deleted by their deleter once the pool is gone.
    ~ObjectPool()
    {
        for (T *ptr : objs_)
            delete ptr;
    }

    std::shared_ptr<T> getObject()
    {
        static_assert(!std::is_pointer<T>::value,
                      "The parameter type of the ObjectPool template can't be "
                      "pointer type");
        T *p{nullptr};
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (!objs_.empty())
            {
                p = objs_.back();
                objs_.pop_back();
            }
        }

        if (p == nullptr)
        {
            p = new T;
        }

        assert(p);
        std::weak_ptr<ObjectPool<T>> weakPtr = this->shared_from_this();
        auto obj = std::shared_ptr<T>(p, [weakPtr](T *ptr) {
            auto self = weakPtr.lock();
            if (self)
            {
                std::lock_guard<std::mutex> lock(self->mtx_);
                if (self->objs_.size() < kMaxPooledObjects)
                {
                    self->objs_.push_back(ptr);
                    return;
                }
            }
            delete ptr;
        });
        return obj;
    }

  private:
    static constexpr size_t kMaxPooledObjects = 32;
    std::vector<T *> objs_;
    std::mutex mtx_;
};
}
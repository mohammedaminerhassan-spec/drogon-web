#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <vector>
#include <memory>
#include <new>
#include <type_traits>
#include <mutex>

namespace ultrantor
{
template <typename T>
class ObjectPool : public NonCopyable,
                   public std::enable_shared_from_this<ObjectPool<T>>
{
  public:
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
        bool recycled{false};
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (!objs_.empty())
            {
                p = objs_.back();
                objs_.pop_back();
                recycled = true;
            }
        }

        if (recycled)
        {
            // A pooled object carries stale state from its previous user.
            // Reconstruct (outside the lock, so a slow or re-entrant T
            // constructor cannot deadlock the pool) and hand out a freshly
            // constructed object.
            p->~T();
            new (p) T();
        }
        else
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
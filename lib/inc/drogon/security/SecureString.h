#pragma once

#include <drogon/security/Crypto.h>

#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace drogon
{
namespace security
{

// Owning holder for secret bytes that wipes its buffer on destruction,
// on clear, and before releasing storage on assignment. It is move-only
// so secret material is never silently duplicated by a copy. There is
// deliberately no implicit conversion to std::string and no stream
// insertion operator: callers must name the copy explicitly through
// toStdString(), which keeps accidental logging of contents unlikely.
// Allocation failure throws std::bad_alloc, as with std::string. Error
// messages never contain secret contents.
class SecureString
{
  public:
    SecureString() noexcept = default;

    explicit SecureString(std::string_view bytes)
    {
        if (!bytes.empty())
        {
            data_ = new char[bytes.size()];
            capacity_ = bytes.size();
            size_ = bytes.size();
            copyBytes(bytes);
        }
    }

    ~SecureString()
    {
        release();
    }

    SecureString(const SecureString &) = delete;
    SecureString &operator=(const SecureString &) = delete;

    SecureString(SecureString &&other) noexcept
        : data_(other.data_), size_(other.size_), capacity_(other.capacity_)
    {
        other.data_ = nullptr;
        other.size_ = 0;
        other.capacity_ = 0;
    }

    SecureString &operator=(SecureString &&other) noexcept
    {
        if (this != &other)
        {
            release();
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            other.data_ = nullptr;
            other.size_ = 0;
            other.capacity_ = 0;
        }
        return *this;
    }

    SecureString &operator=(std::string_view bytes)
    {
        // Allocate and copy first so a failed allocation leaves the
        // current contents intact and self-assignment from view() is
        // safe.
        char *next = nullptr;
        if (!bytes.empty())
        {
            next = new char[bytes.size()];
            for (std::size_t i = 0; i < bytes.size(); ++i)
            {
                next[i] = bytes[i];
            }
        }
        release();
        data_ = next;
        capacity_ = bytes.size();
        size_ = bytes.size();
        return *this;
    }

    static SecureString randomBytes(std::size_t byteCount)
    {
        SecureString out;
        if (byteCount != 0)
        {
            out.data_ = new char[byteCount];
            out.capacity_ = byteCount;
            out.size_ = byteCount;
            if (!secureRandomBytes(out.data_, byteCount))
            {
                out.release();
                throw std::runtime_error(
                    "SecureString: failed to generate random bytes");
            }
        }
        return out;
    }

    std::string_view view() const noexcept
    {
        return data_ == nullptr ? std::string_view()
                                : std::string_view(data_, size_);
    }

    const char *data() const noexcept
    {
        return data_ == nullptr ? "" : data_;
    }

    std::size_t size() const noexcept
    {
        return size_;
    }

    bool empty() const noexcept
    {
        return size_ == 0;
    }

    explicit operator bool() const noexcept
    {
        return size_ != 0;
    }

    bool equals(std::string_view other) const noexcept
    {
        return constantTimeEqual(view(), other);
    }

    // Wipes the stored bytes and drops the logical size. The zeroed
    // capacity is retained for reuse.
    void clear() noexcept
    {
        wipeCapacity();
        size_ = 0;
    }

    std::string toStdString() const
    {
        return std::string(view());
    }

  private:
    void copyBytes(std::string_view bytes) noexcept
    {
        for (std::size_t i = 0; i < bytes.size(); ++i)
        {
            data_[i] = bytes[i];
        }
    }

    void wipeCapacity() noexcept
    {
        if (data_ != nullptr)
        {
            volatile unsigned char *bytes =
                reinterpret_cast<volatile unsigned char *>(data_);
            for (std::size_t i = 0; i < capacity_; ++i)
            {
                bytes[i] = 0;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
    }

    void release() noexcept
    {
        wipeCapacity();
        delete[] data_;
        data_ = nullptr;
        size_ = 0;
        capacity_ = 0;
    }

    char *data_{nullptr};
    std::size_t size_{0};
    std::size_t capacity_{0};
};

// Zeroes the live bytes of a plain string and then clears it. The
// capacity is retained but zeroed, which is the best a caller can do
// for a std::string it did not allocate with a wiping allocator. Used
// to scrub short-lived plain copies after wrapping them in
// SecureString.
inline void wipeStdString(std::string &value) noexcept
{
    if (!value.empty())
    {
        volatile unsigned char *bytes =
            reinterpret_cast<volatile unsigned char *>(value.data());
        for (std::size_t i = 0; i < value.size(); ++i)
        {
            bytes[i] = 0;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    value.clear();
}

}
}

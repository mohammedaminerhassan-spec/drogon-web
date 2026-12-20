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

/// Owns a secret byte buffer that is zeroized on destruction/clear.
///
/// The owned buffer is always NUL-terminated (the terminator is not part of
/// size()/view()), so data() is safe to pass to C APIs expecting a C string.
/// Copies of the underlying bytes must go through toStdString()/view() and
/// the caller remains responsible for wiping those copies.
class SecureString
{
  public:
    SecureString() noexcept = default;

    explicit SecureString(std::string_view bytes)
    {
        if (!bytes.empty())
        {
            data_ = new char[bytes.size() + 1];
            capacity_ = bytes.size() + 1;
            size_ = bytes.size();
            copyBytes(bytes);
            data_[size_] = '\0';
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
        char *next = nullptr;
        if (!bytes.empty())
        {
            next = new char[bytes.size() + 1];
            for (std::size_t i = 0; i < bytes.size(); ++i)
            {
                next[i] = bytes[i];
            }
            next[bytes.size()] = '\0';
        }
        release();
        data_ = next;
        capacity_ = bytes.empty() ? 0 : bytes.size() + 1;
        size_ = bytes.size();
        return *this;
    }

    static SecureString randomBytes(std::size_t byteCount)
    {
        SecureString out;
        if (byteCount != 0)
        {
            out.data_ = new char[byteCount + 1];
            out.capacity_ = byteCount + 1;
            out.size_ = byteCount;
            if (!secureRandomBytes(out.data_, byteCount))
            {
                out.release();
                throw std::runtime_error(
                    "SecureString: failed to generate random bytes");
            }
            out.data_[byteCount] = '\0';
        }
        return out;
    }

    std::string_view view() const noexcept
    {
        return data_ == nullptr ? std::string_view()
                                : std::string_view(data_, size_);
    }

    /// Returns the buffer as a NUL-terminated C string ("" when empty).
    /// The terminator lives outside size()/view(); prefer view() unless a
    /// C API requires NUL termination.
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

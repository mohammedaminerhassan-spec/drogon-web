#pragma once

#include <drogon/exports.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace drogon
{
namespace security
{
class TenantContext
{
  public:
    static void set(std::string tenantId)
    {
        storage_ = std::move(tenantId);
    }

    static std::string_view currentId() noexcept
    {
        return storage_;
    }

    static void clear() noexcept
    {
        storage_.clear();
    }

    static bool hasTenant() noexcept
    {
        return !storage_.empty();
    }
    class Scope
    {
      public:
        explicit Scope(std::string tenantId) : previous_(storage_)
        {
            storage_ = std::move(tenantId);
        }

        ~Scope()
        {
            storage_.swap(previous_);
        }

        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
        Scope(Scope &&) = delete;
        Scope &operator=(Scope &&) = delete;

      private:
        std::string previous_;
    };
    static bool isValidTenantId(std::string_view tenantId) noexcept
    {
        if (tenantId.empty() || tenantId.size() > 64)
            return false;
        for (const char ch : tenantId)
        {
            const bool alnum = (ch >= 'A' && ch <= 'Z') ||
                               (ch >= 'a' && ch <= 'z') ||
                               (ch >= '0' && ch <= '9');
            if (!alnum && ch != '.' && ch != '_' && ch != '-')
                return false;
        }
        return true;
    }
    static std::string tenantPrefix()
    {
        if (storage_.empty())
            return std::string();
        std::string prefix;
        prefix.reserve(storage_.size() + 2);
        prefix.append("t:");
        prefix.append(storage_);
        prefix.push_back(':');
        return prefix;
    }
    static std::string scopedKey(std::string_view key)
    {
        if (storage_.empty())
            return std::string(key);
        std::string scoped;
        scoped.reserve(storage_.size() + key.size() + 2);
        scoped.append("t:");
        scoped.append(storage_);
        scoped.push_back(':');
        scoped.append(key);
        return scoped;
    }

    static std::string scopedKey(std::string_view tenantId,
                                 std::string_view key)
    {
        if (tenantId.empty())
            return std::string(key);
        std::string scoped;
        scoped.reserve(tenantId.size() + key.size() + 2);
        scoped.append("t:");
        scoped.append(tenantId);
        scoped.push_back(':');
        scoped.append(key);
        return scoped;
    }

    static std::optional<std::string> scopedKeyRequired(std::string_view key)
    {
        if (storage_.empty())
            return std::nullopt;
        return scopedKey(key);
    }

  private:
    inline static thread_local std::string storage_;
};

}
}

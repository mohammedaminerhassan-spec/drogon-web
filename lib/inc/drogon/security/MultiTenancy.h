#pragma once

#include <drogon/exports.h>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace drogon
{
namespace security
{
/// Thread-local tenant id context used for multi-tenancy key scoping.
///
/// Threading model: all state is thread_local. Code that sets the tenant
/// (filters, middleware, scopes) must restore or clear it on the *same*
/// thread; completing such work on a different thread would leave the
/// tenant id behind in that thread's context. Sample currentGeneration()
/// together with an id and re-check it with currentId(expectedGeneration)
/// before acting on a possibly stale value.
class TenantContext
{
  public:
    static void set(std::string tenantId)
    {
        storage_ = std::move(tenantId);
        bumpGeneration();
    }

    /// Returns the tenant id set on this thread, or an empty view if none
    /// is set.
    static std::string_view currentId() noexcept
    {
        return std::string_view(storage_);
    }

    /// Monotonic counter bumped by every set/clear/Scope change. Pair it
    /// with currentId(expectedGeneration) to detect changes since it was
    /// sampled.
    static uint64_t currentGeneration() noexcept
    {
        return generation_;
    }

    /// Returns the current tenant id only if the context generation has
    /// not changed since expectedGeneration was sampled; otherwise empty.
    static std::string_view currentId(uint64_t expectedGeneration) noexcept
    {
        return expectedGeneration == generation_
                   ? std::string_view(storage_)
                   : std::string_view();
    }

    static void clear() noexcept
    {
        storage_.clear();
        bumpGeneration();
    }

    static bool hasTenant() noexcept
    {
        return !currentId().empty();
    }
    class Scope
    {
      public:
        explicit Scope(std::string tenantId) : previous_(storage_)
        {
            storage_ = std::move(tenantId);
            bumpGeneration();
        }

        ~Scope()
        {
            storage_.swap(previous_);
            bumpGeneration();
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
        const std::string_view tenant = currentId();
        if (tenant.empty())
            return std::string();
        std::string prefix;
        prefix.reserve(tenant.size() + 2);
        prefix.append("t:");
        prefix.append(tenant);
        prefix.push_back(':');
        return prefix;
    }
    static std::string scopedKey(std::string_view key)
    {
        const std::string_view tenant = currentId();
        if (tenant.empty())
            return std::string(key);
        std::string scoped;
        scoped.reserve(tenant.size() + key.size() + 2);
        scoped.append("t:");
        scoped.append(tenant);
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
        if (currentId().empty())
            return std::nullopt;
        return scopedKey(key);
    }

  private:
    static void bumpGeneration() noexcept
    {
        ++generation_;
    }

    inline static thread_local std::string storage_;
    inline static thread_local uint64_t generation_{0};
};

}
}

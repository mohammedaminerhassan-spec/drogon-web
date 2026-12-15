#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace security
{

enum class AbacEffect
{
    Permit,
    Deny
};

enum class AbacCombiningAlgorithm
{
    DenyOverrides,
    PermitOverrides,
    FirstApplicable
};

enum class AbacConditionOp
{
    Equal,
    NotEqual,
    Contains,
    InSet,
    GreaterThan,
    GreaterThanOrEqual,
    LessThan,
    LessThanOrEqual,
    Exists
};

struct AbacCondition
{
    std::string path;
    AbacConditionOp op{AbacConditionOp::Equal};
    JsonValue operand;
};

struct AbacRule
{
    std::string id;
    AbacEffect effect{AbacEffect::Permit};
    std::vector<AbacCondition> conditions;
};

struct AbacPolicy
{
    AbacPolicy() = default;
    // Copy operations rebuild compiledConditionPaths against this
    // object's own condition path strings (the views would
    // otherwise dangle into the source). Move operations transfer
    // the underlying rule/condition buffers, keeping the views
    // valid.
    DROGON_EXPORT AbacPolicy(const AbacPolicy &other);
    DROGON_EXPORT AbacPolicy &operator=(const AbacPolicy &other);
    AbacPolicy(AbacPolicy &&) = default;
    AbacPolicy &operator=(AbacPolicy &&) = default;

    int64_t version{1};
    AbacCombiningAlgorithm combining{AbacCombiningAlgorithm::DenyOverrides};
    std::vector<AbacRule> rules;

    // Precompiled split condition paths, parallel to
    // rules[i].conditions[j], built at parse/load/reload time as
    // string_views into the stored AbacCondition::path strings so
    // evaluation allocates nothing per request. Empty (or
    // size-mismatched) for programmatically built policies that
    // were never compiled; evaluation then falls back to splitting
    // paths per request. Mutating rules or condition paths after
    // compilation requires recompiling (via AbacPolicyStore reload
    // or a fresh copy).
    std::vector<std::vector<std::vector<std::string_view>>>
        compiledConditionPaths;
};

struct AbacRequest
{
    JsonValue subject;
    JsonValue object;
    JsonValue environment;
};

struct AbacDecision
{
    enum class Effect
    {
        Permit,
        Deny
    };
    Effect effect{Effect::Deny};
    std::vector<std::string> matchedPermitRuleIds;
    std::vector<std::string> matchedDenyRuleIds;
    std::string reason;
    bool permitted() const noexcept
    {
        return effect == Effect::Permit;
    }
    explicit operator bool() const noexcept
    {
        return permitted();
    }
};
DROGON_EXPORT AbacRequest abacRequestFromClaims(
    const JsonValue &claims,
    JsonValue objectAttributes,
    JsonValue environmentAttributes);
DROGON_EXPORT AbacDecision evaluateAbacPolicy(
    const AbacPolicy &policy, const AbacRequest &request) noexcept;

DROGON_EXPORT bool validateAbacPolicy(const AbacPolicy &policy,
                                      std::string &errorOut) noexcept;
DROGON_EXPORT std::optional<AbacPolicy> parseAbacPolicy(
    const JsonValue &document, std::string &errorOut) noexcept;

DROGON_EXPORT std::string_view toString(AbacEffect effect) noexcept;
DROGON_EXPORT std::string_view toString(
    AbacCombiningAlgorithm combining) noexcept;
DROGON_EXPORT std::string_view toString(AbacConditionOp op) noexcept;
class DROGON_EXPORT AbacPolicyStore
{
  public:
    AbacPolicyStore();
    explicit AbacPolicyStore(AbacPolicy initialPolicy);
    AbacPolicyStore(const AbacPolicyStore &) = delete;
    AbacPolicyStore &operator=(const AbacPolicyStore &) = delete;

    std::shared_ptr<const AbacPolicy> snapshot() const;
    bool reload(AbacPolicy policy, std::string &errorOut) noexcept;
    bool reloadFromJson(const JsonValue &document,
                        std::string &errorOut) noexcept;
    AbacDecision evaluate(const AbacRequest &request) const noexcept;

  private:
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    std::atomic<std::shared_ptr<const AbacPolicy>> policy_;
#else
    mutable std::mutex mutex_;
    std::shared_ptr<const AbacPolicy> policy_;
#endif
};

}
}

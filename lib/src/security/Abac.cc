#include <drogon/security/Abac.h>
#include <cmath>
#include <limits>
#include <set>
#include <utility>

namespace drogon
{
namespace security
{
namespace
{

constexpr std::size_t kMaxRules = 1000;
constexpr std::size_t kMaxConditionsPerRule = 64;
constexpr std::size_t kMaxPathSegments = 8;
constexpr std::size_t kMaxOperandJsonBytes = 65536;

std::vector<std::string_view> splitPath(std::string_view path)
{
    std::vector<std::string_view> segments;
    std::size_t begin = 0;
    while (begin <= path.size())
    {
        const std::size_t dot = path.find('.', begin);
        segments.push_back(path.substr(
            begin, dot == std::string_view::npos ? std::string_view::npos
                                                 : dot - begin));
        if (dot == std::string_view::npos)
            break;
        begin = dot + 1;
    }
    return segments;
}

// Builds compiledConditionPaths for a policy about to be published
// (parse/load/reload) or copied. The string_views point into this
// policy object's AbacCondition::path strings; callers must
// compile after any mutation of rules/paths and before sharing.
void compileAbacPolicyPaths(AbacPolicy &policy)
{
    policy.compiledConditionPaths.clear();
    policy.compiledConditionPaths.reserve(policy.rules.size());
    for (const auto &rule : policy.rules)
    {
        std::vector<std::vector<std::string_view>> perRule;
        perRule.reserve(rule.conditions.size());
        for (const auto &condition : rule.conditions)
            perRule.push_back(splitPath(condition.path));
        policy.compiledConditionPaths.push_back(std::move(perRule));
    }
}

bool isRootSegment(std::string_view segment) noexcept
{
    return segment == "subject" || segment == "object" ||
           segment == "environment" || segment == "env";
}

bool parseArrayIndex(std::string_view segment, std::size_t &out) noexcept
{
    if (segment.empty() || segment.size() > 9)
        return false;
    std::size_t value = 0;
    for (const char ch : segment)
    {
        if (ch < '0' || ch > '9')
            return false;
        value = value * 10 + static_cast<std::size_t>(ch - '0');
    }
    out = value;
    return true;
}

const JsonValue *resolvePathSegment(const JsonValue *current,
                                    std::string_view segment) noexcept
{
    try
    {
        if (current == nullptr || segment.empty())
            return nullptr;
        if (current->isObject())
        {
            const auto &members = current->members();
            const auto found = members.find(std::string(segment));
            if (found == members.end())
                return nullptr;
            return &found->second;
        }
        if (current->isArray())
        {
            std::size_t index = 0;
            if (!parseArrayIndex(segment, index))
                return nullptr;
            const auto &elements = current->elements();
            if (index >= elements.size())
                return nullptr;
            return &elements[index];
        }
        return nullptr;
    }
    catch (...)
    {
        return nullptr;
    }
}

const JsonValue *resolveAttribute(
    const AbacRequest &request,
    const std::vector<std::string_view> &segments) noexcept
{
    if (segments.empty() || !isRootSegment(segments.front()))
        return nullptr;
    const JsonValue *current = nullptr;
    if (segments.front() == "subject")
        current = &request.subject;
    else if (segments.front() == "object")
        current = &request.object;
    else
        current = &request.environment;
    for (std::size_t i = 1; i < segments.size(); ++i)
    {
        current = resolvePathSegment(current, segments[i]);
        if (current == nullptr)
            return nullptr;
    }
    return current;
}

bool integralToInt64(const JsonValue &value, int64_t &out) noexcept
{
    if (value.type() == JsonValue::Type::Int)
    {
        out = value.asInt64();
        return true;
    }
    if (value.type() == JsonValue::Type::UInt)
    {
        const uint64_t raw = value.asUInt64();
        if (raw >
            static_cast<uint64_t>(
                (std::numeric_limits<int64_t>::max)()))
            return false;
        out = static_cast<int64_t>(raw);
        return true;
    }
    return false;
}

bool jsonValuesEqual(const JsonValue &lhs, const JsonValue &rhs) noexcept
{
    try
    {
        if (lhs.isIntegral() && rhs.isIntegral())
        {
            int64_t lhsInt = 0;
            int64_t rhsInt = 0;
            if (integralToInt64(lhs, lhsInt) &&
                integralToInt64(rhs, rhsInt))
                return lhsInt == rhsInt;
            if (lhs.type() == JsonValue::Type::UInt &&
                rhs.type() == JsonValue::Type::UInt)
                return lhs.asUInt64() == rhs.asUInt64();
            if (lhs.type() == JsonValue::Type::UInt &&
                rhs.type() == JsonValue::Type::Int)
                return rhs.asInt64() >= 0 &&
                       lhs.asUInt64() ==
                           static_cast<uint64_t>(rhs.asInt64());
            if (rhs.type() == JsonValue::Type::UInt &&
                lhs.type() == JsonValue::Type::Int)
                return lhs.asInt64() >= 0 &&
                       rhs.asUInt64() ==
                           static_cast<uint64_t>(lhs.asInt64());
            return false;
        }
        if (lhs.isNumeric() && rhs.isNumeric())
            return lhs.asDouble() == rhs.asDouble();
        if (lhs.isNumeric() != rhs.isNumeric())
            return false;
        return lhs == rhs;
    }
    catch (...)
    {
        return false;
    }
}

std::optional<int> jsonNumericCompare(const JsonValue &lhs,
                                      const JsonValue &rhs) noexcept
{
    try
    {
        if (!lhs.isNumeric() || !rhs.isNumeric())
            return std::nullopt;
        if (lhs.isIntegral() && rhs.isIntegral())
        {
            int64_t lhsInt = 0;
            int64_t rhsInt = 0;
            if (integralToInt64(lhs, lhsInt) &&
                integralToInt64(rhs, rhsInt))
            {
                if (lhsInt < rhsInt)
                    return -1;
                return lhsInt > rhsInt ? 1 : 0;
            }
        }
        const double lhsValue = lhs.asDouble();
        const double rhsValue = rhs.asDouble();
        if (std::isnan(lhsValue) || std::isnan(rhsValue))
            return std::nullopt;
        if (lhsValue < rhsValue)
            return -1;
        return lhsValue > rhsValue ? 1 : 0;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

bool evaluateCondition(const AbacRequest &request,
                       const AbacCondition &condition,
                       const std::vector<std::string_view> &segments) noexcept
{
    try
    {
        const JsonValue *attribute = resolveAttribute(request, segments);
        if (condition.op == AbacConditionOp::Exists)
        {
            if (condition.operand.isBool())
                return (attribute != nullptr) == condition.operand.asBool();
            return attribute != nullptr;
        }
        if (attribute == nullptr)
            return false;
        const JsonValue &operand = condition.operand;
        switch (condition.op)
        {
            case AbacConditionOp::Equal:
                return jsonValuesEqual(*attribute, operand);
            case AbacConditionOp::NotEqual:
                return !jsonValuesEqual(*attribute, operand);
            case AbacConditionOp::Contains:
            {
                if (attribute->isString() && operand.isString())
                {
                    return attribute->asStringView().find(
                               operand.asStringView()) !=
                           std::string_view::npos;
                }
                if (attribute->isArray())
                {
                    for (const JsonValue &element :
                         attribute->elements())
                    {
                        if (jsonValuesEqual(element, operand))
                            return true;
                    }
                }
                return false;
            }
            case AbacConditionOp::InSet:
            {
                if (!operand.isArray())
                    return false;
                for (const JsonValue &element : operand.elements())
                {
                    if (jsonValuesEqual(*attribute, element))
                        return true;
                }
                return false;
            }
            case AbacConditionOp::GreaterThan:
            case AbacConditionOp::GreaterThanOrEqual:
            case AbacConditionOp::LessThan:
            case AbacConditionOp::LessThanOrEqual:
            {
                const auto compared =
                    jsonNumericCompare(*attribute, operand);
                if (!compared)
                    return false;
                switch (condition.op)
                {
                    case AbacConditionOp::GreaterThan:
                        return *compared > 0;
                    case AbacConditionOp::GreaterThanOrEqual:
                        return *compared >= 0;
                    case AbacConditionOp::LessThan:
                        return *compared < 0;
                    default:
                        return *compared <= 0;
                }
            }
            case AbacConditionOp::Exists:
                return attribute != nullptr;
        }
        return false;
    }
    catch (...)
    {
        return false;
    }
}

bool ruleMatches(
    const AbacRequest &request,
    const AbacRule &rule,
    const std::vector<std::vector<std::string_view>> *compiledSegments) noexcept
{
    if (rule.conditions.empty())
    {
        return rule.effect == AbacEffect::Deny;
    }
    const bool useCompiled =
        compiledSegments != nullptr &&
        compiledSegments->size() == rule.conditions.size();
    for (std::size_t i = 0; i < rule.conditions.size(); ++i)
    {
        const AbacCondition &condition = rule.conditions[i];
        // Fallback for never-compiled policies: split per request
        // (allocation confined to this condition's scope).
        const std::vector<std::string_view> fallback;
        const std::vector<std::string_view> &segments =
            useCompiled ? (*compiledSegments)[i]
                        : fallback;
        if (!evaluateCondition(request, condition,
                               useCompiled ? segments
                                           : splitPath(condition.path)))
            return false;
    }
    return true;
}

std::optional<AbacConditionOp> conditionOpFromString(
    std::string_view name) noexcept
{
    if (name == "eq" || name == "equal" || name == "equals")
        return AbacConditionOp::Equal;
    if (name == "ne" || name == "not_equal" || name == "not-equal" ||
        name == "neq")
        return AbacConditionOp::NotEqual;
    if (name == "contains")
        return AbacConditionOp::Contains;
    if (name == "in" || name == "in_set" || name == "in-set")
        return AbacConditionOp::InSet;
    if (name == "gt" || name == "greater_than")
        return AbacConditionOp::GreaterThan;
    if (name == "ge" || name == "greater_than_or_equal")
        return AbacConditionOp::GreaterThanOrEqual;
    if (name == "lt" || name == "less_than")
        return AbacConditionOp::LessThan;
    if (name == "le" || name == "less_than_or_equal")
        return AbacConditionOp::LessThanOrEqual;
    if (name == "exists")
        return AbacConditionOp::Exists;
    return std::nullopt;
}

std::optional<AbacCombiningAlgorithm> combiningFromString(
    std::string_view name) noexcept
{
    if (name == "deny-overrides" || name == "deny_overrides")
        return AbacCombiningAlgorithm::DenyOverrides;
    if (name == "permit-overrides" || name == "permit_overrides")
        return AbacCombiningAlgorithm::PermitOverrides;
    if (name == "first-applicable" || name == "first_applicable")
        return AbacCombiningAlgorithm::FirstApplicable;
    return std::nullopt;
}

std::string jsonStringMember(const JsonValue &document, const char *name)
{
    if (!document.isObject() || !document.isMember(name))
        return std::string();
    const JsonValue &value = document[name];
    if (!value.isString())
        return std::string();
    return value.asString();
}

AbacDecision deniedDecision(std::string reason)
{
    AbacDecision decision;
    decision.effect = AbacDecision::Effect::Deny;
    decision.reason = std::move(reason);
    return decision;
}

}

AbacPolicy::AbacPolicy(const AbacPolicy &other)
    : version(other.version), combining(other.combining), rules(other.rules)
{
    // Rebuild views against this object's own path strings.
    compileAbacPolicyPaths(*this);
}

AbacPolicy &AbacPolicy::operator=(const AbacPolicy &other)
{
    if (this != &other)
    {
        version = other.version;
        combining = other.combining;
        rules = other.rules;
        compileAbacPolicyPaths(*this);
    }
    return *this;
}

std::string_view toString(AbacEffect effect) noexcept
{
    return effect == AbacEffect::Permit ? "permit" : "deny";
}

std::string_view toString(AbacCombiningAlgorithm combining) noexcept
{
    switch (combining)
    {
        case AbacCombiningAlgorithm::DenyOverrides:
            return "deny-overrides";
        case AbacCombiningAlgorithm::PermitOverrides:
            return "permit-overrides";
        case AbacCombiningAlgorithm::FirstApplicable:
            return "first-applicable";
    }
    return "deny-overrides";
}

std::string_view toString(AbacConditionOp op) noexcept
{
    switch (op)
    {
        case AbacConditionOp::Equal:
            return "eq";
        case AbacConditionOp::NotEqual:
            return "ne";
        case AbacConditionOp::Contains:
            return "contains";
        case AbacConditionOp::InSet:
            return "in";
        case AbacConditionOp::GreaterThan:
            return "gt";
        case AbacConditionOp::GreaterThanOrEqual:
            return "ge";
        case AbacConditionOp::LessThan:
            return "lt";
        case AbacConditionOp::LessThanOrEqual:
            return "le";
        case AbacConditionOp::Exists:
            return "exists";
    }
    return "eq";
}

AbacRequest abacRequestFromClaims(const JsonValue &claims,
                                 JsonValue objectAttributes,
                                 JsonValue environmentAttributes)
{
    AbacRequest request;
    request.subject = claims;
    request.object = std::move(objectAttributes);
    request.environment = std::move(environmentAttributes);
    return request;
}

AbacDecision evaluateAbacPolicy(const AbacPolicy &policy,
                                const AbacRequest &request) noexcept
{
    try
    {
        AbacDecision decision;
        // Precompiled segments are used only when they line up
        // exactly with the rules (published policies); otherwise
        // ruleMatches falls back to per-request splitting.
        const bool hasCompiled =
            policy.compiledConditionPaths.size() == policy.rules.size();
        auto compiledFor = [&policy, hasCompiled](
                               std::size_t index)
            -> const std::vector<std::vector<std::string_view>> * {
            return hasCompiled ? &policy.compiledConditionPaths[index]
                               : nullptr;
        };
        if (policy.combining == AbacCombiningAlgorithm::FirstApplicable)
        {
            for (std::size_t i = 0; i < policy.rules.size(); ++i)
            {
                const AbacRule &rule = policy.rules[i];
                if (!ruleMatches(request, rule, compiledFor(i)))
                    continue;
                if (rule.effect == AbacEffect::Deny)
                {
                    decision.effect = AbacDecision::Effect::Deny;
                    decision.matchedDenyRuleIds.push_back(rule.id);
                    decision.reason = "first-applicable deny rule matched";
                }
                else
                {
                    decision.effect = AbacDecision::Effect::Permit;
                    decision.matchedPermitRuleIds.push_back(rule.id);
                    decision.reason = "first-applicable permit rule matched";
                }
                return decision;
            }
            decision.reason = "no applicable rule";
            return decision;
        }
        for (std::size_t i = 0; i < policy.rules.size(); ++i)
        {
            const AbacRule &rule = policy.rules[i];
            if (!ruleMatches(request, rule, compiledFor(i)))
                continue;
            if (rule.effect == AbacEffect::Deny)
                decision.matchedDenyRuleIds.push_back(rule.id);
            else
                decision.matchedPermitRuleIds.push_back(rule.id);
        }
        if (policy.combining == AbacCombiningAlgorithm::PermitOverrides)
        {
            if (!decision.matchedPermitRuleIds.empty())
            {
                decision.effect = AbacDecision::Effect::Permit;
                decision.reason = "permit-overrides matched a permit rule";
            }
            else
            {
                decision.reason = "no applicable rule";
            }
            return decision;
        }
        if (!decision.matchedDenyRuleIds.empty())
        {
            decision.reason = "deny-overrides matched a deny rule";
            return decision;
        }
        if (!decision.matchedPermitRuleIds.empty())
        {
            decision.effect = AbacDecision::Effect::Permit;
            decision.reason = "deny-overrides matched a permit rule";
            return decision;
        }
        decision.reason = "no applicable rule";
        return decision;
    }
    catch (...)
    {
        return deniedDecision("policy evaluation failed");
    }
}

bool validateAbacPolicy(const AbacPolicy &policy,
                        std::string &errorOut) noexcept
{
    errorOut.clear();
    try
    {
        if (policy.rules.size() > kMaxRules)
        {
            errorOut = "policy has too many rules";
            return false;
        }
        std::set<std::string> ids;
        for (const AbacRule &rule : policy.rules)
        {
            if (rule.id.empty() || rule.id.size() > 128)
            {
                errorOut = "rule id is missing or too long";
                return false;
            }
            if (!ids.insert(rule.id).second)
            {
                errorOut = "rule id is duplicated";
                return false;
            }
            if (rule.conditions.size() > kMaxConditionsPerRule)
            {
                errorOut = "rule has too many conditions";
                return false;
            }
            if (rule.effect == AbacEffect::Permit && rule.conditions.empty())
            {
                errorOut =
                    "permit rule must have at least one condition";
                return false;
            }
            for (const AbacCondition &condition : rule.conditions)
            {
                const auto segments = splitPath(condition.path);
                if (segments.empty() || segments.size() > kMaxPathSegments ||
                    !isRootSegment(segments.front()))
                {
                    errorOut = "condition path root is not allowed";
                    return false;
                }
                bool pathOk = true;
                for (const std::string_view segment : segments)
                {
                    if (segment.empty() || segment.size() > 128)
                        pathOk = false;
                }
                if (!pathOk)
                {
                    errorOut = "condition path segment is malformed";
                    return false;
                }
                if (condition.operand.toJsonString().size() >
                    kMaxOperandJsonBytes)
                {
                    errorOut = "condition operand is too large";
                    return false;
                }
            }
        }
        return true;
    }
    catch (...)
    {
        errorOut = "policy validation failed";
        return false;
    }
}

std::optional<AbacPolicy> parseAbacPolicy(
    const JsonValue &document, std::string &errorOut) noexcept
{
    errorOut.clear();
    try
    {
        if (!document.isObject())
        {
            errorOut = "policy document must be an object";
            return std::nullopt;
        }
        AbacPolicy policy;
        if (document.isMember("version"))
        {
            const JsonValue &version = document["version"];
            if (!version.isIntegral())
            {
                errorOut = "policy version must be an integer";
                return std::nullopt;
            }
            policy.version =
                version.isInt64() ||
                        version.type() == JsonValue::Type::Int
                    ? version.asInt64()
                    : static_cast<int64_t>(version.asUInt64());
        }
        if (document.isMember("combining"))
        {
            const std::string combiningText =
                jsonStringMember(document, "combining");
            const auto combining = combiningFromString(combiningText);
            if (!combining)
            {
                errorOut = "policy combining algorithm is unknown";
                return std::nullopt;
            }
            policy.combining = *combining;
        }
        if (!document.isMember("rules") || !document["rules"].isArray())
        {
            errorOut = "policy rules must be an array";
            return std::nullopt;
        }
        for (const JsonValue &ruleValue : document["rules"].elements())
        {
            if (!ruleValue.isObject())
            {
                errorOut = "policy rule must be an object";
                return std::nullopt;
            }
            AbacRule rule;
            rule.id = jsonStringMember(ruleValue, "id");
            const std::string effectText =
                jsonStringMember(ruleValue, "effect");
            if (effectText == "permit")
                rule.effect = AbacEffect::Permit;
            else if (effectText == "deny")
                rule.effect = AbacEffect::Deny;
            else
            {
                errorOut = "policy rule effect is unknown";
                return std::nullopt;
            }
            if (ruleValue.isMember("conditions"))
            {
                if (!ruleValue["conditions"].isArray())
                {
                    errorOut = "policy conditions must be an array";
                    return std::nullopt;
                }
                for (const JsonValue &conditionValue :
                     ruleValue["conditions"].elements())
                {
                    if (!conditionValue.isObject())
                    {
                        errorOut = "policy condition must be an object";
                        return std::nullopt;
                    }
                    AbacCondition condition;
                    condition.path =
                        jsonStringMember(conditionValue, "path");
                    const auto op = conditionOpFromString(
                        jsonStringMember(conditionValue, "op"));
                    if (!op)
                    {
                        errorOut = "policy condition operator is unknown";
                        return std::nullopt;
                    }
                    condition.op = *op;
                    if (conditionValue.isMember("value"))
                        condition.operand = conditionValue["value"];
                    else if (condition.op == AbacConditionOp::Exists)
                        condition.operand = JsonValue(true);
                    else
                    {
                        errorOut = "policy condition value is missing";
                        return std::nullopt;
                    }
                    rule.conditions.push_back(std::move(condition));
                }
            }
            policy.rules.push_back(std::move(rule));
        }
        if (!validateAbacPolicy(policy, errorOut))
            return std::nullopt;
        compileAbacPolicyPaths(policy);
        return policy;
    }
    catch (...)
    {
        errorOut = "policy parsing failed";
        return std::nullopt;
    }
}

AbacPolicyStore::AbacPolicyStore()
    : policy_(std::make_shared<const AbacPolicy>())
{
}

AbacPolicyStore::AbacPolicyStore(AbacPolicy initialPolicy)
    : policy_(std::make_shared<const AbacPolicy>())
{
    std::string error;
    if (validateAbacPolicy(initialPolicy, error))
    {
        compileAbacPolicyPaths(initialPolicy);
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
        policy_.store(std::make_shared<const AbacPolicy>(
            std::move(initialPolicy)));
#else
        policy_ = std::make_shared<const AbacPolicy>(
            std::move(initialPolicy));
#endif
    }
}

std::shared_ptr<const AbacPolicy> AbacPolicyStore::snapshot() const
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return policy_.load();
#else
    std::lock_guard<std::mutex> lock(mutex_);
    return policy_;
#endif
}

bool AbacPolicyStore::reload(AbacPolicy policy,
                             std::string &errorOut) noexcept
{
    errorOut.clear();
    try
    {
        if (!validateAbacPolicy(policy, errorOut))
            return false;
        compileAbacPolicyPaths(policy);
        auto next = std::make_shared<const AbacPolicy>(
            std::move(policy));
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
        policy_.store(std::move(next));
#else
        std::lock_guard<std::mutex> lock(mutex_);
        policy_ = std::move(next);
#endif
        return true;
    }
    catch (...)
    {
        errorOut = "policy reload failed";
        return false;
    }
}

bool AbacPolicyStore::reloadFromJson(const JsonValue &document,
                                     std::string &errorOut) noexcept
{
    const auto policy = parseAbacPolicy(document, errorOut);
    if (!policy)
        return false;
    return reload(*policy, errorOut);
}

AbacDecision AbacPolicyStore::evaluate(
    const AbacRequest &request) const noexcept
{
    const auto snapshotCopy = snapshot();
    if (!snapshotCopy)
        return deniedDecision("no policy is loaded");
    return evaluateAbacPolicy(*snapshotCopy, request);
}

}
}

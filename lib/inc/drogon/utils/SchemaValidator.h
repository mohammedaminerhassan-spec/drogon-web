#pragma once

#include <drogon/JsonValue.h>

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace drogon
{

// SchemaValidator performs declarative validation over JsonValue.
//
// A Rule describes one JSON node. Validation walks the value and the rule
// in parallel and collects every violation it finds (except that a type
// mismatch stops descent into that node, avoiding cascade errors).
//
// Rule semantics:
// - type: Any accepts every JSON type. Int accepts integral values. Double
//   and Number accept any numeric value (integers included). All other
//   types require an exact type match.
// - minimum / maximum: inclusive numeric bounds, compared as long double
//   so 64-bit integers do not lose the comparison to double rounding for
//   values near 2^63.
// - minLength / maxLength: for strings this is the byte length of the
//   string value (not a Unicode code point count); for arrays it is the
//   element count. Ignored for other types.
// - pattern: ECMAScript regular expression applied with std::regex_match
//   (the whole string must match) to string values. An invalid pattern is
//   reported as a validation error at that path.
// - enumValues: when set, the value must equal one entry (JsonValue
//   equality).
// - fields: object member rules. A member whose rule has required=true
//   must be present. Present members are validated recursively.
// - additionalFieldsAllowed: when false, any object member without a rule
//   in fields is an error.
// - items: when set on an array rule, every element is validated against
//   the rule.
//
// Paths in errors use "$" for the root, ".name" for object members, and
// "[index]" for array elements, for example "$.user.tags[2]".
struct SchemaValidator
{
    enum class Type
    {
        Any,
        Null,
        Bool,
        Int,
        UInt,
        Double,
        Number,
        String,
        Array,
        Object
    };

    struct Rule
    {
        Type type{Type::Any};
        bool required{false};
        std::optional<double> minimum;
        std::optional<double> maximum;
        std::optional<std::size_t> minLength;
        std::optional<std::size_t> maxLength;
        std::optional<std::string> pattern;
        std::optional<std::vector<JsonValue>> enumValues;
        std::map<std::string, Rule> fields;
        bool additionalFieldsAllowed{true};
        std::shared_ptr<Rule> items;
    };

    struct Error
    {
        std::string path;
        std::string message;
    };

    // Returns all violations; an empty result means the value is valid.
    static std::vector<Error> validate(const JsonValue &value, const Rule &rule)
    {
        std::vector<Error> errors;
        validateNode(value, rule, "$", errors);
        return errors;
    }

    static bool isValid(const JsonValue &value, const Rule &rule)
    {
        return validate(value, rule).empty();
    }

  private:
    static bool typeMatches(const JsonValue &value, Type type)
    {
        switch (type)
        {
            case Type::Any:
                return true;
            case Type::Null:
                return value.isNull();
            case Type::Bool:
                return value.isBool();
            case Type::Int:
                return value.isIntegral();
            case Type::UInt:
                return value.isUInt64() || value.isUInt() ||
                       (value.isInt64() && value.asInt64() >= 0);
            case Type::Double:
            case Type::Number:
                return value.isNumeric();
            case Type::String:
                return value.isString();
            case Type::Array:
                return value.isArray();
            case Type::Object:
                return value.isObject();
        }
        return true;
    }

    static long double numericValue(const JsonValue &value)
    {
        if (value.isUInt64())
            return static_cast<long double>(value.asUInt64());
        if (value.isInt64())
            return static_cast<long double>(value.asInt64());
        return static_cast<long double>(value.asDouble());
    }

    static void addError(std::vector<Error> &errors,
                         const std::string &path,
                         const std::string &message)
    {
        errors.push_back(Error{path, message});
    }

    static void validateNode(const JsonValue &value,
                             const Rule &rule,
                             const std::string &path,
                             std::vector<Error> &errors)
    {
        if (!typeMatches(value, rule.type))
        {
            addError(errors, path, "type mismatch");
            return;
        }

        if (rule.enumValues.has_value())
        {
            bool found = false;
            for (const auto &candidate : *rule.enumValues)
            {
                if (value == candidate)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
                addError(errors, path, "value is not in the allowed enum");
        }

        if (value.isNumeric() &&
            (rule.minimum.has_value() || rule.maximum.has_value()))
        {
            const long double number = numericValue(value);
            if (rule.minimum.has_value() &&
                number < static_cast<long double>(*rule.minimum))
            {
                addError(errors, path, "value is below the minimum");
            }
            if (rule.maximum.has_value() &&
                number > static_cast<long double>(*rule.maximum))
            {
                addError(errors, path, "value is above the maximum");
            }
        }

        if (value.isString())
        {
            // Length checks read the stored size directly. The string
            // copy through asString() is only needed for the pattern
            // match below, so it is deferred until a pattern applies.
            const std::size_t textSize = value.size();
            if (rule.minLength.has_value() &&
                textSize < *rule.minLength)
            {
                addError(errors, path, "string is shorter than minLength");
            }
            if (rule.maxLength.has_value() &&
                textSize > *rule.maxLength)
            {
                addError(errors, path, "string is longer than maxLength");
            }
            if (rule.pattern.has_value())
            {
                try
                {
                    const std::string text = value.asString();
                    // Cache compiled patterns per thread: a rule with a
                    // pattern may validate many string nodes, and
                    // compiling the expression per node dominated the
                    // cost. The cache is bounded and cleared when full,
                    // so a miss only recompiles. An invalid pattern
                    // throws during try_emplace without being stored,
                    // which keeps the error reported below unchanged.
                    thread_local std::map<std::string, std::regex>
                        patternCache;
                    auto cacheIt = patternCache.find(*rule.pattern);
                    if (cacheIt == patternCache.end())
                    {
                        if (patternCache.size() >= 64)
                        {
                            patternCache.clear();
                        }
                        cacheIt = patternCache
                                      .try_emplace(*rule.pattern,
                                                   *rule.pattern)
                                      .first;
                    }
                    if (!std::regex_match(text, cacheIt->second))
                    {
                        addError(errors, path, "string does not match pattern");
                    }
                }
                catch (const std::regex_error &)
                {
                    addError(errors, path, "invalid pattern in schema rule");
                }
            }
        }

        if (value.isArray())
        {
            if (rule.minLength.has_value() &&
                value.size() < *rule.minLength)
            {
                addError(errors, path, "array has fewer than minLength elements");
            }
            if (rule.maxLength.has_value() &&
                value.size() > *rule.maxLength)
            {
                addError(errors, path, "array has more than maxLength elements");
            }
            if (rule.items)
            {
                const auto &elements = value.elements();
                for (std::size_t index = 0; index < elements.size(); ++index)
                {
                    validateNode(elements[index],
                                 *rule.items,
                                 path + "[" + std::to_string(index) + "]",
                                 errors);
                }
            }
        }

        if (value.isObject())
        {
            const auto &members = value.members();
            for (const auto &entry : rule.fields)
            {
                const std::string childPath = path + "." + entry.first;
                if (!value.isMember(entry.first))
                {
                    if (entry.second.required)
                    {
                        addError(errors,
                                 childPath,
                                 "required member is missing");
                    }
                    continue;
                }
                validateNode(members.at(entry.first),
                             entry.second,
                             childPath,
                             errors);
            }
            if (!rule.additionalFieldsAllowed)
            {
                for (const auto &member : members)
                {
                    if (rule.fields.find(member.first) == rule.fields.end())
                    {
                        addError(errors,
                                 path + "." + member.first,
                                 "additional member is not allowed");
                    }
                }
            }
        }
    }
};

using SchemaRule = SchemaValidator::Rule;
using SchemaError = SchemaValidator::Error;

}  // namespace drogon

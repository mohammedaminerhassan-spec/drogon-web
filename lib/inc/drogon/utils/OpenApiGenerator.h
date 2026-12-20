#pragma once
#include <drogon/JsonValue.h>
#include <drogon/utils/SchemaValidator.h>

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace utils
{

struct OpenApiRoute
{
    std::string method;
    std::string path;
    std::string summary;
    std::vector<std::string> tags;
    std::optional<SchemaValidator::Rule> requestBody;
    std::optional<SchemaValidator::Rule> responseBody;
    bool requiresAuth{false};
};

class OpenApiGenerator
{
  public:
    OpenApiGenerator(std::string title, std::string version)
        : title_(std::move(title)), version_(std::move(version))
    {
    }

    void addRoute(OpenApiRoute route)
    {
        routes_.push_back(std::move(route));
    }

    std::size_t routeCount() const
    {
        return routes_.size();
    }
    // `depth` guards against cyclic or pathologically deep Rule graphs
    // (e.g., rule->items pointing back at the rule, or a field cycle):
    // without the limit the recursion would run until the stack overflows.
    // Beyond kMaxSchemaDepth, nested items/properties are omitted, which
    // yields a truncated-but-valid schema and breaks the cycle. Additive
    // defaulted parameter; existing single-argument calls are unaffected.
    static JsonValue schemaFromRule(const SchemaValidator::Rule &rule,
                                    int depth = 0)
    {
        constexpr int kMaxSchemaDepth = 32;
        JsonValue schema(JsonValue::Type::Object);
        const char *typeName = nullptr;
        switch (rule.type)
        {
            case SchemaValidator::Type::Null:
                typeName = "null";
                break;
            case SchemaValidator::Type::Bool:
                typeName = "boolean";
                break;
            case SchemaValidator::Type::Int:
            case SchemaValidator::Type::UInt:
                typeName = "integer";
                break;
            case SchemaValidator::Type::Double:
            case SchemaValidator::Type::Number:
                typeName = "number";
                break;
            case SchemaValidator::Type::String:
                typeName = "string";
                break;
            case SchemaValidator::Type::Array:
                typeName = "array";
                break;
            case SchemaValidator::Type::Object:
                typeName = "object";
                break;
            case SchemaValidator::Type::Any:
                typeName = nullptr;
                break;
        }
        if (typeName != nullptr)
            schema["type"] = JsonValue(typeName);
        if (rule.minimum.has_value())
            schema["minimum"] = JsonValue(*rule.minimum);
        if (rule.maximum.has_value())
            schema["maximum"] = JsonValue(*rule.maximum);
        if (rule.minLength.has_value())
            schema["minLength"] =
                JsonValue(static_cast<int64_t>(*rule.minLength));
        if (rule.maxLength.has_value())
            schema["maxLength"] =
                JsonValue(static_cast<int64_t>(*rule.maxLength));
        if (rule.pattern.has_value())
            schema["pattern"] = JsonValue(*rule.pattern);
        if (rule.enumValues.has_value())
        {
            JsonValue values(JsonValue::Type::Array);
            for (const auto &value : *rule.enumValues)
                values.append(value);
            schema["enum"] = std::move(values);
        }
        if (rule.type == SchemaValidator::Type::Array && rule.items &&
            depth < kMaxSchemaDepth)
            schema["items"] = schemaFromRule(*rule.items, depth + 1);
        if (rule.type == SchemaValidator::Type::Object &&
            depth < kMaxSchemaDepth)
        {
            JsonValue properties(JsonValue::Type::Object);
            JsonValue required(JsonValue::Type::Array);
            for (const auto &field : rule.fields)
            {
                properties[field.first] =
                    schemaFromRule(field.second, depth + 1);
                if (field.second.required)
                    required.append(JsonValue(field.first));
            }
            if (!rule.fields.empty())
            {
                schema["properties"] = std::move(properties);
                if (!required.empty())
                    schema["required"] = std::move(required);
                schema["additionalProperties"] =
                    JsonValue(!rule.additionalFieldsAllowed);
            }
        }
        return schema;
    }

    JsonValue toJson() const
    {
        JsonValue root(JsonValue::Type::Object);
        root["openapi"] = JsonValue("3.1.0");
        JsonValue info(JsonValue::Type::Object);
        info["title"] = JsonValue(title_);
        info["version"] = JsonValue(version_);
        root["info"] = std::move(info);

        JsonValue paths(JsonValue::Type::Object);
        bool anyAuth = false;
        for (const auto &route : routes_)
        {
            std::string method = route.method;
            for (char &ch : method)
            {
                if (ch >= 'A' && ch <= 'Z')
                    ch = static_cast<char>(ch - 'A' + 'a');
            }
            JsonValue operation(JsonValue::Type::Object);
            if (!route.summary.empty())
                operation["summary"] = JsonValue(route.summary);
            if (!route.tags.empty())
            {
                JsonValue tags(JsonValue::Type::Array);
                for (const auto &tag : route.tags)
                    tags.append(JsonValue(tag));
                operation["tags"] = std::move(tags);
            }
            if (route.requestBody.has_value())
            {
                JsonValue requestBody(JsonValue::Type::Object);
                requestBody["required"] = JsonValue(true);
                JsonValue content(JsonValue::Type::Object);
                JsonValue mediaType(JsonValue::Type::Object);
                mediaType["schema"] =
                    schemaFromRule(*route.requestBody);
                content["application/json"] = std::move(mediaType);
                requestBody["content"] = std::move(content);
                operation["requestBody"] = std::move(requestBody);
            }
            JsonValue responses(JsonValue::Type::Object);
            JsonValue ok(JsonValue::Type::Object);
            ok["description"] = JsonValue("OK");
            if (route.responseBody.has_value())
            {
                JsonValue content(JsonValue::Type::Object);
                JsonValue mediaType(JsonValue::Type::Object);
                mediaType["schema"] =
                    schemaFromRule(*route.responseBody);
                content["application/json"] = std::move(mediaType);
                ok["content"] = std::move(content);
            }
            responses["200"] = std::move(ok);
            operation["responses"] = std::move(responses);
            if (route.requiresAuth)
            {
                anyAuth = true;
                JsonValue security(JsonValue::Type::Array);
                JsonValue requirement(JsonValue::Type::Object);
                JsonValue scopes(JsonValue::Type::Array);
                requirement["bearerAuth"] = std::move(scopes);
                security.append(std::move(requirement));
                operation["security"] = std::move(security);
            }
            if (!paths.isMember(route.path))
                paths[route.path] = JsonValue(JsonValue::Type::Object);
            paths[route.path][method] = std::move(operation);
        }
        root["paths"] = std::move(paths);
        if (anyAuth)
        {
            JsonValue components(JsonValue::Type::Object);
            JsonValue schemes(JsonValue::Type::Object);
            JsonValue bearer(JsonValue::Type::Object);
            bearer["type"] = JsonValue("http");
            bearer["scheme"] = JsonValue("bearer");
            bearer["bearerFormat"] = JsonValue("JWT");
            schemes["bearerAuth"] = std::move(bearer);
            components["securitySchemes"] = std::move(schemes);
            root["components"] = std::move(components);
        }
        return root;
    }

    std::string toJsonString() const
    {
        return toJson().toJsonString();
    }

  private:
    std::string title_;
    std::string version_;
    std::vector<OpenApiRoute> routes_;
};

}
}

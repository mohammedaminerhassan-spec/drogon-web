#pragma once

#include <drogon/exports.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/JsonValue.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#endif

namespace drogon
{
namespace graphql
{
enum class GraphQLOperationKind
{
    Query,
    Mutation
};
struct GraphQLContext
{
    HttpRequestPtr request;
    GraphQLOperationKind operationKind{GraphQLOperationKind::Query};
    std::string_view operationName{};
    const void *userData{nullptr};
};
using GraphQLResolver = std::function<JsonValue(const JsonValue &source,
                                                const JsonValue &args,
                                                const GraphQLContext &)>;

enum class GraphQLTypeKind
{
    Named,
    List,
    NonNull
};
struct GraphQLTypeRef
{
    GraphQLTypeKind kind{GraphQLTypeKind::Named};
    std::string name;
    std::shared_ptr<GraphQLTypeRef> inner;

    bool isNonNull() const noexcept
    {
        return kind == GraphQLTypeKind::NonNull;
    }
    const GraphQLTypeRef *namedType() const noexcept
    {
        const GraphQLTypeRef *current = this;
        while (current != nullptr && current->kind != GraphQLTypeKind::Named)
        {
            current = current->inner.get();
        }
        return current;
    }
    std::string toString() const
    {
        switch (kind)
        {
            case GraphQLTypeKind::Named:
                return name;
            case GraphQLTypeKind::List:
                return inner ? "[" + inner->toString() + "]"
                             : std::string("[]");
            case GraphQLTypeKind::NonNull:
                return inner ? inner->toString() + "!" : std::string("!");
        }
        return std::string();
    }

    static GraphQLTypeRef named(std::string typeName)
    {
        GraphQLTypeRef ref;
        ref.kind = GraphQLTypeKind::Named;
        ref.name = std::move(typeName);
        return ref;
    }
    static GraphQLTypeRef listOf(GraphQLTypeRef element)
    {
        GraphQLTypeRef ref;
        ref.kind = GraphQLTypeKind::List;
        ref.inner = std::make_shared<GraphQLTypeRef>(std::move(element));
        return ref;
    }
    static GraphQLTypeRef nonNullOf(GraphQLTypeRef element)
    {
        GraphQLTypeRef ref;
        ref.kind = GraphQLTypeKind::NonNull;
        ref.inner = std::make_shared<GraphQLTypeRef>(std::move(element));
        return ref;
    }
};
DROGON_EXPORT std::optional<GraphQLTypeRef> parseGraphQLTypeRef(
    std::string_view text);

struct GraphQLField
{
    std::string name;
    std::string type;
    GraphQLResolver resolver;
    GraphQLTypeRef typeRef;
};

// Transparent string_view hash: libstdc++'s std::hash<string_view>
// has no is_transparent typedef, so heterogeneous lookup needs
// this wrapper (same content hash for string and string_view).
struct GraphQLStringViewHash
{
    using is_transparent = void;
    std::size_t operator()(std::string_view value) const noexcept
    {
        return std::hash<std::string_view>{}(value);
    }
};

struct GraphQLObjectType
{
    std::string name;
    std::vector<GraphQLField> fields;
    // Field-name -> index into fields, built by GraphQLSchema at
    // registration time. Stores indices (not pointers) so copying
    // or moving the schema/object keeps the index valid. Keys are
    // owned strings; heterogeneous lookup by string_view allocates
    // nothing.
    std::unordered_map<std::string,
                       std::size_t,
                       GraphQLStringViewHash,
                       std::equal_to<>>
        fieldIndex_;
    void buildFieldIndex()
    {
        fieldIndex_.clear();
        fieldIndex_.reserve(fields.size() * 2);
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            // First occurrence wins (matches the former linear scan).
            fieldIndex_.emplace(fields[i].name, i);
        }
    }
    const GraphQLField *findField(std::string_view fieldName) const noexcept
    {
        const auto it = fieldIndex_.find(fieldName);
        if (it != fieldIndex_.end())
        {
            return &fields[it->second];
        }
        if (fieldIndex_.empty())
        {
            // Manually-constructed object without a built index.
            for (const GraphQLField &field : fields)
            {
                if (std::string_view(field.name) == fieldName)
                {
                    return &field;
                }
            }
        }
        return nullptr;
    }
};

struct GraphQLExecutionOptions
{
    std::size_t maxQueryBytes{64 * 1024};
    std::size_t maxDepth{100};
    std::size_t maxExecutedFields{10000};
    std::size_t maxErrors{50};
};

struct GraphQLExecuteParams
{
    const JsonValue *variables{nullptr};
    std::string_view operationName{};
    GraphQLContext context{};
    GraphQLExecutionOptions options{};
};
using GraphQLHttpHandler =
    std::function<void(const HttpRequestPtr &,
                       std::function<void(const HttpResponsePtr &)> &&)>;

class GraphQLSchema;
DROGON_EXPORT GraphQLHttpHandler makeGraphQLHandler(
    std::shared_ptr<const GraphQLSchema> schema,
    GraphQLExecutionOptions options = {});
DROGON_EXPORT GraphQLHttpHandler makeGraphQLHandler(
    GraphQLSchema schema, GraphQLExecutionOptions options = {});

class DROGON_EXPORT GraphQLSchema
{
  public:
    GraphQLSchema() = default;
    void addType(std::string name, std::vector<GraphQLField> fields);
    void addEnum(std::string name, std::vector<std::string> values);
    void addField(std::string_view typeName, GraphQLField field);

    void setQueryType(std::string name)
    {
        queryType_ = std::move(name);
    }
    void setMutationType(std::string name)
    {
        mutationType_ = std::move(name);
    }
    const std::string &queryType() const noexcept
    {
        return queryType_;
    }
    const std::string &mutationType() const noexcept
    {
        return mutationType_;
    }
    const GraphQLObjectType *findType(std::string_view name) const noexcept;
    const std::vector<std::string> *findEnum(
        std::string_view name) const noexcept;
    JsonValue execute(std::string_view query,
                      const GraphQLExecuteParams &params = {}) const;
    JsonValue execute(std::string_view query,
                      const JsonValue &variables,
                      std::string_view operationName = {}) const;
    struct ExecuteOutcome
    {
        JsonValue response;
        bool requestError{false};
    };
    ExecuteOutcome executeDetailed(
        std::string_view query,
        const GraphQLExecuteParams &params = {}) const;

  private:

    std::map<std::string, GraphQLObjectType, std::less<>> types_;
    std::map<std::string, std::vector<std::string>, std::less<>> enums_;
    std::string queryType_{"Query"};
    std::string mutationType_{"Mutation"};
};
DROGON_EXPORT GraphQLHttpHandler makeGraphQLHandler(
    std::shared_ptr<const GraphQLSchema> schema,
    GraphQLExecutionOptions options);
DROGON_EXPORT GraphQLHttpHandler makeGraphQLHandler(
    GraphQLSchema schema, GraphQLExecutionOptions options);
class DROGON_EXPORT GraphQLClient
{
  public:
    using Callback =
        std::function<void(ReqResult result, const JsonValue &response)>;
    explicit GraphQLClient(HttpClientPtr client);
    GraphQLClient(HttpClientPtr client, std::string path);

    void execute(std::string query, JsonValue variables, Callback callback,
                 double timeout = 0);
    void execute(std::string query, JsonValue variables,
                 std::string_view operationName, Callback callback,
                 double timeout = 0);
    void execute(std::string query, Callback callback, double timeout = 0);

#ifdef __cpp_impl_coroutine
    Task<JsonValue> executeCoro(std::string query,
                                JsonValue variables = JsonValue(nullptr),
                                double timeout = 0);
    Task<JsonValue> executeCoro(std::string query, JsonValue variables,
                                std::string_view operationName,
                                double timeout = 0);
#endif

    const std::string &path() const noexcept
    {
        return path_;
    }
    HttpClientPtr client() const noexcept
    {
        return client_;
    }

  private:
    HttpRequestPtr buildRequest(std::string query,
                                const JsonValue &variables,
                                std::string_view operationName) const;

    HttpClientPtr client_;
    std::string path_;
};

}
}

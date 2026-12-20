#include "create_client_sdk.h"

#include <drogon/JsonValue.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

using namespace drogon_ctl;

namespace
{
struct ParamInfo
{
    std::string name;
    std::string location;
    bool required{false};
    JsonValue schema;
};

struct OperationInfo
{
    std::string method;
    std::string path;
    std::string operationId;
    std::string summary;
    std::vector<ParamInfo> params;
    bool hasBody{false};
    JsonValue bodySchema;
    JsonValue responseSchema;
};

struct ModelInfo
{
    std::string name;
    JsonValue schema;
};

struct OutputFile
{
    std::string name;
    std::string content;
};

std::string toLower(std::string text)
{
    for (char &ch : text)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

std::string sanitizeIdent(const std::string &raw)
{
    std::string out;
    bool lastUnderscore = true;
    for (const char ch : raw)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c))
        {
            out.push_back(ch);
            lastUnderscore = false;
        }
        else if (!lastUnderscore)
        {
            out.push_back('_');
            lastUnderscore = true;
        }
    }
    while (!out.empty() && out.back() == '_')
        out.pop_back();
    if (out.empty())
        out = "item";
    if (std::isdigit(static_cast<unsigned char>(out.front())))
        out = "item_" + out;
    return out;
}

std::vector<std::string> splitWords(const std::string &raw)
{
    std::vector<std::string> words;
    std::string current;
    for (const char ch : raw)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c))
        {
            current.push_back(ch);
        }
        else
        {
            if (!current.empty())
                words.push_back(current);
            current.clear();
        }
    }
    if (!current.empty())
        words.push_back(current);
    return words;
}

std::string pascalCase(const std::string &raw)
{
    std::string out;
    for (const auto &word : splitWords(raw))
    {
        if (word.empty())
            continue;
        out.push_back(
            static_cast<char>(std::toupper(static_cast<unsigned char>(
                word[0]))));
        for (size_t i = 1; i < word.size(); ++i)
            out.push_back(word[i]);
    }
    if (out.empty())
        out = "Item";
    return sanitizeIdent(out);
}

std::string camelCase(const std::string &raw)
{
    std::string out = pascalCase(raw);
    if (!out.empty())
        out[0] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(out[0])));
    return out;
}

std::string snakeCase(const std::string &raw)
{
    std::string out;
    for (const auto &word : splitWords(raw))
    {
        if (!out.empty())
            out.push_back('_');
        out.append(toLower(word));
    }
    return out.empty() ? std::string("item") : out;
}

std::string refName(const JsonValue &schema)
{
    if (!schema.isObject() || !schema.isMember("$ref"))
        return {};
    const auto &ref = schema["$ref"];
    if (!ref.isString())
        return {};
    const std::string text = ref.asString();
    const size_t slash = text.rfind('/');
    return slash == std::string::npos ? text : text.substr(slash + 1);
}

std::string jsonField(const JsonValue &obj, const char *key)
{
    if (obj.isObject() && obj.isMember(key) && obj[key].isString())
        return obj[key].asString();
    return {};
}

std::string langType(const JsonValue &schema, const std::string &lang);
std::string langType(const JsonValue &schema, const std::string &lang)
{
    const std::string ref = refName(schema);
    if (!ref.empty())
        return pascalCase(ref);
    if (!schema.isObject())
        return lang == "python" ? "object" : "unknown";
    if (schema.isMember("allOf") && schema["allOf"].isArray() &&
        !schema["allOf"].empty())
    {
        return langType(schema["allOf"][0], lang);
    }
    if (schema.isMember("oneOf") && schema["oneOf"].isArray() &&
        !schema["oneOf"].empty())
    {
        return langType(schema["oneOf"][0], lang);
    }
    if (schema.isMember("anyOf") && schema["anyOf"].isArray() &&
        !schema["anyOf"].empty())
    {
        return langType(schema["anyOf"][0], lang);
    }
    const std::string type = jsonField(schema, "type");
    const std::string format = jsonField(schema, "format");
    if (type == "array" || (type.empty() && schema.isMember("items")))
    {
        const JsonValue items = schema.isMember("items")
                                    ? schema["items"]
                                    : JsonValue(JsonValue::Type::Object);
        const std::string inner = langType(items, lang);
        if (lang == "ts")
            return inner + "[]";
        if (lang == "python")
            return "list[" + inner + "]";
        if (lang == "go")
            return "[]" + inner;
        if (lang == "kotlin")
            return "List<" + inner + ">";
        return "[" + inner + "]";
    }
    if (type == "string")
    {
        if (format == "date-time" && lang == "go")
            return "time.Time";
        if (format == "date-time" && lang == "kotlin")
            return "String";
        return "string";
    }
    if (type == "integer")
    {
        if (lang == "ts" || lang == "python")
            return "number";
        if (lang == "go")
            return format == "int32" ? "int32" : "int64";
        if (lang == "kotlin")
            return format == "int32" ? "Int" : "Long";
        return format == "int32" ? "Int32" : "Int64";
    }
    if (type == "number")
    {
        if (lang == "ts")
            return "number";
        if (lang == "python")
            return "float";
        if (lang == "go")
            return format == "float" ? "float32" : "float64";
        return "Double";
    }
    if (type == "boolean")
        return lang == "python" ? "bool" : "boolean";
    if (type == "object" || schema.isMember("properties"))
    {
        if (lang == "ts")
            return "Record<string, unknown>";
        if (lang == "python")
            return "dict[str, object]";
        if (lang == "go")
            return "map[string]any";
        if (lang == "kotlin")
            return "Map<String, Any>";
        return "[String: Any]";
    }
    if (lang == "ts")
        return "unknown";
    if (lang == "python")
        return "object";
    if (lang == "go")
        return "any";
    if (lang == "kotlin")
        return "Any";
    return "AnyCodable";
}

std::string operationName(const OperationInfo &op)
{
    if (!op.operationId.empty())
        return op.operationId;
    std::string path = op.path;
    const std::string method = op.method;
    return method + path;
}

std::string tsPath(const OperationInfo &op)
{
    std::string out;
    for (size_t i = 0; i < op.path.size(); ++i)
    {
        if (op.path[i] == '{')
        {
            const size_t close = op.path.find('}', i);
            if (close != std::string::npos)
            {
                out.append("${");
                out.append(camelCase(op.path.substr(i + 1, close - i - 1)));
                out.push_back('}');
                i = close;
                continue;
            }
        }
        out.push_back(op.path[i]);
    }
    return out;
}

std::string bracesToFormat(const std::string &path,
                           const std::string &placeholder = "{}")
{
    std::string out;
    for (size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == '{')
        {
            const size_t close = path.find('}', i);
            if (close != std::string::npos)
            {
                out.append(placeholder);
                i = close;
                continue;
            }
        }
        out.push_back(path[i]);
    }
    return out;
}

// Returns the raw names inside {...} occurrences in path order, mirroring
// bracesToFormat's pairing rules, so emitted argument lists follow the same
// order as the placeholders in the format string.
std::vector<std::string> pathPlaceholdersInOrder(const std::string &path)
{
    std::vector<std::string> names;
    for (size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == '{')
        {
            const size_t close = path.find('}', i);
            if (close != std::string::npos)
            {
                names.push_back(path.substr(i + 1, close - i - 1));
                i = close;
            }
        }
    }
    return names;
}

// Emits a Swift string-literal body with {param} -> \(camelCase(param))
// interpolation. Swift String(format:) cannot take generic typed arguments
// (Int/Bool/Double are not valid for %@/%s), so interpolation is the only
// type-safe option.
void emitSwiftInterpolatedPath(const std::string &path, std::ostringstream &out)
{
    for (size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == '{')
        {
            const size_t close = path.find('}', i);
            if (close != std::string::npos)
            {
                out << "\\(" << camelCase(path.substr(i + 1, close - i - 1))
                    << ")";
                i = close;
                continue;
            }
        }
        out << path[i];
    }
}

std::vector<ParamInfo> pathParams(const std::vector<ParamInfo> &params)
{
    std::vector<ParamInfo> out;
    for (const auto &param : params)
        if (param.location == "path")
            out.push_back(param);
    return out;
}

std::string headerFor(const std::string &lang,
                      const std::string &title,
                      const std::string &sourceName,
                      const std::string &kind)
{
    std::ostringstream out;
    const std::string marker = lang == "ts" ? "//" : (lang == "python" ? "#" : "//");
    out << marker << " Generated by drogon_ctl create-client-sdk. Do not edit.\n";
    out << marker << " API: " << title << "\n";
    out << marker << " Source: " << sourceName << " (" << kind << ")\n";
    out << marker << " Output is deterministic: operations and models are emitted in sorted order.\n";
    out << marker << " Generated code is a skeleton. Review error handling, auth, and timeouts before production use.\n\n";
    return out.str();
}

std::string readmeFor(const std::string &lang,
                      const std::string &title,
                      const std::string &sourceName,
                      const std::string &kind)
{
    std::ostringstream out;
    out << "# " << title << " client SDK (" << lang << ")\n\n";
    out << "Generated by `drogon_ctl create-client-sdk` from `"
        << sourceName << "` (" << kind << ").\n\n";
    out << "## Conventions\n\n";
    if (lang == "ts")
    {
        out << "- Uses the global `fetch` API from modern TypeScript runtimes.\n";
        out << "- Operation functions take a `baseUrl` string as the first argument.\n";
        out << "- Responses are parsed with `response.json()` when a JSON body is expected.\n";
    }
    else if (lang == "python")
    {
        out << "- Uses only the Python standard library (`urllib.request`).\n";
        out << "- Operation functions take `base_url` as the first argument.\n";
        out << "- Models are `dataclasses` with `None` defaults.\n";
    }
    else if (lang == "go")
    {
        out << "- Uses `net/http` with `http.DefaultClient`.\n";
        out << "- Operation functions take a `context.Context` and a base URL.\n";
        out << "- Models are structs with JSON tags.\n";
    }
    else if (lang == "kotlin")
    {
        out << "- Uses `HttpURLConnection` from the Kotlin standard runtime.\n";
        out << "- Operation functions are blocking and return raw response text.\n";
        out << "- Models are `data class` types. Call from a background thread.\n";
    }
    else if (lang == "swift")
    {
        out << "- Uses `URLSession` with async and await.\n";
        out << "- Operation functions take a base URL string.\n";
        out << "- Models are `Codable` structs.\n";
    }
    out << "\n## Subset limits\n\n";
    out << "- OpenAPI: parameters, JSON request bodies, and first 2xx JSON response schemas are mapped. Multipart upload, streaming, and complex oneOf unions are represented as generic values.\n";
    out << "- GraphQL: introspection query and mutation fields become functions carrying a query string. Fragments, subscriptions, and directives are not executed.\n";
    out << "- Proto: messages and services become data types and stub signatures. Transport is not generated; wire the stub to a gRPC runtime.\n";
    out << "- Authentication headers are not generated because the source descriptions used here carry no security scheme details. Add them in the marked extension points.\n";
    return out.str();
}

int methodRank(const std::string &method)
{
    static const std::vector<std::string> order = {
        "get", "post", "put", "patch", "delete", "head", "options", "trace"};
    const std::string lower = toLower(method);
    for (size_t i = 0; i < order.size(); ++i)
        if (order[i] == lower)
            return static_cast<int>(i);
    return 99;
}

bool sortOperations(std::vector<OperationInfo> &ops)
{
    std::sort(ops.begin(), ops.end(), [](const OperationInfo &a,
                                         const OperationInfo &b) {
        if (a.path != b.path)
            return a.path < b.path;
        return methodRank(a.method) < methodRank(b.method);
    });
    return true;
}

std::string indentParamsTs(const OperationInfo &op)
{
    std::ostringstream out;
    bool first = true;
    out << "baseUrl: string";
    for (const auto &param : pathParams(op.params))
    {
        out << ", " << camelCase(param.name) << ": "
            << langType(param.schema, "ts");
        first = false;
    }
    const auto queries = [&]() {
        std::vector<ParamInfo> q;
        for (const auto &p : op.params)
            if (p.location == "query")
                q.push_back(p);
        return q;
    }();
    (void)first;
    for (const auto &param : queries)
    {
        out << ", " << camelCase(param.name) << "?: "
            << langType(param.schema, "ts");
    }
    if (op.hasBody)
        out << ", body?: " << langType(op.bodySchema, "ts");
    return out.str();
}

std::string genTsModels(const std::vector<ModelInfo> &models,
                        const std::string &title,
                        const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("ts", title, sourceName, "openapi");
    for (const auto &model : models)
    {
        out << "export interface " << pascalCase(model.name) << " {\n";
        if (model.schema.isObject() && model.schema.isMember("properties") &&
            model.schema["properties"].isObject())
        {
            std::set<std::string> required;
            if (model.schema.isMember("required") &&
                model.schema["required"].isArray())
            {
                for (const auto &item : model.schema["required"])
                    if (item.isString())
                        required.insert(item.asString());
            }
            for (const auto &kv : model.schema["properties"].members())
            {
                const bool opt = required.count(kv.first) == 0;
                out << "  " << camelCase(kv.first) << (opt ? "?" : "")
                    << ": " << langType(kv.second, "ts") << ";\n";
            }
        }
        out << "}\n\n";
    }
    return out.str();
}

std::string genTsClient(const std::vector<OperationInfo> &ops,
                        const std::string &title,
                        const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("ts", title, sourceName, "openapi");
    for (const auto &op : ops)
    {
        const std::string responseType =
            op.responseSchema.isObject() ? langType(op.responseSchema, "ts")
                                         : "unknown";
        out << "export async function " << camelCase(operationName(op))
            << "(" << indentParamsTs(op) << "): Promise<" << responseType
            << "> {\n";
        out << "  const query = new URLSearchParams();\n";
        for (const auto &param : op.params)
        {
            if (param.location == "query")
            {
                out << "  if (" << camelCase(param.name)
                    << " !== undefined) query.set(\"" << param.name
                    << "\", String(" << camelCase(param.name) << "));\n";
            }
        }
        out << "  const suffix = query.toString() ? `?${query}` : \"\";\n";
        out << "  const response = await fetch(baseUrl + `"
            << tsPath(op)
            << "${suffix}`, { method: \"" << toLower(op.method) << "\"";
        if (op.hasBody)
        {
            out << ", headers: { \"Content-Type\": \"application/json\" }, body: body === undefined ? undefined : JSON.stringify(body)";
        }
        out << " });\n";
        out << "  if (!response.ok) throw new Error(`HTTP ${response.status}`);\n";
        out << "  const text = await response.text();\n";
        out << "  return (text ? JSON.parse(text) : null) as " << responseType
            << ";\n";
        out << "}\n\n";
    }
    return out.str();
}

std::string genPythonModels(const std::vector<ModelInfo> &models,
                            const std::string &title,
                            const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("python", title, sourceName, "openapi");
    out << "from dataclasses import dataclass\n\n\n";
    for (const auto &model : models)
    {
        out << "@dataclass\nclass " << pascalCase(model.name) << ":\n";
        bool anyField = false;
        if (model.schema.isObject() && model.schema.isMember("properties") &&
            model.schema["properties"].isObject())
        {
            for (const auto &kv : model.schema["properties"].members())
            {
                anyField = true;
                out << "    " << snakeCase(kv.first) << ": "
                    << langType(kv.second, "python") << " = None\n";
            }
        }
        if (!anyField)
            out << "    pass\n";
        out << "\n";
    }
    return out.str();
}

std::string genPythonClient(const std::vector<OperationInfo> &ops,
                            const std::string &title,
                            const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("python", title, sourceName, "openapi");
    out << "import json\nimport urllib.parse\nimport urllib.request\n\n\n";
    for (const auto &op : ops)
    {
        const std::string fn = snakeCase(operationName(op));
        out << "def " << fn << "(base_url";
        for (const auto &param : pathParams(op.params))
        {
            out << ", " << snakeCase(param.name);
        }
        for (const auto &param : op.params)
        {
            if (param.location == "query")
                out << ", " << snakeCase(param.name) << "=None";
        }
        if (op.hasBody)
            out << ", body=None";
        out << "):\n";
        out << "    path = \"" << bracesToFormat(op.path) << "\".format(";
        bool first = true;
        for (const auto &argName : pathPlaceholdersInOrder(op.path))
        {
            if (!first)
                out << ", ";
            first = false;
            out << snakeCase(argName);
        }
        out << ")\n";
        out << "    query = {";
        bool qfirst = true;
        for (const auto &param : op.params)
        {
            if (param.location == "query")
            {
                if (!qfirst)
                    out << ", ";
                qfirst = false;
                out << "\"" << param.name << "\": " << snakeCase(param.name);
            }
        }
        out << "}\n";
        out << "    query = {k: v for k, v in query.items() if v is not None}\n";
        out << "    url = base_url.rstrip(\"/\") + path\n";
        out << "    if query:\n        url += \"?\" + urllib.parse.urlencode(query)\n";
        out << "    data = json.dumps(body).encode() if body is not None else None\n";
        out << "    request = urllib.request.Request(url, data=data, method=\""
            << toLower(op.method) << "\")\n";
        if (op.hasBody)
            out << "    request.add_header(\"Content-Type\", \"application/json\")\n";
        out << "    with urllib.request.urlopen(request) as response:\n";
        out << "        raw = response.read().decode()\n";
        out << "        return json.loads(raw) if raw else None\n\n\n";
    }
    return out.str();
}

std::string genGoModels(const std::vector<ModelInfo> &models,
                        const std::string &title,
                        const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("go", title, sourceName, "openapi");
    out << "package client\n\n";
    for (const auto &model : models)
    {
        out << "type " << pascalCase(model.name) << " struct {\n";
        if (model.schema.isObject() && model.schema.isMember("properties") &&
            model.schema["properties"].isObject())
        {
            for (const auto &kv : model.schema["properties"].members())
            {
                out << "\t" << pascalCase(kv.first) << " "
                    << langType(kv.second, "go") << " `json:\"" << kv.first
                    << ",omitempty\"`\n";
            }
        }
        out << "}\n\n";
    }
    return out.str();
}

std::string genGoClient(const std::vector<OperationInfo> &ops,
                        const std::string &title,
                        const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("go", title, sourceName, "openapi");
    out << "package client\n\nimport (\n\t\"bytes\"\n\t\"context\"\n\t\"encoding/json\"\n\t\"fmt\"\n\t\"io\"\n\t\"net/http\"\n\t\"net/url\"\n\t\"strings\"\n)\n\n";
    for (const auto &op : ops)
    {
        out << "func " << pascalCase(operationName(op))
            << "(ctx context.Context, baseURL string";
        for (const auto &param : pathParams(op.params))
            out << ", " << camelCase(param.name) << " "
                << langType(param.schema, "go");
        for (const auto &param : op.params)
            if (param.location == "query")
                out << ", " << camelCase(param.name) << " "
                    << langType(param.schema, "go");
        if (op.hasBody)
            out << ", body any";
        out << ") ([]byte, error) {\n";
        // Go fmt.Sprintf needs %-style verbs; "{}" placeholders would be
        // emitted literally and corrupt every URL with a path parameter.
        out << "\tpath := fmt.Sprintf(\""
            << bracesToFormat(op.path, "%v") << "\"";
        for (const auto &argName : pathPlaceholdersInOrder(op.path))
            out << ", " << camelCase(argName);
        out << ")\n";
        out << "\tquery := url.Values{}\n";
        for (const auto &param : op.params)
        {
            if (param.location == "query")
            {
                out << "\tquery.Set(\"" << param.name << "\", fmt.Sprint("
                    << camelCase(param.name) << "))\n";
            }
        }
        out << "\tfullURL := strings.TrimSuffix(baseURL, \"/\") + path\n";
        out << "\tif encoded := query.Encode(); encoded != \"\" { fullURL += \"?\" + encoded }\n";
        out << "\tvar reader io.Reader\n";
        if (op.hasBody)
        {
            out << "\tif body != nil { raw, err := json.Marshal(body); if err != nil { return nil, err }; reader = bytes.NewReader(raw) }\n";
        }
        out << "\treq, err := http.NewRequestWithContext(ctx, \""
            << toLower(op.method) << "\", fullURL, reader)\n";
        out << "\tif err != nil { return nil, err }\n";
        if (op.hasBody)
            out << "\treq.Header.Set(\"Content-Type\", \"application/json\")\n";
        out << "\tresp, err := http.DefaultClient.Do(req)\n";
        out << "\tif err != nil { return nil, err }\n";
        out << "\tdefer resp.Body.Close()\n";
        out << "\tdata, err := io.ReadAll(resp.Body)\n";
        out << "\tif err != nil { return nil, err }\n";
        out << "\tif resp.StatusCode < 200 || resp.StatusCode >= 300 { return nil, fmt.Errorf(\"HTTP %d: %s\", resp.StatusCode, string(data)) }\n";
        out << "\treturn data, nil\n}\n\n";
    }
    return out.str();
}

std::string genKotlinModels(const std::vector<ModelInfo> &models,
                            const std::string &title,
                            const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("kotlin", title, sourceName, "openapi");
    out << "package client.generated\n\n";
    for (const auto &model : models)
    {
        out << "data class " << pascalCase(model.name) << "(\n";
        bool anyField = false;
        if (model.schema.isObject() && model.schema.isMember("properties") &&
            model.schema["properties"].isObject())
        {
            for (const auto &kv : model.schema["properties"].members())
            {
                anyField = true;
                out << "    val " << camelCase(kv.first) << ": "
                    << langType(kv.second, "kotlin") << "? = null,\n";
            }
        }
        (void)anyField;
        out << ")\n\n";
    }
    return out.str();
}

std::string genKotlinClient(const std::vector<OperationInfo> &ops,
                            const std::string &title,
                            const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("kotlin", title, sourceName, "openapi");
    out << "package client.generated\n\nimport java.io.OutputStreamWriter\nimport java.net.HttpURLConnection\nimport java.net.URL\nimport java.net.URLEncoder\n\n";
    for (const auto &op : ops)
    {
        out << "fun " << camelCase(operationName(op)) << "(baseUrl: String";
        for (const auto &param : pathParams(op.params))
            out << ", " << camelCase(param.name) << ": "
                << langType(param.schema, "kotlin");
        for (const auto &param : op.params)
            if (param.location == "query")
                out << ", " << camelCase(param.name) << ": String? = null";
        if (op.hasBody)
            out << ", bodyJson: String? = null";
        out << "): String {\n";
        // Java/Kotlin String.format needs %-style verbs (%s calls toString,
        // which works for every generated parameter type).
        out << "    val formattedPath = String.format(\""
            << bracesToFormat(op.path, "%s") << "\"";
        for (const auto &argName : pathPlaceholdersInOrder(op.path))
            out << ", " << camelCase(argName);
        out << ")\n";
        out << "    val queryParts = mutableListOf<String>()\n";
        for (const auto &param : op.params)
        {
            if (param.location == "query")
            {
                out << "    " << camelCase(param.name)
                    << "?.let { queryParts.add(\"" << param.name
                    << "=\" + URLEncoder.encode(it, \"UTF-8\")) }\n";
            }
        }
        out << "    val suffix = if (queryParts.isEmpty()) \"\" else \"?\" + queryParts.joinToString(\"&\")\n";
        out << "    val connection = URL(baseUrl.trimEnd('/') + formattedPath + suffix).openConnection() as HttpURLConnection\n";
        out << "    connection.requestMethod = \"" << toLower(op.method)
            << "\".uppercase()\n";
        if (op.hasBody)
        {
            out << "    if (bodyJson != null) { connection.doOutput = true; connection.setRequestProperty(\"Content-Type\", \"application/json\"); OutputStreamWriter(connection.outputStream).use { it.write(bodyJson) } }\n";
        }
        out << "    val code = connection.responseCode\n";
        out << "    val stream = if (code in 200..299) connection.inputStream else connection.errorStream\n";
        out << "    val text = stream?.bufferedReader()?.readText() ?: \"\"\n";
        out << "    connection.disconnect()\n";
        out << "    check(code in 200..299) { \"HTTP \" + code + \": \" + text }\n";
        out << "    return text\n}\n\n";
    }
    return out.str();
}

std::string genSwiftModels(const std::vector<ModelInfo> &models,
                           const std::string &title,
                           const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("swift", title, sourceName, "openapi");
    out << "public struct Models {\n";
    for (const auto &model : models)
    {
        out << "    public struct " << pascalCase(model.name)
            << ": Codable {\n";
        if (model.schema.isObject() && model.schema.isMember("properties") &&
            model.schema["properties"].isObject())
        {
            for (const auto &kv : model.schema["properties"].members())
            {
                out << "        public var " << camelCase(kv.first)
                    << ": " << langType(kv.second, "swift") << "?\n";
            }
        }
        out << "    }\n\n";
    }
    out << "}\n";
    return out.str();
}

std::string genSwiftClient(const std::vector<OperationInfo> &ops,
                           const std::string &title,
                           const std::string &sourceName)
{
    std::ostringstream out;
    out << headerFor("swift", title, sourceName, "openapi");
    out << "import Foundation\n\n";
    for (const auto &op : ops)
    {
        out << "public func " << camelCase(operationName(op))
            << "(baseURL: String";
        for (const auto &param : pathParams(op.params))
            out << ", " << camelCase(param.name) << ": "
                << langType(param.schema, "swift");
        for (const auto &param : op.params)
            if (param.location == "query")
                out << ", " << camelCase(param.name) << ": String";
        if (op.hasBody)
            out << ", body: Data? = nil";
        out << ") async throws -> Data {\n";
        out << "    let path = \"";
        emitSwiftInterpolatedPath(op.path, out);
        out << "\"\n";
        out << "    guard var components = URLComponents(string: baseURL.trimmingCharacters(in: CharacterSet(charactersIn: \"/\")) + path) else { throw NSError(domain: \"client\", code: -1) }\n";
        bool anyQuery = false;
        for (const auto &param : op.params)
            if (param.location == "query")
                anyQuery = true;
        if (anyQuery)
        {
            out << "    components.queryItems = []\n";
            for (const auto &param : op.params)
            {
                if (param.location == "query")
                {
                    out << "    components.queryItems?.append(URLQueryItem(name: \""
                        << param.name << "\", value: \"\\("
                        << camelCase(param.name) << ")\"))\n";
                }
            }
        }
        out << "    guard let url = components.url else { throw NSError(domain: \"client\", code: -1) }\n";
        out << "    var request = URLRequest(url: url)\n";
        out << "    request.httpMethod = \"" << toLower(op.method)
            << "\".uppercased()\n";
        if (op.hasBody)
        {
            out << "    request.httpBody = body\n";
            out << "    request.setValue(\"application/json\", forHTTPHeaderField: \"Content-Type\")\n";
        }
        out << "    let (data, response) = try await URLSession.shared.data(for: request)\n";
        out << "    if let http = response as? HTTPURLResponse, !(200..<300).contains(http.statusCode) { throw NSError(domain: \"client\", code: http.statusCode) }\n";
        out << "    return data\n}\n\n";
    }
    return out.str();
}

std::vector<OutputFile> generateOpenApi(const JsonValue &root,
                                        const std::string &lang,
                                        const std::string &sourceName)
{
    std::string title = "API";
    if (root.isMember("info") && root["info"].isObject())
        title = jsonField(root["info"], "title");
    if (title.empty())
        title = "API";

    std::vector<OperationInfo> ops;
    if (root.isMember("paths") && root["paths"].isObject())
    {
        static const std::vector<std::string> methods = {
            "get", "post", "put", "patch", "delete", "head", "options"};
        for (const auto &pathKv : root["paths"].members())
        {
            const JsonValue &pathItem = pathKv.second;
            if (!pathItem.isObject())
                continue;
            for (const auto &method : methods)
            {
                if (!pathItem.isMember(method))
                    continue;
                const JsonValue &operation = pathItem[method];
                if (!operation.isObject())
                    continue;
                OperationInfo op;
                op.method = method;
                op.path = pathKv.first;
                op.operationId = jsonField(operation, "operationId");
                op.summary = jsonField(operation, "summary");
                if (operation.isMember("parameters") &&
                    operation["parameters"].isArray())
                {
                    for (const auto &item : operation["parameters"])
                    {
                        if (!item.isObject())
                            continue;
                        ParamInfo param;
                        param.name = jsonField(item, "name");
                        param.location = jsonField(item, "in");
                        if (item.isMember("required"))
                            param.required = item["required"].asBool();
                        if (item.isMember("schema"))
                            param.schema = item["schema"];
                        if (!param.name.empty())
                            op.params.push_back(std::move(param));
                    }
                }
                if (operation.isMember("requestBody") &&
                    operation["requestBody"].isObject() &&
                    operation["requestBody"].isMember("content") &&
                    operation["requestBody"]["content"].isObject())
                {
                    const auto &content = operation["requestBody"]["content"];
                    for (const auto &kv : content.members())
                    {
                        if (kv.second.isObject() && kv.second.isMember("schema"))
                        {
                            op.hasBody = true;
                            op.bodySchema = kv.second["schema"];
                            break;
                        }
                    }
                }
                if (operation.isMember("responses") &&
                    operation["responses"].isObject())
                {
                    const auto &responses = operation["responses"];
                    for (const auto &code : responses.getMemberNames())
                    {
                        const JsonValue &response = responses[code];
                        if (response.isObject() &&
                            response.isMember("content") &&
                            response["content"].isObject())
                        {
                            for (const auto &kv :
                                 response["content"].members())
                            {
                                if (kv.second.isObject() &&
                                    kv.second.isMember("schema"))
                                {
                                    op.responseSchema = kv.second["schema"];
                                    break;
                                }
                            }
                            if (!op.responseSchema.isNull())
                                break;
                        }
                    }
                }
                ops.push_back(std::move(op));
            }
        }
    }
    sortOperations(ops);

    std::vector<ModelInfo> models;
    if (root.isMember("components") && root["components"].isObject() &&
        root["components"].isMember("schemas") &&
        root["components"]["schemas"].isObject())
    {
        for (const auto &kv : root["components"]["schemas"].members())
        {
            ModelInfo model;
            model.name = kv.first;
            model.schema = kv.second;
            models.push_back(std::move(model));
        }
    }
    std::sort(models.begin(), models.end(), [](const ModelInfo &a,
                                                const ModelInfo &b) {
        return a.name < b.name;
    });
    for (auto &op : ops)
    {
        if (op.operationId.empty())
            op.operationId = op.method + "_" + op.path;
    }

    std::vector<OutputFile> files;
    files.push_back({std::string("README.md"),
                     readmeFor(lang, title, sourceName, "openapi 3")});
    if (lang == "ts")
    {
        files.push_back({"models.ts", genTsModels(models, title, sourceName)});
        files.push_back({"client.ts", genTsClient(ops, title, sourceName)});
    }
    else if (lang == "python")
    {
        files.push_back(
            {"models.py", genPythonModels(models, title, sourceName)});
        files.push_back(
            {"client.py", genPythonClient(ops, title, sourceName)});
    }
    else if (lang == "go")
    {
        files.push_back({"models.go", genGoModels(models, title, sourceName)});
        files.push_back({"client.go", genGoClient(ops, title, sourceName)});
    }
    else if (lang == "kotlin")
    {
        files.push_back(
            {"Models.kt", genKotlinModels(models, title, sourceName)});
        files.push_back(
            {"Client.kt", genKotlinClient(ops, title, sourceName)});
    }
    else if (lang == "swift")
    {
        files.push_back(
            {"Models.swift", genSwiftModels(models, title, sourceName)});
        files.push_back(
            {"Client.swift", genSwiftClient(ops, title, sourceName)});
    }
    return files;
}

std::string graphqlTypeName(const JsonValue &typeObj)
{
    if (!typeObj.isObject())
        return "String";
    const std::string kind = jsonField(typeObj, "kind");
    const std::string name = jsonField(typeObj, "name");
    if (kind == "NON_NULL" || kind == "LIST")
    {
        if (typeObj.isMember("ofType"))
            return graphqlTypeName(typeObj["ofType"]);
        return "String";
    }
    return name.empty() ? std::string("String") : name;
}

std::string graphqlSelection(const JsonValue &schema,
                             const std::string &typeName)
{
    if (!schema.isObject() || !schema.isMember("types") ||
        !schema["types"].isArray())
        return "";
    for (const auto &type : schema["types"])
    {
        if (!type.isObject() || jsonField(type, "name") != typeName)
            continue;
        if (!type.isMember("fields") || !type["fields"].isArray())
            return "";
        std::ostringstream out;
        for (const auto &field : type["fields"])
        {
            if (!field.isObject())
                continue;
            const std::string fname = jsonField(field, "name");
            if (fname.empty() || fname.rfind("__", 0) == 0)
                continue;
            std::string ftype;
            if (field.isMember("type"))
                ftype = graphqlTypeName(field["type"]);
            if (ftype == "String" || ftype == "Int" || ftype == "Float" ||
                ftype == "Boolean" || ftype == "ID")
            {
                out << " " << fname;
            }
        }
        return out.str();
    }
    return "";
}

std::vector<OutputFile> generateGraphql(const JsonValue &root,
                                        const std::string &lang,
                                        const std::string &sourceName)
{
    JsonValue schema;
    if (root.isMember("data") && root["data"].isObject() &&
        root["data"].isMember("__schema"))
        schema = root["data"]["__schema"];
    else if (root.isMember("__schema"))
        schema = root["__schema"];

    struct GqlOp
    {
        std::string rootType;
        std::string field;
        std::string returnType;
        std::vector<std::pair<std::string, std::string>> args;
    };
    std::vector<GqlOp> ops;
    if (schema.isObject() && schema.isMember("types") &&
        schema["types"].isArray())
    {
        for (const auto &type : schema["types"])
        {
            if (!type.isObject())
                continue;
            const std::string tname = jsonField(type, "name");
            if (tname != "Query" && tname != "Mutation")
                continue;
            if (!type.isMember("fields") || !type["fields"].isArray())
                continue;
            for (const auto &field : type["fields"])
            {
                if (!field.isObject())
                    continue;
                GqlOp op;
                op.rootType = tname;
                op.field = jsonField(field, "name");
                if (field.isMember("type"))
                    op.returnType = graphqlTypeName(field["type"]);
                if (field.isMember("args") && field["args"].isArray())
                {
                    for (const auto &arg : field["args"])
                    {
                        if (!arg.isObject())
                            continue;
                        std::string atype = "String";
                        if (arg.isMember("type"))
                            atype = graphqlTypeName(arg["type"]);
                        op.args.emplace_back(jsonField(arg, "name"),
                                             std::move(atype));
                    }
                }
                ops.push_back(std::move(op));
            }
        }
    }
    std::sort(ops.begin(), ops.end(), [](const GqlOp &a, const GqlOp &b) {
        if (a.field != b.field)
            return a.field < b.field;
        return a.rootType < b.rootType;
    });

    const std::string title = "GraphQL API";
    std::ostringstream body;
    body << headerFor(lang, title, sourceName, "graphql introspection");
    for (const auto &op : ops)
    {
        const std::string kind =
            op.rootType == "Mutation" ? "mutation" : "query";
        std::ostringstream vars;
        std::ostringstream varUses;
        for (const auto &arg : op.args)
        {
            if (!vars.str().empty())
                vars << ", ";
            vars << "$" << arg.first << ": " << arg.second;
            if (!varUses.str().empty())
                varUses << ", ";
            varUses << arg.first << ": $" << arg.first;
        }
        std::string queryText = kind + " " + pascalCase(op.field);
        if (!op.args.empty())
            queryText += "(" + vars.str() + ")";
        queryText += " { " + op.field;
        if (!op.args.empty())
            queryText += "(" + varUses.str() + ")";
        const std::string selection =
            graphqlSelection(schema, op.returnType);
        if (!selection.empty())
            queryText += " {" + selection + " }";
        queryText += " }";

        if (lang == "ts")
        {
            body << "export const " << camelCase(op.field)
                 << "Query = `" << queryText << "`;\n";
            body << "export async function " << camelCase(op.field)
                 << "(endpoint: string, variables: Record<string, unknown> = {}): Promise<unknown> {\n";
            body << "  const response = await fetch(endpoint, { method: \"POST\", headers: { \"Content-Type\": \"application/json\" }, body: JSON.stringify({ query: "
                 << camelCase(op.field) << "Query, variables }) });\n";
            body << "  if (!response.ok) throw new Error(`HTTP ${response.status}`);\n";
            body << "  return response.json();\n}\n\n";
        }
        else if (lang == "python")
        {
            body << snakeCase(op.field) << "_QUERY = \"\"\""
                 << queryText << "\"\"\"\n\n";
            body << "def " << snakeCase(op.field)
                 << "(endpoint, variables=None):\n";
            body << "    import json as _json, urllib.request as _request\n";
            body << "    payload = _json.dumps({\"query\": "
                 << snakeCase(op.field)
                 << "_QUERY, \"variables\": variables or {}}).encode()\n";
            body << "    request = _request.Request(endpoint, data=payload, method=\"POST\")\n";
            body << "    request.add_header(\"Content-Type\", \"application/json\")\n";
            body << "    with _request.urlopen(request) as response:\n";
            body << "        return _json.loads(response.read().decode())\n\n\n";
        }
        else if (lang == "go")
        {
            body << "// QUERY " << pascalCase(op.field) << "\n";
            body << "const " << pascalCase(op.field) << "Query = `"
                 << queryText << "`\n\n";
        }
        else if (lang == "kotlin")
        {
            body << "val " << camelCase(op.field) << "Query = \"\"\""
                 << queryText << "\"\"\"\n\n";
        }
        else if (lang == "swift")
        {
            body << "public let " << camelCase(op.field)
                 << "Query = \"\"\"\n" << queryText << "\n\"\"\"\n\n";
        }
    }

    std::vector<OutputFile> files;
    files.push_back({std::string("README.md"),
                     readmeFor(lang, title, sourceName, "graphql")});
    std::string fileName = "operations.txt";
    if (lang == "ts")
        fileName = "operations.ts";
    else if (lang == "python")
        fileName = "operations.py";
    else if (lang == "go")
        fileName = "operations.go";
    else if (lang == "kotlin")
        fileName = "Operations.kt";
    else if (lang == "swift")
        fileName = "Operations.swift";
    files.push_back({fileName, body.str()});
    return files;
}

struct ProtoField
{
    std::string type;
    std::string name;
    int number{0};
};
struct ProtoMessage
{
    std::string name;
    std::vector<ProtoField> fields;
};
struct ProtoRpc
{
    std::string service;
    std::string name;
    std::string request;
    std::string response;
};

std::string trimText(const std::string &text)
{
    size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin])))
        ++begin;
    size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1])))
        --end;
    return text.substr(begin, end - begin);
}

std::string stripProtoComment(std::string line)
{
    const size_t pos = line.find("//");
    if (pos != std::string::npos)
        line.erase(pos);
    return line;
}

bool parseProto(const std::string &text,
                std::vector<ProtoMessage> &messages,
                std::vector<ProtoRpc> &rpcs)
{
    std::istringstream input(text);
    std::string line;
    ProtoMessage *currentMessage = nullptr;
    std::string currentService;
    int depth = 0;
    bool inBlockComment = false;
    while (std::getline(input, line))
    {
        std::string work = line;
        if (inBlockComment)
        {
            const size_t endPos = work.find("*/");
            if (endPos == std::string::npos)
                continue;
            work = work.substr(endPos + 2);
            inBlockComment = false;
        }
        const size_t startComment = work.find("/*");
        if (startComment != std::string::npos)
        {
            const size_t endPos = work.find("*/", startComment + 2);
            if (endPos == std::string::npos)
            {
                inBlockComment = true;
                work = work.substr(0, startComment);
            }
            else
            {
                work = work.substr(0, startComment) + work.substr(endPos + 2);
            }
        }
        work = trimText(stripProtoComment(work));
        if (work.empty())
            continue;

        auto countDepth = [&work](int &value) {
            for (const char ch : work)
            {
                if (ch == '{')
                    ++value;
                else if (ch == '}')
                    --value;
            }
        };

        if (work.rfind("message ", 0) == 0 && currentMessage == nullptr)
        {
            std::istringstream lineStream(work.substr(8));
            ProtoMessage message;
            lineStream >> message.name;
            const size_t brace = message.name.find('{');
            if (brace != std::string::npos)
                message.name = message.name.substr(0, brace);
            if (!message.name.empty())
            {
                messages.push_back(std::move(message));
                currentMessage = &messages.back();
            }
            countDepth(depth);
            continue;
        }
        if (work.rfind("service ", 0) == 0 && currentService.empty())
        {
            std::istringstream lineStream(work.substr(8));
            lineStream >> currentService;
            const size_t brace = currentService.find('{');
            if (brace != std::string::npos)
                currentService = currentService.substr(0, brace);
            countDepth(depth);
            continue;
        }
        if (!currentService.empty() && work.rfind("rpc ", 0) == 0)
        {
            std::istringstream lineStream(work.substr(4));
            ProtoRpc rpc;
            rpc.service = currentService;
            lineStream >> rpc.name;
            const size_t paren = rpc.name.find('(');
            if (paren != std::string::npos)
                rpc.name = rpc.name.substr(0, paren);
            std::string rest;
            std::getline(lineStream, rest);
            const size_t begin = rest.find('(');
            const size_t middle = rest.find(')', begin);
            if (begin != std::string::npos && middle != std::string::npos &&
                middle > begin + 1)
            {
                rpc.request = trimText(rest.substr(begin + 1, middle - begin - 1));
                if (rpc.request.rfind("stream ", 0) == 0)
                    rpc.request = trimText(rpc.request.substr(7));
                const size_t ret = rest.find("returns", middle);
                if (ret != std::string::npos)
                {
                    const size_t rbegin = rest.find('(', ret);
                    const size_t rend = rest.find(')', rbegin);
                    if (rbegin != std::string::npos &&
                        rend != std::string::npos && rend > rbegin + 1)
                    {
                        rpc.response =
                            trimText(rest.substr(rbegin + 1, rend - rbegin - 1));
                        if (rpc.response.rfind("stream ", 0) == 0)
                            rpc.response = trimText(rpc.response.substr(7));
                    }
                }
            }
            if (!rpc.name.empty())
                rpcs.push_back(std::move(rpc));
            countDepth(depth);
            continue;
        }
        if (currentMessage != nullptr)
        {
            const size_t eq = work.find('=');
            if (eq != std::string::npos)
            {
                std::string before = trimText(work.substr(0, eq));
                std::istringstream fieldStream(before);
                ProtoField field;
                std::string typePart;
                std::string namePart;
                if (fieldStream >> typePart >> namePart)
                {
                    if (typePart != "option" && typePart != "reserved")
                    {
                        field.type = typePart;
                        if (typePart == "repeated")
                        {
                            field.type = namePart;
                            std::string realName;
                            fieldStream >> realName;
                            if (!realName.empty())
                                field.name = realName;
                            else
                                field.name = namePart;
                            field.type = "repeated " + field.type;
                        }
                        else
                        {
                            field.name = namePart;
                        }
                        const size_t semi = work.find(';', eq);
                        const std::string numText = trimText(
                            work.substr(eq + 1,
                                        semi == std::string::npos
                                            ? std::string::npos
                                            : semi - eq - 1));
                        try
                        {
                            field.number = std::stoi(numText);
                        }
                        catch (...)
                        {
                            field.number = 0;
                        }
                        if (!field.name.empty())
                            currentMessage->fields.push_back(std::move(field));
                    }
                }
            }
            const int beforeDepth = depth;
            countDepth(depth);
            if (depth < beforeDepth && currentMessage != nullptr)
                currentMessage = nullptr;
            continue;
        }
        countDepth(depth);
        if (depth <= 0)
        {
            currentMessage = nullptr;
            currentService.clear();
            depth = 0;
        }
    }
    for (auto &message : messages)
    {
        if (message.name.empty())
            continue;
        for (auto &field : message.fields)
        {
            const size_t dot = field.type.rfind('.');
            if (dot != std::string::npos)
                field.type = field.type.substr(dot + 1);
        }
    }
    return !messages.empty() || !rpcs.empty();
}

std::string protoGoType(const std::string &type)
{
    if (type == "string")
        return "string";
    if (type == "int32" || type == "sint32" || type == "fixed32")
        return "int32";
    if (type == "int64" || type == "sint64" || type == "fixed64")
        return "int64";
    if (type == "uint32")
        return "uint32";
    if (type == "uint64")
        return "uint64";
    if (type == "bool")
        return "bool";
    if (type == "float")
        return "float32";
    if (type == "double")
        return "float64";
    if (type == "bytes")
        return "[]byte";
    if (type.rfind("repeated ", 0) == 0)
        return "[]" + protoGoType(type.substr(9));
    if (type.rfind("map<", 0) == 0)
        return "map[string]any";
    return pascalCase(type);
}

std::vector<OutputFile> generateProtoFiles(const std::string &text,
                                           const std::string &lang,
                                           const std::string &sourceName)
{
    std::vector<ProtoMessage> messages;
    std::vector<ProtoRpc> rpcs;
    parseProto(text, messages, rpcs);
    std::sort(messages.begin(), messages.end(),
              [](const ProtoMessage &a, const ProtoMessage &b) {
                  return a.name < b.name;
              });
    std::sort(rpcs.begin(), rpcs.end(), [](const ProtoRpc &a,
                                           const ProtoRpc &b) {
        if (a.service != b.service)
            return a.service < b.service;
        return a.name < b.name;
    });

    const std::string title = "Proto API";
    std::ostringstream models;
    models << headerFor(lang, title, sourceName, "proto subset");
    std::ostringstream stubs;
    stubs << headerFor(lang, title, sourceName, "proto subset");

    if (lang == "ts")
    {
        for (const auto &message : messages)
        {
            models << "export interface " << pascalCase(message.name)
                   << " {\n";
            for (const auto &field : message.fields)
                models << "  " << camelCase(field.name) << "?: unknown;\n";
            models << "}\n\n";
        }
        for (const auto &rpc : rpcs)
        {
            stubs << "// Service " << rpc.service << "\n";
            stubs << "export interface " << pascalCase(rpc.service) << "Stub {\n";
            stubs << "  " << camelCase(rpc.name) << "(request: "
                  << pascalCase(rpc.request) << "): Promise<"
                  << pascalCase(rpc.response) << ">;\n";
            stubs << "}\n\n";
        }
    }
    else if (lang == "python")
    {
        models << "from dataclasses import dataclass\n\n\n";
        for (const auto &message : messages)
        {
            models << "@dataclass\nclass " << pascalCase(message.name)
                   << ":\n";
            if (message.fields.empty())
                models << "    pass\n";
            for (const auto &field : message.fields)
                models << "    " << snakeCase(field.name)
                       << ": object = None  # proto field " << field.number
                       << "\n";
            models << "\n";
        }
        for (const auto &rpc : rpcs)
        {
            stubs << "class " << pascalCase(rpc.service) << "Stub:\n";
            stubs << "    def " << snakeCase(rpc.name)
                  << "(self, request):\n";
            stubs << "        raise NotImplementedError(\"Wire this stub to a gRPC runtime.\")\n\n";
        }
    }
    else if (lang == "go")
    {
        models << "package client\n\n";
        stubs << "package client\n\nimport \"context\"\n\n";
        for (const auto &message : messages)
        {
            models << "type " << pascalCase(message.name) << " struct {\n";
            for (const auto &field : message.fields)
            {
                models << "\t" << pascalCase(field.name) << " "
                       << protoGoType(field.type) << " `json:\""
                       << field.name << ",omitempty\"` // proto "
                       << field.number << "\n";
            }
            models << "}\n\n";
        }
        for (const auto &rpc : rpcs)
        {
            stubs << "// " << pascalCase(rpc.service) << "Stub is a transport free seam.\n";
            stubs << "type " << pascalCase(rpc.service)
                  << "Stub interface {\n";
            stubs << "\t" << pascalCase(rpc.name)
                  << "(ctx context.Context, req *" << pascalCase(rpc.request)
                  << ") (*" << pascalCase(rpc.response) << ", error)\n";
            stubs << "}\n\n";
        }
    }
    else if (lang == "kotlin")
    {
        models << "package client.generated\n\n";
        for (const auto &message : messages)
        {
            models << "data class " << pascalCase(message.name) << "(\n";
            for (const auto &field : message.fields)
                models << "    val " << camelCase(field.name)
                       << ": Any? = null, // proto " << field.number << "\n";
            models << ")\n\n";
        }
        stubs << "package client.generated\n\n";
        for (const auto &rpc : rpcs)
        {
            stubs << "interface " << pascalCase(rpc.service) << "Stub {\n";
            stubs << "    fun " << camelCase(rpc.name) << "(request: "
                  << pascalCase(rpc.request) << "): "
                  << pascalCase(rpc.response) << "\n}\n\n";
        }
    }
    else if (lang == "swift")
    {
        models << "public struct ProtoModels {\n";
        for (const auto &message : messages)
        {
            models << "    public struct " << pascalCase(message.name)
                   << ": Codable {\n";
            for (const auto &field : message.fields)
                models << "        public var " << camelCase(field.name)
                       << ": AnyCodable?\n";
            models << "    }\n\n";
        }
        models << "}\n";
        for (const auto &rpc : rpcs)
        {
            stubs << "public protocol " << pascalCase(rpc.service)
                  << "Stub {\n";
            stubs << "    func " << camelCase(rpc.name) << "(request: "
                  << pascalCase(rpc.request) << ") async throws -> "
                  << pascalCase(rpc.response) << "\n";
            stubs << "}\n\n";
        }
    }

    std::vector<OutputFile> files;
    files.push_back({std::string("README.md"),
                     readmeFor(lang, title, sourceName, "proto")});
    if (lang == "ts")
    {
        files.push_back({"models.ts", models.str()});
        files.push_back({"client.ts", stubs.str()});
    }
    else if (lang == "python")
    {
        files.push_back({"models.py", models.str()});
        files.push_back({"client.py", stubs.str()});
    }
    else if (lang == "go")
    {
        files.push_back({"models.go", models.str()});
        files.push_back({"client.go", stubs.str()});
    }
    else if (lang == "kotlin")
    {
        files.push_back({"Models.kt", models.str()});
        files.push_back({"Client.kt", stubs.str()});
    }
    else if (lang == "swift")
    {
        files.push_back({"Models.swift", models.str()});
        files.push_back({"Client.swift", stubs.str()});
    }
    return files;
}

bool readWholeFile(const std::string &path, std::string &content)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    content = buffer.str();
    return true;
}

bool writeFiles(const std::string &outDir,
                const std::vector<OutputFile> &files,
                bool force)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(outDir, ec))
    {
        if (!fs::is_directory(outDir, ec))
        {
            std::cout << "error: output '" << outDir
                      << "' exists and is not a directory" << std::endl;
            return false;
        }
        if (!fs::is_empty(outDir, ec) && !force)
        {
            std::cout << "error: output directory '" << outDir
                      << "' is not empty. Pass --force to overwrite."
                      << std::endl;
            return false;
        }
    }
    fs::create_directories(outDir, ec);
    if (ec)
    {
        std::cout << "error: cannot create output directory '" << outDir
                  << "'" << std::endl;
        return false;
    }
    for (const auto &file : files)
    {
        const fs::path target = fs::path(outDir) / file.name;
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            std::cout << "error: cannot write '" << target.string() << "'"
                      << std::endl;
            return false;
        }
        out << file.content;
        if (!out)
        {
            std::cout << "error: failed while writing '" << target.string()
                      << "'" << std::endl;
            return false;
        }
    }
    return true;
}

std::string baseNameOf(const std::string &path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

}

void create_client_sdk::handleCommand(std::vector<std::string> &parameters)
{
    std::string input;
    std::string lang;
    std::string outDir;
    bool force = false;
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        const std::string &arg = parameters[i];
        if (arg == "--lang" && i + 1 < parameters.size())
            lang = parameters[++i];
        else if (arg == "--out" && i + 1 < parameters.size())
            outDir = parameters[++i];
        else if (arg == "--force")
            force = true;
        else if (!arg.empty() && arg[0] != '-' && input.empty())
            input = arg;
        else
        {
            std::cout << "error: unrecognized argument '" << arg << "'"
                      << std::endl;
            std::cout << detail() << std::endl;
            return;
        }
    }
    if (input.empty() || lang.empty() || outDir.empty())
    {
        std::cout << detail() << std::endl;
        return;
    }
    lang = toLower(lang);
    if (lang != "ts" && lang != "python" && lang != "go" &&
        lang != "kotlin" && lang != "swift")
    {
        std::cout << "error: unsupported --lang '" << lang
                  << "'. Use ts, python, go, kotlin, or swift." << std::endl;
        return;
    }

    std::string content;
    if (!readWholeFile(input, content))
    {
        std::cout << "error: cannot read input file '" << input << "'"
                  << std::endl;
        return;
    }
    const std::string sourceName = baseNameOf(input);
    std::vector<OutputFile> files;
    const bool looksProto =
        sourceName.size() > 6 &&
        sourceName.compare(sourceName.size() - 6, 6, ".proto") == 0;
    if (looksProto)
    {
        files = generateProtoFiles(content, lang, sourceName);
    }
    else
    {
        JsonValue root;
        std::string error;
        if (!JsonValue::tryParse(content, root, &error))
        {
            std::cout << "error: input is not valid JSON: " << error
                      << std::endl;
            return;
        }
        const bool isGraphql =
            (root.isObject() && root.isMember("data") &&
             root["data"].isObject() && root["data"].isMember("__schema")) ||
            (root.isObject() && root.isMember("__schema"));
        const bool isOpenApi =
            root.isObject() &&
            (root.isMember("openapi") || root.isMember("swagger"));
        if (isGraphql)
            files = generateGraphql(root, lang, sourceName);
        else if (isOpenApi)
            files = generateOpenApi(root, lang, sourceName);
        else
        {
            std::cout << "error: unrecognized input. Expected an OpenAPI 3 "
                         "document, a GraphQL introspection result, or a "
                         ".proto file."
                      << std::endl;
            return;
        }
    }

    if (!writeFiles(outDir, files, force))
        return;
    std::cout << "created " << files.size() << " files in '" << outDir
              << "' from '" << input << "' (lang=" << lang << ")"
              << std::endl;
}

std::string create_client_sdk::detail()
{
    return "usage: drogon_ctl create-client-sdk <input> --lang "
           "<ts|python|go|kotlin|swift> --out <dir> [--force]\n"
           "  input: OpenAPI 3 JSON, GraphQL introspection JSON, or .proto\n"
           "  Refuses to overwrite a non-empty output directory without "
           "--force.";
}

template class drogon::DrObject<drogon_ctl::create_client_sdk>;

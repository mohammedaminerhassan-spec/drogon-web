#include "JsonConfigAdapter.h"
#include "SimdJsonBridge.h"
#include <fstream>
#include <stdexcept>

using namespace drogon;

namespace
{
// Config files in the wild carry // and block comments, which strict
// JSON parsing rejects. Strip them outside string literals and retry.
std::string stripJsonComments(const std::string &content)
{
    std::string out;
    out.reserve(content.size());
    bool inString = false;
    bool escaped = false;
    for (std::size_t i = 0; i < content.size(); ++i)
    {
        const char c = content[i];
        if (inString)
        {
            out.push_back(c);
            if (escaped)
            {
                escaped = false;
            }
            else if (c == '\\')
            {
                escaped = true;
            }
            else if (c == '"')
            {
                inString = false;
            }
            continue;
        }
        if (c == '"')
        {
            inString = true;
            out.push_back(c);
            continue;
        }
        if (c == '/' && i + 1 < content.size())
        {
            const char next = content[i + 1];
            if (next == '/')
            {
                while (i < content.size() && content[i] != '\n')
                {
                    ++i;
                }
                if (i < content.size())
                {
                    out.push_back('\n');
                }
                continue;
            }
            if (next == '*')
            {
                i += 2;
                while (i + 1 < content.size() &&
                       !(content[i] == '*' && content[i + 1] == '/'))
                {
                    ++i;
                }
                i += 1;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}
}  // namespace

JsonValue JsonConfigAdapter::getJson(const std::string &content) const
    noexcept(false)
{
    JsonValue root;
    std::string error;
    if (drogon::detail::tryParseJsonFast(content, root, &error))
    {
        return root;
    }
    const std::string stripped = stripJsonComments(content);
    std::string retryError;
    if (stripped != content &&
        drogon::detail::tryParseJsonFast(stripped, root, &retryError))
    {
        return root;
    }
    throw std::runtime_error(error);
}

std::vector<std::string> JsonConfigAdapter::getExtensions() const
{
    return {"json"};
}

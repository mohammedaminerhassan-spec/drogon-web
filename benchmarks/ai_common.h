// Shared helpers for the AI (NVIDIA NIM) benchmark endpoint used by the
// Drogon and cinatra benchmark servers. All servers send the same prompt to
// the same model and return only the model's message content, so the
// comparison measures the HTTP stack, not the model.
#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

namespace ai_bench
{
inline constexpr std::string_view kPrompt = "Reply with exactly the word: pong";

struct Config
{
    std::string baseUrl;
    std::string model;
    std::string apiKey;
};

inline Config configFromEnv()
{
    Config cfg;
    const char *base = std::getenv("NVIDIA_BASE_URL");
    cfg.baseUrl = base && *base ? base : "https://integrate.api.nvidia.com";
    while (!cfg.baseUrl.empty() && cfg.baseUrl.back() == '/')
        cfg.baseUrl.pop_back();
    const char *model = std::getenv("NVIDIA_MODEL");
    cfg.model = model && *model ? model : "qwen/qwen4-35b-a3b";
    const char *key = std::getenv("NVIDIA_API_KEY");
    cfg.apiKey = key ? key : "";
    return cfg;
}

inline const Config &config()
{
    static const Config cfg = configFromEnv();
    return cfg;
}

inline std::string url()
{
    return config().baseUrl + "/v1/chat/completions";
}

inline std::string requestBody()
{
    return R"({"model":")" + config().model +
           R"(","messages":[{"role":"user","content":")" +
           std::string(kPrompt) +
           R"("}],"max_tokens":8,"temperature":0})";
}

// Extracts choices[0].message.content from the OpenAI-style chat completion
// response. Deliberately identical in every benchmark server.
inline std::string extractContent(std::string_view body)
{
    constexpr std::string_view key = R"("content")";
    auto pos = body.find(key);
    if (pos == std::string_view::npos)
        return {};
    pos = body.find(':', pos + key.size());
    if (pos == std::string_view::npos)
        return {};
    ++pos;
    while (pos < body.size() &&
           (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\n' ||
            body[pos] == '\r'))
        ++pos;
    if (pos >= body.size() || body[pos] != '"')
        return {};
    ++pos;
    std::string out;
    while (pos < body.size())
    {
        const char c = body[pos++];
        if (c == '\\' && pos < body.size())
        {
            const char esc = body[pos++];
            switch (esc)
            {
                case 'n':
                    out += '\n';
                    break;
                case 't':
                    out += '\t';
                    break;
                case 'r':
                    out += '\r';
                    break;
                case '"':
                    out += '"';
                    break;
                case '\\':
                    out += '\\';
                    break;
                case 'u':
                    if (pos + 4 <= body.size())
                        pos += 4;
                    out += '?';
                    break;
                default:
                    out += esc;
            }
        }
        else if (c == '"')
        {
            return out;
        }
        else
        {
            out += c;
        }
    }
    return out;
}
}  // namespace ai_bench

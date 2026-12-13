#pragma once

#include <drogon/utils/Utilities.h>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace notify
{
inline bool parseStripeTimestamp(std::string_view header, int64_t &out)
{
    size_t pos = 0;
    while (pos < header.size())
    {
        const size_t comma = header.find(',', pos);
        const std::string_view pair =
            comma == std::string_view::npos
                ? header.substr(pos)
                : header.substr(pos, comma - pos);
        const size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == "t")
        {
            const std::string_view digits = pair.substr(eq + 1);
            if (digits.empty())
                return false;
            int64_t value = 0;
            for (const char ch : digits)
            {
                if (ch < '0' || ch > '9')
                    return false;
                if (value > ((std::numeric_limits<int64_t>::max)() - 9) / 10)
                    return false;
                value = value * 10 + (ch - '0');
            }
            out = value;
            return true;
        }
        if (comma == std::string_view::npos)
            break;
        pos = comma + 1;
    }
    return false;
}
inline std::vector<std::string_view> stripeSignatures(
    std::string_view header)
{
    std::vector<std::string_view> out;
    size_t pos = 0;
    while (pos < header.size())
    {
        const size_t comma = header.find(',', pos);
        const std::string_view pair =
            comma == std::string_view::npos
                ? header.substr(pos)
                : header.substr(pos, comma - pos);
        const size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == "v1")
            out.push_back(pair.substr(eq + 1));
        if (comma == std::string_view::npos)
            break;
        pos = comma + 1;
    }
    return out;
}

inline bool verifyStripeSignature(std::string_view payloadBody,
                                  std::string_view header,
                                  std::string_view secret,
                                  int64_t toleranceSeconds,
                                  int64_t nowUnixSeconds,
                                  std::string *errorOut = nullptr)
{
    auto fail = [errorOut](const char *message) {
        if (errorOut)
            *errorOut = message;
        return false;
    };
    if (secret.empty())
        return fail("stripe secret is empty");
    int64_t timestamp = 0;
    if (!parseStripeTimestamp(header, timestamp))
        return fail("stripe header has no valid timestamp");
    const int64_t delta = nowUnixSeconds >= timestamp
                              ? nowUnixSeconds - timestamp
                              : timestamp - nowUnixSeconds;
    if (delta > toleranceSeconds)
        return fail("stripe timestamp outside tolerance window");

    std::string signedContent;
    signedContent.reserve(24 + payloadBody.size());
    signedContent.append(std::to_string(timestamp));
    signedContent.push_back('.');
    signedContent.append(payloadBody);
    std::string expected =
        utils::hmacSha256Hex(std::string(secret), signedContent);
    for (char &ch : expected)
    {
        if (ch >= 'A' && ch <= 'F')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    for (const std::string_view candidate : stripeSignatures(header))
    {
        if (utils::constantTimeEqual(candidate, expected))
            return true;
    }
    return fail("stripe signature mismatch");
}

}
}

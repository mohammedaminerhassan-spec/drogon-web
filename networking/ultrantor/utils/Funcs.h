#pragma once
#include <algorithm>
#include <vector>
#include <cstdint>
namespace ultrantor
{
inline uint64_t hton64(uint64_t n)
{
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    return ((n & 0xffULL) << 56) | ((n & 0xff00ULL) << 40) |
           ((n & 0xff0000ULL) << 24) | ((n & 0xff000000ULL) << 8) |
           ((n >> 8) & 0xff000000ULL) | ((n >> 24) & 0xff0000ULL) |
           ((n >> 40) & 0xff00ULL) | ((n >> 56) & 0xffULL);
#elif defined(_WIN32)
    return ((n & 0xffULL) << 56) | ((n & 0xff00ULL) << 40) |
           ((n & 0xff0000ULL) << 24) | ((n & 0xff000000ULL) << 8) |
           ((n >> 8) & 0xff000000ULL) | ((n >> 24) & 0xff0000ULL) |
           ((n >> 40) & 0xff00ULL) | ((n >> 56) & 0xffULL);
#else
    static const int one = 1;
    static const char sig = *(char *)&one;
    if (sig == 0)
        return n;
    char *ptr = reinterpret_cast<char *>(&n);
    std::reverse(ptr, ptr + sizeof(uint64_t));
    return n;
#endif
}
inline uint64_t ntoh64(uint64_t n)
{
    return hton64(n);
}
inline std::vector<std::string> splitString(const std::string &s,
                                            const std::string &delimiter,
                                            bool acceptEmptyString = false)
{
    if (delimiter.empty())
        return std::vector<std::string>{};
    std::vector<std::string> v;
    size_t last = 0;
    size_t next = 0;
    while ((next = s.find(delimiter, last)) != std::string::npos)
    {
        if (next > last || acceptEmptyString)
            v.push_back(s.substr(last, next - last));
        last = next + delimiter.length();
    }
    if (s.length() > last || acceptEmptyString)
        v.push_back(s.substr(last));
    return v;
}
}

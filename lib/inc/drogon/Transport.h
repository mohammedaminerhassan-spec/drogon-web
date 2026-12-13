#pragma once

#include <string_view>

namespace drogon
{
enum class Transport
{
    kTcp,
    kTls,
    kQuic,
};

inline std::string_view to_string_view(Transport transport)
{
    switch (transport)
    {
        case Transport::kTcp:
            return "tcp";
        case Transport::kTls:
            return "tls";
        case Transport::kQuic:
            return "quic";
    }
    return "unknown";
}

inline bool isSecureTransport(Transport transport)
{
    return transport == Transport::kTls || transport == Transport::kQuic;
}

}

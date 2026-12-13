#pragma once

#include <string_view>

namespace drogon
{
// Listener transport kinds known to the framework.
//
// kTcp and kTls are served by HttpServer on top of the trantor TCP
// server. kQuic is a UDP based transport with integrated TLS 1.3:
// Http3Server (lib/src/http3, only when USE_HTTP3 is defined) is the
// current QUIC listener seam. It advertises itself with Alt-Svc, so
// clients can discover the QUIC port from a TCP or TLS response.
//
// This header is the single vocabulary for listener selection code.
// Nothing here wires a QUIC listener into HttpServer; code that
// picks a listener should switch on Transport and construct the
// matching server object.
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
    // QUIC has TLS 1.3 built in, so both TLS transports are secure
    // by construction.
    return transport == Transport::kTls || transport == Transport::kQuic;
}

}

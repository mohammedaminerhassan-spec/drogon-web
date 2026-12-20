// Fuzzes the ultrantor HTTP/1.1 request parser with raw bytes — the actual
// network attack surface that fuzz_http_request_parse (multipart-body only)
// does not exercise.

#include <ultrantor/http/HttpParser.h>
#include <ultrantor/utils/MsgBuffer.h>

#include <cstddef>
#include <cstdint>

namespace
{
constexpr std::size_t kMaxInputSize = 64 * 1024;
constexpr std::size_t kChunkSize = 4096;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    if (size == 0 || size > kMaxInputSize)
        return 0;

    ultrantor::MsgBuffer buf;
    buf.append(reinterpret_cast<const char *>(data), size);

    ultrantor::http::HttpRequestParser parser;
    ultrantor::http::HttpRequestView view;
    std::size_t consumed = 0;
    const auto status = parser.parse(buf, view, consumed);
    (void)status;

    // Touch parsed metadata so header bookkeeping stays exercised.
    (void)view.headerCount();
    (void)view.findHeader("content-length");
    (void)view.findHeader("host");

    // Also exercise incremental feeding in kChunkSize pieces through a
    // fresh parser: the incomplete/partial-header paths never see full
    // inputs from the whole-buffer run above.
    ultrantor::http::HttpRequestParser incremental;
    ultrantor::http::HttpRequestView incrementalView;
    for (std::size_t offset = 0; offset < size; offset += kChunkSize)
    {
        ultrantor::MsgBuffer piece;
        const std::size_t chunk = offset + kChunkSize < size ? kChunkSize
                                                             : size - offset;
        piece.append(reinterpret_cast<const char *>(data) + offset, chunk);
        std::size_t consumedPiece = 0;
        (void)incremental.parse(piece, incrementalView, consumedPiece);
        if (consumedPiece == 0)
            break;
    }
    return 0;
}
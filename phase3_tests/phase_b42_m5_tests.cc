#include <drogon/HttpAppFramework.h>
#include <drogon/Sse.h>

#include "../lib/src/WebSocketConnectionImpl.h"

#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_checks;                                                     \
        if (!(cond))                                                    \
        {                                                               \
            ++g_failures;                                               \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__         \
                      << "  " << #cond << "\n";                         \
        }                                                               \
    } while (0)

using namespace drogon;

namespace
{

template <typename Fn>
void runSection(const char *name, Fn &&fn)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL section " << name << " threw: " << e.what()
                  << "\n";
    }
    catch (...)
    {
        ++g_checks;
        ++g_failures;
        std::cerr << "FAIL section " << name << " threw unknown\n";
    }
}

// ---------------- SSE parser caps ----------------

std::vector<std::string> collectData(SseParser &parser,
                                     const std::string &chunk)
{
    std::vector<std::string> out;
    parser.feed(chunk, [&out](const SseEventView &ev) {
        out.emplace_back(ev.data);
    });
    return out;
}

void sseParserTests()
{
    runSection("sse-normal", [] {
        SseParser parser;
        auto events = collectData(parser, "data: hello\n\n");
        CHECK(events.size() == 1);
        CHECK(events[0] == "hello");
        CHECK(!parser.discarding());
    });

    runSection("sse-line-cap-single-chunk", [] {
        SseParser parser;
        parser.setMaxLineBytes(10);
        // First line is 16 bytes (over the cap) and must be dropped
        // whole; the second event still parses.
        auto events =
            collectData(parser, "data: abcdefghij\ndata: ok\n\n");
        CHECK(events.size() == 1);
        CHECK(events[0] == "ok");
    });

    runSection("sse-line-cap-split-chunks", [] {
        SseParser parser;
        parser.setMaxLineBytes(10);
        auto e1 = collectData(parser, "data: abcdefghij");
        CHECK(e1.empty());
        CHECK(parser.discarding());
        auto e2 = collectData(parser, "klm\n");
        CHECK(e2.empty());
        auto e3 = collectData(parser, "data: ok\n\n");
        CHECK(e3.size() == 1);
        CHECK(e3[0] == "ok");
        CHECK(!parser.discarding());
    });

    runSection("sse-line-cap-crlf", [] {
        SseParser parser;
        parser.setMaxLineBytes(10);
        auto events = collectData(parser, "data: abcdefghij\r\ndata: ok\r\n\r\n");
        CHECK(events.size() == 1);
        CHECK(events[0] == "ok");
    });

    runSection("sse-event-cap-drops-whole-event", [] {
        SseParser parser;
        parser.setMaxEventBytes(8);
        auto e1 = collectData(parser, "data: 12345678\n");
        CHECK(e1.empty());
        CHECK(parser.discarding());
        // Remaining lines of the dropped event are ignored until the
        // blank dispatch line.
        auto e2 = collectData(parser, "data: x\n\n");
        CHECK(e2.empty());
        CHECK(!parser.discarding());
        auto e3 = collectData(parser, "data: hi\n\n");
        CHECK(e3.size() == 1);
        CHECK(e3[0] == "hi");
    });

    runSection("sse-event-cap-exact-fit", [] {
        SseParser parser;
        parser.setMaxEventBytes(9);
        // 8 value bytes plus the appended newline is exactly 9.
        auto events = collectData(parser, "data: 12345678\n\n");
        CHECK(events.size() == 1);
        CHECK(events[0] == "12345678");
    });

    runSection("sse-caps-disabled-with-zero", [] {
        SseParser parser;
        parser.setMaxLineBytes(0);
        parser.setMaxEventBytes(0);
        const std::string big(100000, 'x');
        auto events = collectData(parser, "data: " + big + "\n\n");
        CHECK(events.size() == 1);
        CHECK(events[0].size() == big.size());
    });

    runSection("sse-reset-clears-discarding", [] {
        SseParser parser;
        parser.setMaxEventBytes(4);
        auto e1 = collectData(parser, "data: toolong\n");
        CHECK(e1.empty());
        CHECK(parser.discarding());
        parser.reset();
        CHECK(!parser.discarding());
        auto e2 = collectData(parser, "data: ok\n\n");
        CHECK(e2.size() == 1);
        CHECK(e2[0] == "ok");
    });

    runSection("sse-vector-overload", [] {
        SseParser parser;
        std::vector<SseEventView> views;
        parser.feed("data: a\n\ndata: b\n\n", views);
        CHECK(views.size() == 2);
        std::vector<std::string> copied;
        for (const auto &view : views)
            copied.emplace_back(view.data);
        CHECK(copied.size() == 2);
        CHECK(copied[0] == "a");
        CHECK(copied[1] == "b");
    });
}

// ---------------- SSE emitter backpressure ----------------

void sseEmitterTests()
{
    runSection("sse-emitter-sink-accepts", [] {
        std::string received;
        SseEmitter emitter(
            [&received](std::string_view sv) {
                received.append(sv);
                return true;
            });
        CHECK(emitter.sendEvent("hello"));
        CHECK(received == SseEmitter::formatEvent({}, {}, "hello", {}));
        CHECK(!emitter.wouldBlock());
        CHECK(emitter.pendingBytes() == 0);
    });

    runSection("sse-emitter-probe-blocks", [] {
        std::string received;
        std::size_t underlying = 60;
        SseEmitter::Options options(64);
        options.pendingBytesProbe = [&underlying]() -> std::size_t {
            return underlying;
        };
        SseEmitter emitter(
            [&received](std::string_view sv) {
                received.append(sv);
                return true;
            },
            options);
        const std::string frame =
            SseEmitter::formatEvent({}, {}, "hello", {});
        CHECK(!emitter.sendEvent("hello"));
        CHECK(received.empty());
        CHECK(emitter.wouldBlock());
        CHECK(emitter.pendingBytes() == frame.size() + underlying);
        underlying = 0;
        CHECK(emitter.flush());
        CHECK(received == frame);
        CHECK(!emitter.wouldBlock());
        CHECK(emitter.pendingBytes() == 0);
    });

    runSection("sse-emitter-oversize-frame-bypasses-probe", [] {
        std::string received;
        SseEmitter::Options options(8);
        options.pendingBytesProbe = []() -> std::size_t {
            return 1000;
        };
        SseEmitter emitter(
            [&received](std::string_view sv) {
                received.append(sv);
                return true;
            },
            options);
        const std::string payload(20, 'y');
        CHECK(emitter.sendEvent(payload));
        CHECK(received ==
              SseEmitter::formatEvent({}, {}, payload, {}));
    });

    runSection("sse-emitter-buffered-path-with-probe", [] {
        std::string received;
        bool accept = false;
        std::size_t underlying = 0;
        SseEmitter::Options options(64);
        options.pendingBytesProbe = [&underlying]() -> std::size_t {
            return underlying;
        };
        SseEmitter emitter(
            [&accept, &received](std::string_view sv) {
                if (!accept)
                    return false;
                received.append(sv);
                return true;
            },
            options);
        const std::string frameA =
            SseEmitter::formatEvent({}, {}, "aa", {});
        const std::string frameB =
            SseEmitter::formatEvent({}, {}, "bb", {});
        CHECK(!emitter.sendEvent("aa"));
        CHECK(emitter.pendingBytes() == frameA.size());
        underlying = 1000;
        CHECK(!emitter.sendEvent("bb"));
        // Second frame must not be appended while over the mark.
        CHECK(emitter.pendingBytes() == frameA.size() + underlying);
        accept = true;
        underlying = 0;
        CHECK(emitter.sendEvent("bb"));
        CHECK(received == frameA + frameB);
        CHECK(emitter.pendingBytes() == 0);
    });

    runSection("sse-emitter-throwing-probe-is-zero", [] {
        std::string received;
        SseEmitter emitter(
            [&received](std::string_view sv) {
                received.append(sv);
                return true;
            });
        emitter.setPendingBytesProbe([]() -> std::size_t {
            throw std::runtime_error("probe failure");
        });
        CHECK(emitter.sendEvent("hello"));
        CHECK(!received.empty());
        CHECK(emitter.pendingBytes() == 0);
    });
}

// ---------------- WebSocket parser / permessage-deflate ----------------

std::string compressFresh(const std::string &in)
{
    z_stream zs{};
    CHECK(deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, -15, 8,
                       Z_DEFAULT_STRATEGY) == Z_OK);
    const uLong bound = deflateBound(&zs, static_cast<uLong>(in.size()));
    std::string out;
    out.resize(static_cast<size_t>(bound));
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    zs.next_out = reinterpret_cast<Bytef *>(out.data());
    zs.avail_out = static_cast<uInt>(bound);
    CHECK(deflate(&zs, Z_SYNC_FLUSH) == Z_OK);
    const size_t produced = static_cast<size_t>(zs.total_out);
    deflateEnd(&zs);
    out.resize(produced - 4);
    return out;
}

std::string makeFrame(bool fin,
                      bool rsv1,
                      unsigned char opcode,
                      const std::string &payload,
                      bool masked,
                      uint32_t maskWord)
{
    std::string frame;
    const unsigned char b0 = static_cast<unsigned char>(
        (fin ? 0x80 : 0) | (rsv1 ? 0x40 : 0) | (opcode & 0x0f));
    frame.push_back(static_cast<char>(b0));
    const unsigned char maskBit = masked ? 0x80 : 0;
    const size_t len = payload.size();
    if (len <= 125)
    {
        frame.push_back(static_cast<char>(maskBit | len));
    }
    else if (len <= 65535)
    {
        frame.push_back(static_cast<char>(maskBit | 126));
        frame.push_back(static_cast<char>((len >> 8) & 0xff));
        frame.push_back(static_cast<char>(len & 0xff));
    }
    else
    {
        frame.push_back(static_cast<char>(maskBit | 127));
        for (int shift = 56; shift >= 0; shift -= 8)
            frame.push_back(
                static_cast<char>((static_cast<uint64_t>(len) >> shift) &
                                  0xff));
    }
    if (masked)
    {
        unsigned char maskBytes[4];
        std::memcpy(maskBytes, &maskWord, sizeof(maskBytes));
        frame.append(reinterpret_cast<const char *>(maskBytes), 4);
        for (size_t i = 0; i < len; ++i)
        {
            frame.push_back(static_cast<char>(
                static_cast<unsigned char>(payload[i]) ^
                maskBytes[i % 4]));
        }
    }
    else
    {
        frame.append(payload);
    }
    return frame;
}

bool parseOne(WebSocketMessageParser &parser,
              trantor::MsgBuffer &buffer,
              bool isServer,
              std::string &message,
              WebSocketMessageType &type)
{
    if (!parser.parse(&buffer, isServer))
        return false;
    return parser.gotAll(message, type);
}

void webSocketParserTests()
{
    runSection("ws-unmasked-text", [] {
        WebSocketMessageParser parser;
        trantor::MsgBuffer buffer;
        const std::string frame =
            makeFrame(true, false, 1, "hello", false, 0);
        buffer.append(frame.data(), frame.size());
        std::string message;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(parseOne(parser, buffer, false, message, type));
        CHECK(type == WebSocketMessageType::Text);
        CHECK(message == "hello");
    });

    runSection("ws-masked-text", [] {
        WebSocketMessageParser parser;
        trantor::MsgBuffer buffer;
        const std::string frame =
            makeFrame(true, false, 1, "hello world", true, 0x12345678u);
        buffer.append(frame.data(), frame.size());
        std::string message;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(parseOne(parser, buffer, true, message, type));
        CHECK(type == WebSocketMessageType::Text);
        CHECK(message == "hello world");
    });

    runSection("ws-fragmented-masked", [] {
        WebSocketMessageParser parser;
        trantor::MsgBuffer buffer;
        const std::string f1 =
            makeFrame(false, false, 1, "Hel", true, 0xdeadbeefu);
        buffer.append(f1.data(), f1.size());
        std::string message;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(!parseOne(parser, buffer, true, message, type));
        const std::string f2 =
            makeFrame(true, false, 0, "lo", true, 0x0badf00du);
        buffer.append(f2.data(), f2.size());
        CHECK(parseOne(parser, buffer, true, message, type));
        CHECK(message == "Hello");
        CHECK(type == WebSocketMessageType::Text);
    });

    runSection("ws-binary-unmasked", [] {
        WebSocketMessageParser parser;
        trantor::MsgBuffer buffer;
        std::string payload;
        payload.push_back('\0');
        payload.push_back(static_cast<char>(0xff));
        payload.push_back('x');
        const std::string frame =
            makeFrame(true, false, 2, payload, false, 0);
        buffer.append(frame.data(), frame.size());
        std::string message;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(parseOne(parser, buffer, false, message, type));
        CHECK(type == WebSocketMessageType::Binary);
        CHECK(message == payload);
    });

    // One parser instance, three consecutive compressed messages:
    // exercises inflate stream reuse (reset per message) against
    // independently produced fresh-stream compressed inputs.
    runSection("ws-permessage-deflate-reuse", [] {
        WebSocketMessageParser parser;
        parser.setPermessageDeflateEnabled(true);
        const std::string payloads[3] = {
            std::string(500, 'a') + "first",
            std::string(300, 'b') + "second-message",
            "short but compressible compressible compressible payload",
        };
        for (const auto &original : payloads)
        {
            trantor::MsgBuffer buffer;
            const std::string frame = makeFrame(
                true, true, 1, compressFresh(original), false, 0);
            buffer.append(frame.data(), frame.size());
            std::string message;
            WebSocketMessageType type = WebSocketMessageType::Unknown;
            CHECK(parseOne(parser, buffer, false, message, type));
            CHECK(message == original);
            CHECK(type == WebSocketMessageType::Text);
        }
    });

    runSection("ws-permessage-deflate-over-cap", [] {
        app().setClientMaxWebSocketMessageSize(16);
        WebSocketMessageParser parser;
        parser.setPermessageDeflateEnabled(true);
        trantor::MsgBuffer buffer;
        const std::string original(100, 'b');
        const std::string frame =
            makeFrame(true, true, 1, compressFresh(original), false, 0);
        buffer.append(frame.data(), frame.size());
        std::string message;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(!parseOne(parser, buffer, false, message, type));
        app().setClientMaxWebSocketMessageSize(1024 * 1024);
    });
}

}  // namespace

int main()
{
    sseParserTests();
    sseEmitterTests();
    webSocketParserTests();
    std::cout << "phase_b42_m5_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}

#include <drogon/HttpAppFramework.h>
#include <drogon/Sse.h>

#include "../lib/src/WebSocketConnectionImpl.h"

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/TcpConnection.h>
#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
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
              ultrantor::MsgBuffer &buffer,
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
        ultrantor::MsgBuffer buffer;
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
        ultrantor::MsgBuffer buffer;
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
        ultrantor::MsgBuffer buffer;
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
        ultrantor::MsgBuffer buffer;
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
            ultrantor::MsgBuffer buffer;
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
        ultrantor::MsgBuffer buffer;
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

// ---------------- B4-3: SPEC-D passthrough + SSE auto-probe ----------------

class FakeAsyncStream : public ultrantor::AsyncStream
{
  public:
    bool send(const char *data, size_t len) override
    {
        if (!accept)
            return false;
        received.append(data, len);
        return true;
    }
    void close() override
    {
    }
    std::size_t pendingBytes() const override
    {
        return pending;
    }
    std::string received;
    std::size_t pending{0};
    bool accept{true};
};

ResponseStreamPtr makeStream(FakeAsyncStream **rawOut,
                             std::size_t pending,
                             bool accept = true)
{
    auto fake = std::make_unique<FakeAsyncStream>();
    fake->pending = pending;
    fake->accept = accept;
    *rawOut = fake.get();
    auto stream = std::make_unique<ResponseStream>(std::move(fake));
    stream->setRawMode(true);
    return stream;
}

void specDTests()
{
    runSection("specd-response-stream-passthrough", [] {
        FakeAsyncStream *raw = nullptr;
        auto stream = makeStream(&raw, 1234);
        CHECK(stream->pendingBytes() == 1234);
        raw->pending = 0;
        CHECK(stream->pendingBytes() == 0);
    });

    runSection("specd-auto-probe-blocks-and-drains", [] {
        auto [resp, emitter] =
            SseEmitter::newHttpResponse(SseEmitter::Options(64));
        FakeAsyncStream *raw = nullptr;
        resp->asyncStreamCallback()(makeStream(&raw, 1000));
        const std::string frame =
            SseEmitter::formatEvent({}, {}, "hello", {});
        // First probe reads 1000 queued bytes: support proven, the
        // frame is buffered instead of growing the queue.
        CHECK(!emitter->sendEvent("hello"));
        CHECK(raw->received.empty());
        CHECK(emitter->wouldBlock());
        CHECK(emitter->pendingBytes() == frame.size() + 1000);
        // Queue drains: proven stream reporting 0 is trusted empty.
        raw->pending = 0;
        CHECK(emitter->flush());
        CHECK(raw->received == frame);
        CHECK(!emitter->wouldBlock());
        CHECK(emitter->pendingBytes() == 0);
    });

    runSection("specd-legacy-stream-never-proven", [] {
        auto [resp, emitter] =
            SseEmitter::newHttpResponse(SseEmitter::Options(64));
        FakeAsyncStream *raw = nullptr;
        resp->asyncStreamCallback()(makeStream(&raw, 0));
        // A stream that only ever reports 0 is indistinguishable
        // from a legacy one: auto-probe contributes nothing and the
        // frame goes straight out (legacy semantics).
        CHECK(emitter->sendEvent("hello"));
        CHECK(raw->received ==
              SseEmitter::formatEvent({}, {}, "hello", {}));
        CHECK(!emitter->wouldBlock());
    });

    runSection("specd-explicit-probe-precedence", [] {
        auto [resp, emitter] =
            SseEmitter::newHttpResponse(SseEmitter::Options(64));
        emitter->setPendingBytesProbe([]() -> std::size_t {
            return 0;
        });
        FakeAsyncStream *raw = nullptr;
        resp->asyncStreamCallback()(makeStream(&raw, 1000));
        // Explicit probe (0) wins over the stream's 1000 queued
        // bytes: auto-install must not happen.
        CHECK(emitter->sendEvent("hello"));
        CHECK(!raw->received.empty());
    });

    runSection("specd-explicit-probe-blocks", [] {
        auto [resp, emitter] =
            SseEmitter::newHttpResponse(SseEmitter::Options(64));
        emitter->setPendingBytesProbe([]() -> std::size_t {
            return 1000;
        });
        FakeAsyncStream *raw = nullptr;
        resp->asyncStreamCallback()(makeStream(&raw, 0));
        CHECK(!emitter->sendEvent("hello"));
        CHECK(raw->received.empty());
        emitter->setPendingBytesProbe(nullptr);
        CHECK(emitter->flush());
        CHECK(raw->received ==
              SseEmitter::formatEvent({}, {}, "hello", {}));
    });
}

// ---------------- B4-3: WS masked gather ----------------

class FakeTcpConnection : public ultrantor::TcpConnection
{
  public:
    FakeTcpConnection(ultrantor::EventLoop *loop, bool ssl)
        : loop_(loop),
          local_("127.0.0.1", 12345),
          peer_("127.0.0.1", 54321),
          ssl_(ssl)
    {
    }

    void send(const char *msg, size_t len) override
    {
        wire.append(msg, len);
    }
    void send(const void *msg, size_t len) override
    {
        wire.append(static_cast<const char *>(msg), len);
    }
    void send(const std::string &msg) override
    {
        wire.append(msg);
    }
    void send(std::string &&msg) override
    {
        wire.append(msg);
    }
    void send(const ultrantor::MsgBuffer &buffer) override
    {
        wire.append(buffer.peek(), buffer.readableBytes());
    }
    void send(ultrantor::MsgBuffer &&buffer) override
    {
        wire.append(buffer.peek(), buffer.readableBytes());
    }
    void send(const std::shared_ptr<std::string> &msgPtr) override
    {
        if (msgPtr)
            wire.append(*msgPtr);
    }
    void send(const std::shared_ptr<ultrantor::MsgBuffer> &msgPtr) override
    {
        if (msgPtr)
            wire.append(msgPtr->peek(), msgPtr->readableBytes());
    }
    void sendv(std::vector<ultrantor::IoSlice> &&slices) override
    {
        ++sendvCalls;
        for (const auto &slice : slices)
        {
            if (slice.data)
                wire.append(static_cast<const char *>(slice.data),
                            slice.size);
        }
    }
    void sendv(const ultrantor::IoSlice *slices, std::size_t count) override
    {
        ++sendvCalls;
        for (std::size_t i = 0; i < count; ++i)
        {
            if (slices[i].data)
                wire.append(static_cast<const char *>(slices[i].data),
                            slices[i].size);
        }
    }
    void sendFile(const char *, long long, long long) override
    {
    }
    void sendFile(const wchar_t *, long long, long long) override
    {
    }
    void sendStream(std::function<std::size_t(char *, std::size_t)> /*callback*/) override
    {
    }
    ultrantor::AsyncStreamPtr sendAsyncStream(bool) override
    {
        return nullptr;
    }
    const ultrantor::InetAddress &localAddr() const override
    {
        return local_;
    }
    const ultrantor::InetAddress &peerAddr() const override
    {
        return peer_;
    }
    bool connected() const override
    {
        return connected_;
    }
    bool disconnected() const override
    {
        return !connected_;
    }
    void setHighWaterMarkCallback(
        const ultrantor::HighWaterMarkCallback &, size_t) override
    {
    }
    void setTcpNoDelay(bool) override
    {
    }
    void shutdown() override
    {
        connected_ = false;
    }
    void forceClose() override
    {
        connected_ = false;
    }
    ultrantor::EventLoop *getLoop() override
    {
        return loop_;
    }
    std::string applicationProtocol() const override
    {
        return "";
    }
    void keepAlive() override
    {
    }
    bool isKeepAlive() override
    {
        return true;
    }
    size_t bytesSent() const override
    {
        return wire.size();
    }
    size_t bytesReceived() const override
    {
        return 0;
    }
    bool isSSLConnection() const override
    {
        return ssl_;
    }
    ultrantor::MsgBuffer *getRecvBuffer() override
    {
        return &recvBuffer_;
    }
    ultrantor::CertificatePtr peerCertificate() const override
    {
        return nullptr;
    }
    ultrantor::CertificatePtr localCertificate() const override
    {
        return nullptr;
    }
    std::string sniName() const override
    {
        return "";
    }
    void startEncryption(
        ultrantor::TLSPolicyPtr,
        bool,
        std::function<void(const ultrantor::TcpConnectionPtr &)> =
            nullptr) override
    {
    }
    void connectEstablished() override
    {
    }
    void connectDestroyed() override
    {
    }
    void enableKickingOff(size_t,
                          const std::shared_ptr<ultrantor::TimingWheel> &) override
    {
    }
    void forwardToTLSBuffer(ultrantor::MsgBuffer *) override
    {
    }

    std::string wire;
    int sendvCalls{0};

  private:
    ultrantor::EventLoop *loop_;
    ultrantor::InetAddress local_;
    ultrantor::InetAddress peer_;
    bool ssl_{false};
    bool connected_{true};
    ultrantor::MsgBuffer recvBuffer_;
};

std::string binaryPattern(std::size_t n, unsigned seed)
{
    std::string out;
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        out[i] = static_cast<char>((i * 31 + seed * 17) & 0xff);
    return out;
}

bool roundTripWire(const std::string &wire,
                   bool serverSide,
                   std::string &out,
                   WebSocketMessageType &type)
{
    WebSocketMessageParser parser;
    parser.setPermessageDeflateEnabled(true);
    ultrantor::MsgBuffer buffer;
    buffer.append(wire.data(), wire.size());
    return parseOne(parser, buffer, serverSide, out, type);
}

void webSocketSendTestsImpl()
{
    runSection("ws-masked-gather-roundtrip", [] {
        ultrantor::EventLoop loop;
        auto fake = std::make_shared<FakeTcpConnection>(&loop, false);
        auto impl = std::make_shared<WebSocketConnectionImpl>(fake, false);
        std::string out;
        WebSocketMessageType type = WebSocketMessageType::Unknown;

        const std::string payloadA = binaryPattern(5000, 1);
        impl->send(payloadA.data(), payloadA.size(),
                   WebSocketMessageType::Binary);
        CHECK(fake->sendvCalls >= 1);
        CHECK(roundTripWire(fake->wire, true, out, type));
        CHECK(type == WebSocketMessageType::Binary);
        CHECK(out == payloadA);
        fake->wire.clear();

        // Second large masked send reuses the scratch buffer.
        const std::string payloadB = binaryPattern(700, 2);
        impl->send(payloadB.data(), payloadB.size(),
                   WebSocketMessageType::Binary);
        CHECK(roundTripWire(fake->wire, true, out, type));
        CHECK(out == payloadB);
        fake->wire.clear();

        // Masked + permessage-deflate gather.
        impl->setPermessageDeflateEnabled(true);
        const std::string payloadC(4000, 'z');
        impl->send(payloadC.data(), payloadC.size(),
                   WebSocketMessageType::Binary);
        CHECK(roundTripWire(fake->wire, true, out, type));
        CHECK(out == payloadC);
        fake->wire.clear();

        // Incompressible payload with deflate on: falls back to a
        // plain masked frame, still through the gather path.
        const std::string payloadD = binaryPattern(3000, 3);
        impl->send(payloadD.data(), payloadD.size(),
                   WebSocketMessageType::Binary);
        CHECK(roundTripWire(fake->wire, true, out, type));
        CHECK(out == payloadD);
    });

    runSection("ws-masked-tls-contiguous", [] {
        ultrantor::EventLoop loop;
        auto fake = std::make_shared<FakeTcpConnection>(&loop, true);
        auto impl = std::make_shared<WebSocketConnectionImpl>(fake, false);
        const std::string payload = binaryPattern(5000, 4);
        impl->send(payload.data(), payload.size(),
                   WebSocketMessageType::Binary);
        // TLS connections keep the contiguous frame path (no sendv).
        CHECK(fake->sendvCalls == 0);
        std::string out;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(roundTripWire(fake->wire, true, out, type));
        CHECK(out == payload);
    });

    runSection("ws-unmasked-server-large", [] {
        ultrantor::EventLoop loop;
        auto fake = std::make_shared<FakeTcpConnection>(&loop, false);
        auto impl = std::make_shared<WebSocketConnectionImpl>(fake, true);
        const std::string payload = binaryPattern(5000, 5);
        impl->send(payload.data(), payload.size(),
                   WebSocketMessageType::Binary);
        CHECK(fake->sendvCalls >= 1);
        std::string out;
        WebSocketMessageType type = WebSocketMessageType::Unknown;
        CHECK(roundTripWire(fake->wire, false, out, type));
        CHECK(out == payload);
    });
}

void webSocketSendTests()
{
    // Earlier sections may have lazily created an EventLoop in the
    // main thread (drogon internals); ultrantor allows one EventLoop
    // per thread, so these sections run on a fresh thread.
    std::thread worker([]() { webSocketSendTestsImpl(); });
    worker.join();
}

}  // namespace

int main()
{
    sseParserTests();
    sseEmitterTests();
    webSocketParserTests();
    specDTests();
    webSocketSendTests();
    std::cout << "phase_b42_m5_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}

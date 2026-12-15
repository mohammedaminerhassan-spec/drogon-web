// Batch B4-2 / M2 regression tests: MSG_ZEROCOPY serialization,
// io_uring send ownership, and explicit-offset sendfile.
//
// Registration (parent owns CMake): build as its own executable with
// -DPHASE_B42_M2_STANDALONE_MAIN, or link into an existing test
// executable and call phaseB42M2TestsMain() from its main.
// Returns 0 on success, 1 on any failed check.

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/net/TcpServer.h>
#include <ultrantor/utils/MsgBuffer.h>

#include "../ultrantor/ultrantor/net/inner/BufferNode.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <cstdlib>
#endif

namespace
{
int g_checks = 0;
int g_failures = 0;

void reportCheck(bool ok, const char *expr, const char *file, int line)
{
    ++g_checks;
    if (!ok)
    {
        ++g_failures;
        std::cerr << "FAIL phase_b42_m2 " << file << ":" << line << "  "
                  << expr << "\n";
    }
}

std::string patternedBytes(size_t n, char base)
{
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i)
        out.push_back(
            static_cast<char>(static_cast<unsigned char>(base) + (i % 23)));
    return out;
}
} // namespace

#define CHECK_PHASE_B42_M2(cond) \
    reportCheck(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

namespace
{

// The file node must deliver exactly the requested
// [offset, offset+length) window across successive getData/retrieve
// steps. sendfile (explicit offset) and the read()/TLS fallbacks all
// depend on this accounting staying in sync.
void fileBufferNodeOffsetTest(const std::string &path,
                              const std::string &content)
{
    const long long offset = 1000;
    const long long length = 40000;
    auto node =
        ultrantor::BufferNode::newFileBufferNode(path.c_str(), offset, length);
    CHECK_PHASE_B42_M2(node->available());
    CHECK_PHASE_B42_M2(node->remainingBytes() == length);
    // B4-3: the cached next-send offset starts at the window offset
    // and advances exactly by the retrieved amounts.
    CHECK_PHASE_B42_M2(node->currentOffset() == offset);

    long long consumed = 0;
    for (int step = 0; step < 8 && node->remainingBytes() > 0; ++step)
    {
        const char *data = nullptr;
        size_t len = 0;
        node->getData(data, len);
        CHECK_PHASE_B42_M2(len > 0);
        if (len == 0)
            break;
        const size_t cmpLen =
            (std::min)(len, static_cast<size_t>(length - consumed));
        CHECK_PHASE_B42_M2(
            std::memcmp(data, content.data() + offset + consumed, cmpLen) ==
            0);
        if (step == 0)
        {
            // The default getSlices() must expose the same span.
            auto slices = node->getSlices();
            CHECK_PHASE_B42_M2(slices.size() == 1);
            if (slices.size() == 1)
            {
                CHECK_PHASE_B42_M2(slices[0].size == len);
                CHECK_PHASE_B42_M2(
                    std::memcmp(slices[0].data, data, len) == 0);
            }
        }
        node->retrieve(len);
        consumed += static_cast<long long>(len);
        CHECK_PHASE_B42_M2(node->remainingBytes() == length - consumed);
        CHECK_PHASE_B42_M2(node->currentOffset() == offset + consumed);
    }
    CHECK_PHASE_B42_M2(consumed == length);
    CHECK_PHASE_B42_M2(node->remainingBytes() == 0);
    CHECK_PHASE_B42_M2(node->currentOffset() == offset + length);
}

void loopbackTransferTest(const std::string &path,
                          const std::string &fileContent)
{
    constexpr long long kFileOffset = 100000;
    constexpr long long kFileLength = 150000;
    const std::string expectedFileSlice =
        fileContent.substr(static_cast<size_t>(kFileOffset),
                           static_cast<size_t>(kFileLength));

    // Three chunks above the 64 KiB zerocopy/io_uring threshold. The
    // server pauses reading briefly so the client write queue stays
    // non-empty across several write-callback turns (the window in
    // which a second zerocopy or io_uring submission of an already
    // outstanding buffer used to be possible). End-to-end byte
    // equality is the assertion: any duplicate, dropped, or
    // reordered chunk breaks it.
    const std::string chunkA = patternedBytes(200 * 1024, 'a');
    const std::string chunkB = patternedBytes(200 * 1024, 'A');
    const std::string chunkC = patternedBytes(200 * 1024, '0');
    const std::string expectedChunks = chunkA + chunkB + chunkC;

    struct State
    {
        std::string serverReceived;
        std::string clientReceived;
        bool chunksSent{false};
        bool fileSent{false};
        bool finished{false};
    };
    State state;

    ultrantor::EventLoop loop;
    auto server = std::make_shared<ultrantor::TcpServer>(
        &loop, ultrantor::InetAddress("127.0.0.1", 18247), "phase-b42-m2");
    server->setZeroCopyEnabled(true);
    server->setConnectionCallback(
        [&loop](const ultrantor::TcpConnectionPtr &conn) {
            conn->pauseReading();
            loop.runAfter(0.8, [conn]() { conn->resumeReading(); });
        });
    server->setRecvMessageCallback(
        [&state, &path](const ultrantor::TcpConnectionPtr &conn,
                        ultrantor::MsgBuffer *buf) {
            state.serverReceived.append(buf->peek(), buf->readableBytes());
            buf->retrieveAll();
            if (!state.fileSent &&
                state.serverReceived.size() >=
                    static_cast<size_t>(600 * 1024))
            {
                state.fileSent = true;
                conn->sendFile(path.c_str(), kFileOffset, kFileLength);
            }
        });
    server->start();

    auto client = std::make_shared<ultrantor::TcpClient>(
        &loop, ultrantor::InetAddress("127.0.0.1", 18247), "phase-b42-m2-client");
    client->setZeroCopyEnabled(true);
    client->setConnectionCallback(
        [&loop, &state, &chunkA, &chunkB, &chunkC](
            const ultrantor::TcpConnectionPtr &conn) {
            if (!conn->connected())
                return;
            loop.runAfter(0.3, [&state, conn, &chunkA, &chunkB, &chunkC]() {
                state.chunksSent = true;
                conn->send(chunkA);
                conn->send(chunkB);
                conn->send(chunkC);
            });
        });
    client->setMessageCallback(
        [&state](const ultrantor::TcpConnectionPtr &, ultrantor::MsgBuffer *buf) {
            state.clientReceived.append(buf->peek(), buf->readableBytes());
            buf->retrieveAll();
        });
    client->connect();

    const auto finishLoop = [&]() {
        if (state.finished)
            return;
        state.finished = true;
        loop.queueInLoop([&client, &server, &loop]() {
            client.reset();
            server.reset();
            loop.quit();
        });
    };
    // Watchdog: a hang must fail the test, not stall CI forever.
    loop.runAfter(15.0, finishLoop);
    loop.runEvery(0.05, [&state, &finishLoop, &expectedFileSlice]() {
        if (state.clientReceived.size() >= expectedFileSlice.size())
            finishLoop();
    });

    loop.loop();

    CHECK_PHASE_B42_M2(state.chunksSent);
    CHECK_PHASE_B42_M2(state.fileSent);
    CHECK_PHASE_B42_M2(state.serverReceived == expectedChunks);
    CHECK_PHASE_B42_M2(state.clientReceived == expectedFileSlice);
}

// B4-3 SPEC-B/SPEC-C signatures must exist with the exact agreed
// spellings (SSLContextPtr = std::shared_ptr<SSLContext>).
void specSignatureTest()
{
    using StartEncryption4 =
        void (ultrantor::TcpConnection::*)(ultrantor::TLSPolicyPtr,
                                         bool,
                                         ultrantor::SSLContextPtr,
                                         std::function<void(
                                             const ultrantor::TcpConnectionPtr &)>);
    auto startEncryption4 =
        static_cast<StartEncryption4>(&ultrantor::TcpConnection::startEncryption);
    CHECK_PHASE_B42_M2(startEncryption4 != nullptr);
    using SendvPtrCount =
        void (ultrantor::TcpConnection::*)(const ultrantor::IoSlice *, std::size_t);
    auto sendvPtrCount =
        static_cast<SendvPtrCount>(&ultrantor::TcpConnection::sendv);
    CHECK_PHASE_B42_M2(sendvPtrCount != nullptr);
}

std::string concatSlices(const std::vector<ultrantor::IoSlice> &slices)
{
    std::string out;
    for (const auto &slice : slices)
        out.append(static_cast<const char *>(slice.data), slice.size);
    return out;
}

// B4-3 slab-backed memory node: appends must never move bytes
// already handed out (the anti-realloc invariant zerocopy and
// io_uring submissions rely on), slices must reassemble byte-exact,
// and pool reuse must reset cleanly.
void memBufferNodeSlabTest()
{
    auto node = ultrantor::BufferNode::newMemBufferNode();
    const std::string part1 = patternedBytes(70000, 'a');
    const std::string part2 = patternedBytes(100000, 'A');
    const std::string part3 = patternedBytes(34568, '0');
    const std::string expected = part1 + part2 + part3;

    node->append(part1.data(), part1.size());
    auto firstSlices = node->getSlices();
    CHECK_PHASE_B42_M2(!firstSlices.empty());
    const void *firstSliceAddr =
        firstSlices.empty() ? nullptr : firstSlices[0].data;

    node->append(part2.data(), part2.size());
    node->append(part3.data(), part3.size());
    CHECK_PHASE_B42_M2(node->remainingBytes() ==
                       static_cast<long long>(expected.size()));
    CHECK_PHASE_B42_M2(node->capacityBytes() >= expected.size());
    // Size-class slabs (4/16/64 KiB) since Phase-1: capacity is a
    // whole number of 4 KiB pages, not necessarily 64 KiB multiples.
    CHECK_PHASE_B42_M2(node->capacityBytes() % (4 * 1024) == 0);

    auto slices = node->getSlices();
    CHECK_PHASE_B42_M2(slices.size() >= 3);
    for (const auto &slice : slices)
        CHECK_PHASE_B42_M2(slice.size <= 64 * 1024);
    CHECK_PHASE_B42_M2(concatSlices(slices) == expected);
    // The first slab address must be unchanged by later appends.
    CHECK_PHASE_B42_M2(!slices.empty() && slices[0].data == firstSliceAddr);

    // Single-span view is bounded by one slab and matches prefix.
    const char *data = nullptr;
    size_t len = 0;
    node->getData(data, len);
    CHECK_PHASE_B42_M2(len > 0 && len <= 64 * 1024);
    CHECK_PHASE_B42_M2(len == 0 ||
                       std::memcmp(data, expected.data(), len) == 0);

    node->retrieve(100000);
    CHECK_PHASE_B42_M2(node->remainingBytes() ==
                       static_cast<long long>(expected.size() - 100000));
    CHECK_PHASE_B42_M2(concatSlices(node->getSlices()) ==
                       expected.substr(100000));

    node->retrieve((std::numeric_limits<size_t>::max)());
    CHECK_PHASE_B42_M2(node->remainingBytes() == 0);
    CHECK_PHASE_B42_M2(node->getSlices().empty());

    // Append after full consumption (cursor at chain end, no
    // prepareForReuse in between) must re-anchor correctly.
    const std::string tail = patternedBytes(9000, 'q');
    node->append(tail.data(), tail.size());
    CHECK_PHASE_B42_M2(concatSlices(node->getSlices()) == tail);
    node->retrieve((std::numeric_limits<size_t>::max)());

    // Pool-reuse reset path.
    node->prepareForReuse();
    const std::string again = patternedBytes(5000, 'x');
    node->append(again.data(), again.size());
    CHECK_PHASE_B42_M2(concatSlices(node->getSlices()) == again);
}

// B4-3 SPEC-C: sendv(const IoSlice*, count) consumes synchronously
// in-loop (buffers may be reused immediately) and copies off-loop.
void sendvPtrCountTest()
{
    const std::string inLoopA = patternedBytes(70000, 'a');
    const std::string inLoopB = patternedBytes(50000, 'A');
    const std::string inLoopC = patternedBytes(130000, '0');
    const std::string offLoop = patternedBytes(80000, 'Z');
    const std::string expected =
        inLoopA + inLoopB + inLoopC + offLoop;

    struct State
    {
        std::string serverReceived;
        bool inLoopSent{false};
        bool finished{false};
    };
    State state;

    ultrantor::EventLoop loop;
    auto server = std::make_shared<ultrantor::TcpServer>(
        &loop, ultrantor::InetAddress("127.0.0.1", 18248), "phase-b43-m2-sendv");
    server->setRecvMessageCallback(
        [&state](const ultrantor::TcpConnectionPtr &, ultrantor::MsgBuffer *buf) {
            state.serverReceived.append(buf->peek(), buf->readableBytes());
            buf->retrieveAll();
        });
    server->start();

    auto client = std::make_shared<ultrantor::TcpClient>(
        &loop,
        ultrantor::InetAddress("127.0.0.1", 18248),
        "phase-b43-m2-sendv-client");
    std::thread offLoopThread;
    client->setConnectionCallback(
        [&loop, &state, &inLoopA, &inLoopB, &inLoopC, &offLoop,
         &offLoopThread](const ultrantor::TcpConnectionPtr &conn) {
            if (!conn->connected())
                return;
            loop.runAfter(0.3, [&state, conn, &inLoopA, &inLoopB, &inLoopC,
                                &offLoop, &offLoopThread]() {
                std::string bufA = inLoopA;
                std::string bufB = inLoopB;
                std::string bufC = inLoopC;
                const ultrantor::IoSlice slices[3] = {
                    {bufA.data(), bufA.size()},
                    {bufB.data(), bufB.size()},
                    {bufC.data(), bufC.size()}};
                conn->sendv(slices, 3);
                state.inLoopSent = true;
                // Synchronous consumption: clobbering the buffers
                // right after the call must not affect the bytes
                // already handed to the connection.
                std::fill(bufA.begin(), bufA.end(), 'X');
                std::fill(bufB.begin(), bufB.end(), 'X');
                std::fill(bufC.begin(), bufC.end(), 'X');
                // Off-loop sender: the slice storage dies as soon
                // as this thread's sendv() returns.
                offLoopThread = std::thread([conn, offLoop]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(600));
                    std::string buf = offLoop;
                    const ultrantor::IoSlice slice{buf.data(), buf.size()};
                    conn->sendv(&slice, 1);
                });
            });
        });
    client->connect();

    const auto finishLoop = [&]() {
        if (state.finished)
            return;
        state.finished = true;
        loop.queueInLoop([&client, &server, &loop]() {
            client.reset();
            server.reset();
            loop.quit();
        });
    };
    loop.runAfter(15.0, finishLoop);
    loop.runEvery(0.05, [&state, &finishLoop, &expected]() {
        if (state.serverReceived.size() >= expected.size())
            finishLoop();
    });

    loop.loop();
    if (offLoopThread.joinable())
        offLoopThread.join();

    CHECK_PHASE_B42_M2(state.inLoopSent);
    CHECK_PHASE_B42_M2(state.serverReceived == expected);
}

// B4-3 SPEC-D: a TcpConnection-backed AsyncStream reports queued
// bytes while the peer is not reading, and drains to zero after.
void asyncStreamPendingTest()
{
    const std::string expected = patternedBytes(8 * 1024 * 1024, 'a');

    struct State
    {
        ultrantor::AsyncStreamPtr stream;
        std::string clientReceived;
        bool sawPending{false};
        bool finished{false};
    };
    State state;

    ultrantor::EventLoop loop;
    auto server = std::make_shared<ultrantor::TcpServer>(
        &loop,
        ultrantor::InetAddress("127.0.0.1", 18249),
        "phase-b43-m2-async");
    server->setConnectionCallback(
        [&loop, &state, &expected](const ultrantor::TcpConnectionPtr &conn) {
            if (!conn->connected())
                return;
            state.stream = conn->sendAsyncStream();
            auto *stream = state.stream.get();
            loop.runAfter(0.3, [stream, &expected]() {
                stream->send(expected.data(), expected.size());
            });
        });
    server->start();

    auto client = std::make_shared<ultrantor::TcpClient>(
        &loop,
        ultrantor::InetAddress("127.0.0.1", 18249),
        "phase-b43-m2-async-client");
    client->setConnectionCallback(
        [&loop](const ultrantor::TcpConnectionPtr &conn) {
            if (!conn->connected())
                return;
            conn->pauseReading();
            loop.runAfter(2.0, [conn]() { conn->resumeReading(); });
        });
    client->setMessageCallback(
        [&state](const ultrantor::TcpConnectionPtr &, ultrantor::MsgBuffer *buf) {
            state.clientReceived.append(buf->peek(), buf->readableBytes());
            buf->retrieveAll();
        });
    client->connect();

    const auto finishLoop = [&]() {
        if (state.finished)
            return;
        state.finished = true;
        loop.queueInLoop([&client, &server, &loop]() {
            client.reset();
            server.reset();
            loop.quit();
        });
    };
    loop.runAfter(20.0, finishLoop);
    loop.runEvery(0.05, [&state, &finishLoop, &expected]() {
        if (state.stream != nullptr && state.stream->pendingBytes() > 0)
            state.sawPending = true;
        if (state.clientReceived.size() >= expected.size())
            finishLoop();
    });

    loop.loop();

    CHECK_PHASE_B42_M2(state.stream != nullptr);
    CHECK_PHASE_B42_M2(state.sawPending);
    CHECK_PHASE_B42_M2(state.clientReceived == expected);
    CHECK_PHASE_B42_M2(state.stream == nullptr ||
                       state.stream->pendingBytes() == 0);
}

std::string writeTempFile(const std::string &content)
{
    const auto path = std::filesystem::temp_directory_path() /
                      "phase_b42_m2_file.bin";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    return path.string();
}
} // namespace

int phaseB42M2TestsMain()
{
    g_checks = 0;
    g_failures = 0;
#ifndef _WIN32
    // Exercise the io_uring send path when the poller supports it;
    // harmless no-op on builds/rings without it.
    ::setenv("ULTRANTOR_IO_URING_SEND_ZC", "1", 1);
#endif
    const std::string content = patternedBytes(300 * 1024, 'a');
    const std::string path = writeTempFile(content);

    fileBufferNodeOffsetTest(path, content);
    loopbackTransferTest(path, content);
    specSignatureTest();
    memBufferNodeSlabTest();
    sendvPtrCountTest();
    asyncStreamPendingTest();

    std::error_code ec;
    std::filesystem::remove(path, ec);

    std::cerr << "phase_b42_m2: " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0 ? 0 : 1;
}

#ifdef PHASE_B42_M2_STANDALONE_MAIN
int main()
{
    return phaseB42M2TestsMain();
}
#endif

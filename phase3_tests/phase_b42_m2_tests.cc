// Batch B4-2 / M2 regression tests: MSG_ZEROCOPY serialization,
// io_uring send ownership, and explicit-offset sendfile.
//
// Registration (parent owns CMake): build as its own executable with
// -DPHASE_B42_M2_STANDALONE_MAIN, or link into an existing test
// executable and call phaseB42M2TestsMain() from its main.
// Returns 0 on success, 1 on any failed check.

#include <trantor/net/EventLoop.h>
#include <trantor/net/InetAddress.h>
#include <trantor/net/TcpClient.h>
#include <trantor/net/TcpServer.h>
#include <trantor/utils/MsgBuffer.h>

#include "../trantor/trantor/net/inner/BufferNode.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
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
        trantor::BufferNode::newFileBufferNode(path.c_str(), offset, length);
    CHECK_PHASE_B42_M2(node->available());
    CHECK_PHASE_B42_M2(node->remainingBytes() == length);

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
        node->retrieve(len);
        consumed += static_cast<long long>(len);
        CHECK_PHASE_B42_M2(node->remainingBytes() == length - consumed);
    }
    CHECK_PHASE_B42_M2(consumed == length);
    CHECK_PHASE_B42_M2(node->remainingBytes() == 0);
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

    trantor::EventLoop loop;
    auto server = std::make_shared<trantor::TcpServer>(
        &loop, trantor::InetAddress("127.0.0.1", 18247), "phase-b42-m2");
    server->setZeroCopyEnabled(true);
    server->setConnectionCallback(
        [&loop](const trantor::TcpConnectionPtr &conn) {
            conn->pauseReading();
            loop.runAfter(0.8, [conn]() { conn->resumeReading(); });
        });
    server->setRecvMessageCallback(
        [&state, &path](const trantor::TcpConnectionPtr &conn,
                        trantor::MsgBuffer *buf) {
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

    auto client = std::make_shared<trantor::TcpClient>(
        &loop, trantor::InetAddress("127.0.0.1", 18247), "phase-b42-m2-client");
    client->setZeroCopyEnabled(true);
    client->setConnectionCallback(
        [&loop, &state, &chunkA, &chunkB, &chunkC](
            const trantor::TcpConnectionPtr &conn) {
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
        [&state](const trantor::TcpConnectionPtr &, trantor::MsgBuffer *buf) {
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
    ::setenv("TRANTOR_IO_URING_SEND_ZC", "1", 1);
#endif
    const std::string content = patternedBytes(300 * 1024, 'a');
    const std::string path = writeTempFile(content);

    fileBufferNodeOffsetTest(path, content);
    loopbackTransferTest(path, content);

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

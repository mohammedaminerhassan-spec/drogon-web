// phase_ub11_msgbuffer_tests.cc — standalone suite for the MsgBuffer
// hardening guards (phase UB-11, audit finding 3).
//
// Covers: the size_t overflow guard in ensureWritableBytes() (a
// wrapping readable+len+kBufferOffset used to yield a tiny allocation
// followed by a huge memcpy), read() on a never-allocated buffer
// (std::string(nullptr, 0) is UB), addInFront() with len 0 on a
// never-allocated buffer (nullptr arithmetic), and that buffers stay
// fully usable after a rejected oversized request.

#include <ultrantor/utils/MsgBuffer.h>

#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace
{

int g_failures = 0;

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << std::endl;                                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (false)

using ultrantor::MsgBuffer;

void testEnsureWritableBytesOverflowGuard()
{
    const size_t max = (std::numeric_limits<size_t>::max)();

    // Empty buffer: any len > max - kBufferOffset(8) wraps the
    // "needed" computation and must be rejected.
    {
        MsgBuffer buf;
        bool threw = false;
        try
        {
            buf.ensureWritableBytes(max);
        }
        catch (const std::length_error &)
        {
            threw = true;
        }
        CHECK(threw);
    }

    // With readable bytes present the wrap boundary shifts: 10 +
    // (max - 10) + 8 wraps, so max - 10 must be rejected.
    {
        MsgBuffer buf;
        buf.append("0123456789", 10);
        bool threw = false;
        try
        {
            buf.ensureWritableBytes(max - 10);
        }
        catch (const std::length_error &)
        {
            threw = true;
        }
        CHECK(threw);

        // The buffer must remain fully usable after a rejected
        // request (no corruption, indices intact).
        buf.append("abc", 3);
        CHECK(buf.readableBytes() == 13);
        CHECK(buf.read(13) == "0123456789abc");
        CHECK(buf.readableBytes() == 0);
    }

    // append() rejects oversized lengths before any memcpy.
    {
        MsgBuffer buf;
        buf.append("hello", 5);
        bool threw = false;
        try
        {
            buf.append("x", max);
        }
        catch (const std::length_error &)
        {
            threw = true;
        }
        CHECK(threw);
        CHECK(buf.readableBytes() == 5);
        CHECK(buf.read(5) == "hello");
    }

    // Legitimate growth still works (guard must not false-positive).
    {
        MsgBuffer buf;
        buf.ensureWritableBytes(100000);
        CHECK(buf.writableBytes() >= 100000);
        const std::string payload(50000, 'z');
        buf.append(payload);
        CHECK(buf.readableBytes() == 50000);
        CHECK(buf.read(50000) == payload);
    }
    std::cout << "[ub11] ensureWritableBytes overflow guard: done"
              << std::endl;
}

void testReadOnNeverAllocatedBuffer()
{
    MsgBuffer buf;  // never allocated: peek() is nullptr
    std::string s = buf.read(10);
    CHECK(s.empty());
    CHECK(buf.readableBytes() == 0);

    // After allocation and a full drain, read() still returns empty.
    buf.append("hi", 2);
    CHECK(buf.read(2) == "hi");
    std::string s2 = buf.read(5);
    CHECK(s2.empty());
    std::cout << "[ub11] read() on empty/never-allocated buffer: done"
              << std::endl;
}

void testAddInFrontGuards()
{
    MsgBuffer buf;
    // len == 0 with a null buffer must be a no-op, not nullptr
    // arithmetic + memcpy(nullptr, 0).
    buf.addInFront(nullptr, 0);
    CHECK(buf.readableBytes() == 0);

    buf.addInFront("ab", 2);
    buf.addInFront(nullptr, 0);  // no-op even with null buf, live buffer
    buf.addInFront("cd", 2);
    CHECK(buf.readableBytes() == 4);
    CHECK(buf.read(4) == "cdab");
    std::cout << "[ub11] addInFront len-0 / null-buf guards: done"
              << std::endl;
}

}  // namespace

int main()
{
    testEnsureWritableBytesOverflowGuard();
    testReadOnNeverAllocatedBuffer();
    testAddInFrontGuards();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub11_msgbuffer_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub11_msgbuffer_tests: ALL PASS" << std::endl;
    return 0;
}
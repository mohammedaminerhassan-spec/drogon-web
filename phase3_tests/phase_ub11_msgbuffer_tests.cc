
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

        buf.append("abc", 3);
        CHECK(buf.readableBytes() == 13);
        CHECK(buf.read(13) == "0123456789abc");
        CHECK(buf.readableBytes() == 0);
    }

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
    MsgBuffer buf;
    std::string s = buf.read(10);
    CHECK(s.empty());
    CHECK(buf.readableBytes() == 0);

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
    buf.addInFront(nullptr, 0);
    CHECK(buf.readableBytes() == 0);

    buf.addInFront("ab", 2);
    buf.addInFront(nullptr, 0);
    buf.addInFront("cd", 2);
    CHECK(buf.readableBytes() == 4);
    CHECK(buf.read(4) == "cdab");
    std::cout << "[ub11] addInFront len-0 / null-buf guards: done"
              << std::endl;
}

}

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
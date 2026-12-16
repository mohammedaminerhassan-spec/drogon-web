// phase_ub11_crypto_tests.cc — known-answer vectors for the hash
// wrappers used by ultrantor (phase UB-11, audit finding 6).
//
// The md5/sha256 word-assembly shifts used to run on promoted ints
// (undefined behavior for bytes >= 0x80); the vectors below include
// inputs whose every byte has the high bit set or is otherwise >=
// 0x80, so the fixed uint32_t arithmetic is exercised end to end.
//
// Note: ultrantor::utils::md5()/sha256() resolve to the OpenSSL-
// backed implementations when the library is built with a TLS
// provider and to the internal crypto/ sources otherwise; both must
// produce the same standard digests, so these vectors validate the
// public contract in either configuration.

#include <ultrantor/utils/Utilities.h>

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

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

// Single byte 0x80 — the minimal high-bit case for both the
// little-endian (md5) and big-endian (sha256) shift paths.
const std::vector<uint8_t> kHighBitSingle{0x80};
const char *kHighBitSingleMd5 =
    "8D39DD7EEF115EA6975446EF4082951F";
const char *kHighBitSingleSha256 =
    "76BE8B528D0075F7AAE98D6FA57A6D3C83AE480A8469E668D7B0AF968995AC71";

// 64-byte block starting with high-bit bytes (single-block transform
// plus padding path).
const std::vector<uint8_t> kHighBitBlock = {
    0xff, 0x80, 0x7f, 0x80, 0xc0, 0xde, 0x81, 0x00, 0x07, 0x0e,
    0x15, 0x1c, 0x23, 0x2a, 0x31, 0x38, 0x3f, 0x46, 0x4d, 0x54,
    0x5b, 0x62, 0x69, 0x70, 0x77, 0x7e, 0x85, 0x8c, 0x93, 0x9a,
    0xa1, 0xa8, 0xaf, 0xb6, 0xbd, 0xc4, 0xcb, 0xd2, 0xd9, 0xe0,
    0xe7, 0xee, 0xf5, 0xfc, 0x03, 0x0a, 0x11, 0x18, 0x1f, 0x26,
    0x2d, 0x34, 0x3b, 0x42, 0x49, 0x50, 0x57, 0x5e, 0x65, 0x6c,
    0x73, 0x7a, 0x81, 0x88};
const char *kHighBitBlockMd5 = "3778145B1509B65AA3B2A066C83F35DF";
const char *kHighBitBlockSha256 =
    "7CEEDC07BDD8D2B67224F1F5FC7EF3B1FBC9685760362955B671A85C5FCC9A53";

// 200 bytes (multi-block), every byte >= 0x80.
const std::vector<uint8_t> kHighBitMultiBlock = {
    0xd5, 0x92, 0x90, 0xc2, 0x95, 0xa1, 0xdc, 0xc1, 0x96, 0xe1,
    0x9e, 0xa0, 0xc0, 0xa8, 0xb0, 0xa1, 0xc2, 0x84, 0xe8, 0xc9,
    0xb2, 0x93, 0x8b, 0xda, 0xe8, 0xc5, 0x85, 0xdb, 0x92, 0xf3,
    0xd8, 0xc2, 0x97, 0x85, 0xa7, 0xca, 0xe9, 0x80, 0xc4, 0xe7,
    0xdf, 0xb1, 0x93, 0x83, 0x86, 0xe4, 0xd0, 0x8e, 0x9f, 0xe2,
    0xa5, 0xd2, 0x92, 0x85, 0xcd, 0xc2, 0x86, 0xb5, 0xda, 0xd0,
    0x9b, 0x81, 0xae, 0xa2, 0x88, 0xdb, 0x89, 0xbb, 0x81, 0xe6,
    0xb8, 0xc1, 0xbf, 0x81, 0xea, 0x81, 0x80, 0x88, 0xd3, 0x84,
    0xf4, 0xf6, 0xbb, 0xb0, 0xce, 0x85, 0xaf, 0x92, 0xb7, 0xe5,
    0xc4, 0xb3, 0xa6, 0xf4, 0xcb, 0xde, 0x82, 0xf0, 0xfa, 0xaa,
    0xda, 0x94, 0x8d, 0xb9, 0xaa, 0xe3, 0x93, 0x91, 0x9b, 0xcb,
    0xc1, 0xfe, 0xe2, 0xd6, 0xdb, 0xa5, 0xc6, 0xfe, 0xd3, 0x83,
    0xac, 0xf6, 0x83, 0x9c, 0xa1, 0x84, 0x9b, 0xcb, 0xb6, 0x8b,
    0xff, 0x8f, 0x8d, 0xa9, 0xa9, 0xe0, 0xe9, 0x81, 0x85, 0xeb,
    0xf2, 0x9e, 0xf6, 0xec, 0xa3, 0xc5, 0xd1, 0xd0, 0x98, 0xa6,
    0x97, 0x83, 0x9d, 0xf7, 0xfe, 0xe4, 0x91, 0xf1, 0x97, 0xa5,
    0xc7, 0xc7, 0xdb, 0x8f, 0xcc, 0xb2, 0xf0, 0xb8, 0xac, 0xfb,
    0xbb, 0xc5, 0xf9, 0xe7, 0x90, 0x8d, 0x80, 0x97, 0xf8, 0xdc,
    0xb3, 0xcb, 0xb3, 0x8f, 0xf4, 0xfb, 0xf1, 0x96, 0xaa, 0xc5,
    0xce, 0xf8, 0xe9, 0xdf, 0xa3, 0xab, 0xc3, 0xe6, 0x9f, 0xf1};
const char *kHighBitMultiBlockMd5 = "D247D7D9074327F204CF41BBE83C60E7";
const char *kHighBitMultiBlockSha256 =
    "8A0AA0A8A3627C3F2560928966FF9595D3E1C25B0C89F11769E153C8B40E75CC";

void checkHashes(const std::vector<uint8_t> &data,
                 const std::string &expectedMd5,
                 const std::string &expectedSha256,
                 const char *label)
{
    // Never pass a null pointer, even with len 0 (vector::data() on
    // an empty vector may be null; some backends inspect it).
    static const uint8_t emptyDummy = 0;
    const void *ptr = data.empty() ? static_cast<const void *>(&emptyDummy)
                                   : static_cast<const void *>(data.data());
    const auto md5 = ultrantor::utils::md5(ptr, data.size());
    const auto sha256 = ultrantor::utils::sha256(ptr, data.size());
    const std::string gotMd5 = ultrantor::utils::toHexString(md5);
    const std::string gotSha256 = ultrantor::utils::toHexString(sha256);
    if (gotMd5 != expectedMd5)
    {
        std::cerr << "FAIL md5 mismatch for " << label << ": got " << gotMd5
                  << ", expected " << expectedMd5 << std::endl;
        ++g_failures;
    }
    if (gotSha256 != expectedSha256)
    {
        std::cerr << "FAIL sha256 mismatch for " << label << ": got "
                  << gotSha256 << ", expected " << expectedSha256
                  << std::endl;
        ++g_failures;
    }
}

}  // namespace

int main()
{
    // Sanity anchors (well-known digests).
    checkHashes({}, "D41D8CD98F00B204E9800998ECF8427E",
                "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855",
                "empty input");
    const std::vector<uint8_t> abc{'a', 'b', 'c'};
    checkHashes(abc, "900150983CD24FB0D6963F7D28E17F72",
                "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD",
                "\"abc\"");

    // High-bit vectors (the finding-6 regression cases).
    checkHashes(kHighBitSingle, kHighBitSingleMd5, kHighBitSingleSha256,
                "single 0x80 byte");
    checkHashes(kHighBitBlock, kHighBitBlockMd5, kHighBitBlockSha256,
                "64-byte high-bit block");
    checkHashes(kHighBitMultiBlock, kHighBitMultiBlockMd5,
                kHighBitMultiBlockSha256, "200-byte high-bit multi-block");

    if (g_failures != 0)
    {
        std::cerr << "phase_ub11_crypto_tests: " << g_failures
                  << " FAILURE(s)" << std::endl;
        return 1;
    }
    std::cout << "phase_ub11_crypto_tests: ALL PASS" << std::endl;
    return 0;
}
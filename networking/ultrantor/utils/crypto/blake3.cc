#include "blake3.h"

#include <algorithm>
#include <cstring>

#if defined(__x86_64__) && \
    (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)
#define ULTRANTOR_BLAKE3_AVX2 1
#include <immintrin.h>
#else
#define ULTRANTOR_BLAKE3_AVX2 0
#endif

namespace ultrantor
{
namespace
{

constexpr std::size_t kBlockLen = 64;
constexpr std::size_t kChunkLen = 1024;

constexpr std::uint32_t kChunkStart = 1u << 0;
constexpr std::uint32_t kChunkEnd = 1u << 1;
[[maybe_unused]] constexpr std::uint32_t kParent = 1u << 2;
constexpr std::uint32_t kRoot = 1u << 3;
constexpr std::uint32_t kKeyedHash = 1u << 4;
constexpr std::uint32_t kDeriveKeyContext = 1u << 5;
constexpr std::uint32_t kDeriveKeyMaterial = 1u << 6;

constexpr std::array<std::uint32_t, 8> kIv = {
    0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU,
    0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U};

constexpr std::array<std::size_t, 16> kMsgPermutation = {
    2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8};

// Byte-swap only on big-endian hosts. The guard must test that
// __BYTE_ORDER__ is *defined* first: on MSVC neither it nor
// __ORDER_BIG_ENDIAN__ exists, and a bare
// `#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__` evaluates as 0 == 0 ->
// true, which would swap words on little-endian MSVC and produce
// non-spec digests. The portable fallback avoids __builtin_bswap32,
// which is not available on MSVC.
inline std::uint32_t bswap32IfBigEndian(std::uint32_t v) noexcept
{
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#if defined(__GNUC__) || defined(__clang__)
    v = __builtin_bswap32(v);
#else
    v = ((v & 0xFF000000U) >> 24) | ((v & 0x00FF0000) >> 8) |
        ((v & 0x0000FF00) << 8) | ((v & 0x000000FF) << 24);
#endif
#endif
    return v;
}

inline std::uint32_t load32Le(const std::uint8_t *p) noexcept
{
    std::uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return bswap32IfBigEndian(v);
}

inline void store32Le(std::uint8_t *p, std::uint32_t v) noexcept
{
    const std::uint32_t swapped = bswap32IfBigEndian(v);
    std::memcpy(p, &swapped, 4);
}

inline std::uint32_t rotr32(std::uint32_t x, unsigned n) noexcept
{
    return (x >> n) | (x << (32 - n));
}

inline void gScalar(std::array<std::uint32_t, 16> &state,
                    std::size_t a,
                    std::size_t b,
                    std::size_t c,
                    std::size_t d,
                    std::uint32_t mx,
                    std::uint32_t my) noexcept
{
    state[a] = state[a] + state[b] + mx;
    state[d] = rotr32(state[d] ^ state[a], 16);
    state[c] = state[c] + state[d];
    state[b] = rotr32(state[b] ^ state[c], 12);
    state[a] = state[a] + state[b] + my;
    state[d] = rotr32(state[d] ^ state[a], 8);
    state[c] = state[c] + state[d];
    state[b] = rotr32(state[b] ^ state[c], 7);
}

inline void roundScalar(std::array<std::uint32_t, 16> &state,
                        const std::array<std::uint32_t, 16> &m) noexcept
{
    gScalar(state, 0, 4, 8, 12, m[0], m[1]);
    gScalar(state, 1, 5, 9, 13, m[2], m[3]);
    gScalar(state, 2, 6, 10, 14, m[4], m[5]);
    gScalar(state, 3, 7, 11, 15, m[6], m[7]);
    gScalar(state, 0, 5, 10, 15, m[8], m[9]);
    gScalar(state, 1, 6, 11, 12, m[10], m[11]);
    gScalar(state, 2, 7, 8, 13, m[12], m[13]);
    gScalar(state, 3, 4, 9, 14, m[14], m[15]);
}

std::array<std::uint32_t, 16> compressScalar(
    const std::array<std::uint32_t, 8> &chainingValue,
    const std::array<std::uint32_t, 16> &blockWords,
    std::uint64_t counter,
    std::uint32_t blockLen,
    std::uint32_t flags) noexcept
{
    std::array<std::uint32_t, 16> state = {
        chainingValue[0], chainingValue[1], chainingValue[2],
        chainingValue[3], chainingValue[4], chainingValue[5],
        chainingValue[6], chainingValue[7], kIv[0], kIv[1],
        kIv[2],           kIv[3],           static_cast<std::uint32_t>(counter),
        static_cast<std::uint32_t>(counter >> 32), blockLen, flags};
    std::array<std::uint32_t, 16> block = blockWords;
    for (int round = 0; round < 7; ++round)
    {
        roundScalar(state, block);
        if (round != 6)
        {
            std::array<std::uint32_t, 16> permuted{};
            for (std::size_t i = 0; i < 16; ++i)
                permuted[i] = block[kMsgPermutation[i]];
            block = permuted;
        }
    }
    for (std::size_t i = 0; i < 8; ++i)
    {
        state[i] ^= state[i + 8];
        state[i + 8] ^= chainingValue[i];
    }
    return state;
}

void wordsFromBytes(const std::uint8_t *bytes,
                    std::uint32_t *words,
                    std::size_t wordCount) noexcept
{
    for (std::size_t i = 0; i < wordCount; ++i)
        words[i] = load32Le(bytes + 4 * i);
}

std::array<std::uint32_t, 8> keyWordsFrom(
    const std::array<std::uint8_t, 32> &key) noexcept
{
    std::array<std::uint32_t, 8> words{};
    wordsFromBytes(key.data(), words.data(), 8);
    return words;
}

#if ULTRANTOR_BLAKE3_AVX2
__attribute__((target("avx2"))) inline __m256i rotr256(__m256i x,
                                                       int n) noexcept
{
    return _mm256_or_si256(_mm256_srli_epi32(x, n),
                           _mm256_slli_epi32(x, 32 - n));
}

__attribute__((target("avx2"))) inline void g256(__m256i &a,
                                                 __m256i &b,
                                                 __m256i &c,
                                                 __m256i &d,
                                                 __m256i mx,
                                                 __m256i my) noexcept
{
    a = _mm256_add_epi32(_mm256_add_epi32(a, b), mx);
    d = rotr256(_mm256_xor_si256(d, a), 16);
    c = _mm256_add_epi32(c, d);
    b = rotr256(_mm256_xor_si256(b, c), 12);
    a = _mm256_add_epi32(_mm256_add_epi32(a, b), my);
    d = rotr256(_mm256_xor_si256(d, a), 8);
    c = _mm256_add_epi32(c, d);
    b = rotr256(_mm256_xor_si256(b, c), 7);
}
__attribute__((target("avx2"))) void chunkCvsAvx2(
    const std::uint8_t *const chunks[4],
    const std::uint64_t counters[4],
    const std::array<std::uint32_t, 8> &initialCv,
    std::uint32_t flags,
    std::array<std::uint32_t, 8> outCv[4]) noexcept
{
    __m256i cv[8];
    for (std::size_t i = 0; i < 8; ++i)
        cv[i] = _mm256_set1_epi32(static_cast<int>(initialCv[i]));

    const __m256i counterLow = _mm256_set_epi32(
        static_cast<int>(static_cast<std::uint32_t>(counters[3])),
        static_cast<int>(static_cast<std::uint32_t>(counters[2])),
        static_cast<int>(static_cast<std::uint32_t>(counters[1])),
        static_cast<int>(static_cast<std::uint32_t>(counters[0])),
        static_cast<int>(static_cast<std::uint32_t>(counters[3])),
        static_cast<int>(static_cast<std::uint32_t>(counters[2])),
        static_cast<int>(static_cast<std::uint32_t>(counters[1])),
        static_cast<int>(static_cast<std::uint32_t>(counters[0])));
    const __m256i counterHigh = _mm256_set_epi32(
        static_cast<int>(static_cast<std::uint32_t>(counters[3] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[2] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[1] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[0] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[3] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[2] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[1] >> 32)),
        static_cast<int>(static_cast<std::uint32_t>(counters[0] >> 32)));
    const __m256i blockLenVec = _mm256_set1_epi32(
        static_cast<int>(kBlockLen));

    for (std::size_t blockIdx = 0; blockIdx < kChunkLen / kBlockLen;
         ++blockIdx)
    {
        __m256i msg[16];
        for (std::size_t w = 0; w < 16; ++w)
        {
            const std::size_t off = blockIdx * kBlockLen + 4 * w;
            msg[w] = _mm256_set_epi32(
                static_cast<int>(load32Le(chunks[3] + off)),
                static_cast<int>(load32Le(chunks[2] + off)),
                static_cast<int>(load32Le(chunks[1] + off)),
                static_cast<int>(load32Le(chunks[0] + off)),
                static_cast<int>(load32Le(chunks[3] + off)),
                static_cast<int>(load32Le(chunks[2] + off)),
                static_cast<int>(load32Le(chunks[1] + off)),
                static_cast<int>(load32Le(chunks[0] + off)));
        }
        std::uint32_t blockFlags = flags;
        if (blockIdx == 0)
            blockFlags |= kChunkStart;
        if (blockIdx == kChunkLen / kBlockLen - 1)
            blockFlags |= kChunkEnd;
        const __m256i flagsVec =
            _mm256_set1_epi32(static_cast<int>(blockFlags));

        __m256i state[16];
        for (std::size_t i = 0; i < 8; ++i)
            state[i] = cv[i];
        for (std::size_t i = 0; i < 4; ++i)
            state[8 + i] = _mm256_set1_epi32(static_cast<int>(kIv[i]));
        state[12] = counterLow;
        state[13] = counterHigh;
        state[14] = blockLenVec;
        state[15] = flagsVec;

        __m256i m[16];
        std::memcpy(m, msg, sizeof(m));
        for (int round = 0; round < 7; ++round)
        {
            g256(state[0], state[4], state[8], state[12], m[0], m[1]);
            g256(state[1], state[5], state[9], state[13], m[2], m[3]);
            g256(state[2], state[6], state[10], state[14], m[4], m[5]);
            g256(state[3], state[7], state[11], state[15], m[6], m[7]);
            g256(state[0], state[5], state[10], state[15], m[8], m[9]);
            g256(state[1], state[6], state[11], state[12], m[10], m[11]);
            g256(state[2], state[7], state[8], state[13], m[12], m[13]);
            g256(state[3], state[4], state[9], state[14], m[14], m[15]);
            if (round != 6)
            {
                __m256i permuted[16];
                for (std::size_t i = 0; i < 16; ++i)
                    permuted[i] = m[kMsgPermutation[i]];
                std::memcpy(m, permuted, sizeof(m));
            }
        }
        for (std::size_t i = 0; i < 8; ++i)
        {
            state[i] = _mm256_xor_si256(state[i], state[i + 8]);
            cv[i] = state[i];
        }
    }
    for (std::size_t i = 0; i < 8; ++i)
    {
        alignas(32) std::uint32_t row[8];
        _mm256_store_si256(reinterpret_cast<__m256i *>(row), cv[i]);
        for (std::size_t lane = 0; lane < 4; ++lane)
            outCv[lane][i] = row[lane];
    }
}

bool cpuHasAvx2() noexcept
{
    return __builtin_cpu_supports("avx2") != 0;
}
#endif

}

Blake3::Blake3(const std::array<std::uint32_t, 8> &keyWords,
               std::uint32_t flags)
    : keyWords_(keyWords), flags_(flags)
{
    resetChunk(0);
}

Blake3::Blake3() : Blake3(kIv, 0)
{
}

Blake3::Blake3(const std::array<std::uint8_t, kKeyLen> &key)
    : Blake3(keyWordsFrom(key), kKeyedHash)
{
}

Blake3 Blake3::deriveKey(const char *context, std::size_t contextLen)
{
    Blake3 contextHasher(kIv, kDeriveKeyContext);
    contextHasher.update(context, contextLen);
    std::array<std::uint8_t, kKeyLen> contextKey{};
    contextHasher.final(contextKey.data(), contextKey.size());
    std::array<std::uint32_t, 8> contextKeyWords{};
    wordsFromBytes(contextKey.data(), contextKeyWords.data(), 8);
    return Blake3(contextKeyWords, kDeriveKeyMaterial);
}

void Blake3::resetChunk(std::uint64_t chunkCounter)
{
    chunk_ = ChunkState{};
    chunk_.chainingValue = keyWords_;
    chunk_.chunkCounter = chunkCounter;
    chunk_.flags = flags_;
}

Blake3::Output Blake3::chunkOutput() const
{
    Output out;
    out.inputChainingValue = chunk_.chainingValue;
    wordsFromBytes(chunk_.block.data(), out.blockWords.data(), 16);
    out.counter = chunk_.chunkCounter;
    out.blockLen = chunk_.blockLen;
    out.flags = chunk_.flags |
                (chunk_.blocksCompressed == 0 ? kChunkStart : 0) |
                kChunkEnd;
    return out;
}

std::array<std::uint32_t, 8> Blake3::outputChainingValue(
    const Output &output) const
{
    const auto compressed = compressScalar(output.inputChainingValue,
                                           output.blockWords,
                                           output.counter,
                                           output.blockLen,
                                           output.flags);
    std::array<std::uint32_t, 8> cv{};
    for (std::size_t i = 0; i < 8; ++i)
        cv[i] = compressed[i];
    return cv;
}

void Blake3::addChunkChainingValue(std::array<std::uint32_t, 8> newCv,
                                   std::uint64_t totalChunks)
{
    while ((totalChunks & 1u) == 0)
    {
        const auto leftCv = cvStack_[--cvStackLen_];
        newCv = outputChainingValue(parentOutput(leftCv, newCv));
        totalChunks >>= 1;
    }
    cvStack_[cvStackLen_++] = newCv;
}

void Blake3::update(const void *data, std::size_t len)
{
    const auto *input = static_cast<const std::uint8_t *>(data);
    while (len > 0)
    {
        if (chunk_.len() == kChunkLen)
        {
            const auto chunkCv = outputChainingValue(chunkOutput());
            const std::uint64_t totalChunks = chunk_.chunkCounter + 1;
            addChunkChainingValue(chunkCv, totalChunks);
            resetChunk(totalChunks);
        }
        const std::size_t want = kChunkLen - chunk_.len();
        const std::size_t take = std::min(want, len);
        const std::uint8_t *in = input;
        std::size_t remaining = take;
        while (remaining > 0)
        {
            if (chunk_.blockLen == kBlockLen)
            {
                std::array<std::uint32_t, 16> blockWords{};
                wordsFromBytes(chunk_.block.data(), blockWords.data(), 16);
                const auto compressed = compressScalar(
                    chunk_.chainingValue,
                    blockWords,
                    chunk_.chunkCounter,
                    static_cast<std::uint32_t>(kBlockLen),
                    chunk_.flags | (chunk_.blocksCompressed == 0
                                        ? kChunkStart
                                        : 0));
                for (std::size_t i = 0; i < 8; ++i)
                    chunk_.chainingValue[i] = compressed[i];
                chunk_.blocksCompressed += 1;
                chunk_.block.fill(0);
                chunk_.blockLen = 0;
            }
            const std::size_t blockWant = kBlockLen - chunk_.blockLen;
            const std::size_t blockTake =
                std::min(blockWant, remaining);
            std::memcpy(chunk_.block.data() + chunk_.blockLen,
                        in,
                        blockTake);
            chunk_.blockLen += static_cast<std::uint8_t>(blockTake);
            in += blockTake;
            remaining -= blockTake;
        }
        input += take;
        len -= take;
    }
}

void Blake3::final(std::uint8_t *out, std::size_t outLen) const
{
    Output output = chunkOutput();
    std::size_t parentsRemaining = cvStackLen_;
    while (parentsRemaining > 0)
    {
        --parentsRemaining;
        const auto rightCv = outputChainingValue(output);
        output = parentOutput(cvStack_[parentsRemaining], rightCv);
    }
    std::uint64_t outputBlockCounter = 0;
    std::size_t produced = 0;
    while (produced < outLen)
    {
        const auto words = compressScalar(output.inputChainingValue,
                                          output.blockWords,
                                          outputBlockCounter,
                                          output.blockLen,
                                          output.flags | kRoot);
        for (const std::uint32_t word : words)
        {
            if (produced >= outLen)
                break;
            std::uint8_t bytes[4];
            store32Le(bytes, word);
            const std::size_t take = std::min<std::size_t>(4, outLen - produced);
            std::memcpy(out + produced, bytes, take);
            produced += take;
        }
        ++outputBlockCounter;
    }
}

void blake3Hash(const void *data, std::size_t len, std::uint8_t out[32])
{
#if ULTRANTOR_BLAKE3_AVX2
    const auto *input = static_cast<const std::uint8_t *>(data);
    if (len >= 4 * kChunkLen && cpuHasAvx2())
    {
        Blake3 hasher;
        std::size_t offset = 0;
        std::uint64_t chunkIndex = 0;
        while (len - offset > 4 * kChunkLen)
        {
            const std::uint8_t *chunks[4] = {input + offset,
                                             input + offset + kChunkLen,
                                             input + offset + 2 * kChunkLen,
                                             input + offset + 3 * kChunkLen};
            const std::uint64_t counters[4] = {chunkIndex, chunkIndex + 1,
                                               chunkIndex + 2, chunkIndex + 3};
            std::array<std::uint32_t, 8> cvs[4];
            chunkCvsAvx2(chunks, counters, kIv, 0, cvs);
            for (std::size_t lane = 0; lane < 4; ++lane)
                hasher.addChunkChainingValue(cvs[lane], chunkIndex + 1 + lane);
            offset += 4 * kChunkLen;
            chunkIndex += 4;
        }
        hasher.resetChunk(chunkIndex);
        hasher.update(input + offset, len - offset);
        const auto digest = hasher.digest();
        std::memcpy(out, digest.data(), 32);
        return;
    }
#endif
    Blake3 hasher;
    hasher.update(data, len);
    const auto digest = hasher.digest();
    std::memcpy(out, digest.data(), 32);
}

}

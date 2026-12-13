#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace trantor
{

// BLAKE3 (unkeyed, keyed and derive-key modes) with an incremental
// hasher API. The compression core follows the official BLAKE3
// reference implementation; on x86-64 the one-shot hash path processes
// four chunks in parallel with AVX2 when the CPU supports it (runtime
// dispatch, scalar fallback). Incremental update() always uses the
// portable core.
class Blake3
{
  public:
    static constexpr std::size_t kOutLen = 32;
    static constexpr std::size_t kKeyLen = 32;

    Blake3();
    explicit Blake3(const std::array<std::uint8_t, kKeyLen> &key);

    static Blake3 deriveKey(const char *context, std::size_t contextLen);

    void update(const void *data, std::size_t len);
    // Writes outLen bytes of (possibly extended) output. Does not
    // mutate the hasher; may be called repeatedly.
    void final(std::uint8_t *out, std::size_t outLen) const;
    std::array<std::uint8_t, kOutLen> digest() const
    {
        std::array<std::uint8_t, kOutLen> out{};
        final(out.data(), out.size());
        return out;
    }

  private:
    struct ChunkState
    {
        std::array<std::uint32_t, 8> chainingValue{};
        std::uint64_t chunkCounter{0};
        std::array<std::uint8_t, 64> block{};
        std::uint8_t blockLen{0};
        std::uint8_t blocksCompressed{0};
        std::uint32_t flags{0};

        std::size_t len() const noexcept
        {
            return 64u * blocksCompressed + blockLen;
        }
    };

    struct Output
    {
        std::array<std::uint32_t, 8> inputChainingValue{};
        std::array<std::uint32_t, 16> blockWords{};
        std::uint64_t counter{0};
        std::uint32_t blockLen{0};
        std::uint32_t flags{0};
    };

    ChunkState chunk_{};
    std::array<std::uint32_t, 8> keyWords_{};
    std::array<std::array<std::uint32_t, 8>, 54> cvStack_{};
    std::uint8_t cvStackLen_{0};
    std::uint32_t flags_{0};

    Blake3(const std::array<std::uint32_t, 8> &keyWords,
           std::uint32_t flags);

    Output chunkOutput() const;
    Output parentOutput(const std::array<std::uint32_t, 8> &leftCv,
                        const std::array<std::uint32_t, 8> &rightCv) const
    {
        Output out;
        out.inputChainingValue = keyWords_;
        for (std::size_t i = 0; i < 8; ++i)
        {
            out.blockWords[i] = leftCv[i];
            out.blockWords[8 + i] = rightCv[i];
        }
        out.counter = 0;
        out.blockLen = 64;
        out.flags = (1u << 2) | flags_;  // PARENT | flags_
        return out;
    }
    std::array<std::uint32_t, 8> outputChainingValue(
        const Output &output) const;
    void addChunkChainingValue(std::array<std::uint32_t, 8> newCv,
                               std::uint64_t totalChunks);
    void resetChunk(std::uint64_t chunkCounter);

    friend void blake3Hash(const void *data,
                           std::size_t len,
                           std::uint8_t out[32]);
};

// One-shot unkeyed BLAKE3 hash. Uses the AVX2 four-chunk parallel path
// when available and the input is at least four full chunks.
void blake3Hash(const void *data, std::size_t len, std::uint8_t out[32]);

}  // namespace trantor

#include <drogon/utils/PasswordHash.h>
#include <ultrantor/utils/Utilities.h>
#include <argon2.h>
#include <openssl/crypto.h>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace drogon
{
namespace utils
{
namespace
{
constexpr uint32_t kMinNewMemoryKiB = 8192;
constexpr uint32_t kMaxMemoryKiB = 262144;
constexpr uint32_t kMinIterations = 1;
constexpr uint32_t kMaxIterations = 100;
constexpr uint32_t kMaxParallelism = 16;
constexpr uint32_t kMinSaltLength = 16;
constexpr uint32_t kMaxSaltLength = 64;
constexpr uint32_t kMinHashLength = 16;
constexpr uint32_t kMaxHashLength = 64;
constexpr uint64_t kMaxWorkKiB = 1048576;
// Verify-path ceilings, independent of the hash-path ceilings above.
// A stored PHC string may come from a compromised or
// attacker-influenced row, so a single verify attempt must stay
// bounded no matter what parameters the stored string claims:
// at most 128 MiB of memory and 256 MiB of memory-times-iterations
// work per attempt. 128 MiB is ~6.7x the current default policy
// (19 MiB), leaving headroom for stronger operator policies while
// capping worst-case allocation per verify. Hashes created with
// parameters above this ceiling will fail verification (fail
// closed) and report needsRehash() == true.
// Process-wide Argon2 memory budget: the sum of memoryKiB over all
// concurrently running hash/verify/dummy operations is capped at
// 512 MiB. Excess callers block on a condition variable (see
// Argon2Ticket) instead of multiplying Argon2 memory allocations
// without bound under a login flood.
constexpr uint32_t kVerifyMaxMemoryKiB = 131072;
constexpr uint64_t kVerifyMaxWorkKiB = 262144;
constexpr uint64_t kArgon2MemoryBudgetKiB = 524288;
constexpr size_t kMaxPhcLength = 1024;
constexpr size_t kMinStoredSaltLength = 8;
constexpr size_t kMaxStoredSaltLength = 256;
constexpr size_t kMinStoredHashLength = 4;
constexpr size_t kMaxStoredHashLength = 128;

// RAII ticket against the process-wide Argon2 memory budget.
// Construction blocks until memoryKiB fits within the remaining
// budget (or the budget is completely idle, so a single request
// larger than the budget can still proceed alone rather than
// deadlock); destruction returns the ticket and wakes waiters.
class Argon2Ticket
{
  public:
    explicit Argon2Ticket(uint32_t memoryKiB) : memoryKiB_(memoryKiB)
    {
        auto &state = budgetState();
        std::unique_lock<std::mutex> lock(state.mutex);
        state.cv.wait(lock, [this, &state]() {
            return state.inUseKiB == 0 ||
                   state.inUseKiB + memoryKiB_ <= kArgon2MemoryBudgetKiB;
        });
        state.inUseKiB += memoryKiB_;
    }
    ~Argon2Ticket()
    {
        auto &state = budgetState();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.inUseKiB -= memoryKiB_;
        }
        state.cv.notify_all();
    }
    Argon2Ticket(const Argon2Ticket &) = delete;
    Argon2Ticket &operator=(const Argon2Ticket &) = delete;
    Argon2Ticket(Argon2Ticket &&) = delete;
    Argon2Ticket &operator=(Argon2Ticket &&) = delete;

  private:
    struct BudgetState
    {
        std::mutex mutex;
        std::condition_variable cv;
        uint64_t inUseKiB{0};
    };
    static BudgetState &budgetState()
    {
        static BudgetState state;
        return state;
    }
    uint32_t memoryKiB_;
};

void validateOptions(const PasswordHashOptions &options,
                     bool requireParallelismWithinHardware)
{
    if (options.memoryKiB < kMinNewMemoryKiB ||
        options.memoryKiB > kMaxMemoryKiB)
    {
        throw std::invalid_argument(
            "PasswordHashOptions.memoryKiB must be in [" +
            std::to_string(kMinNewMemoryKiB) + ", " +
            std::to_string(kMaxMemoryKiB) + "] KiB");
    }
    if (options.iterations < kMinIterations ||
        options.iterations > kMaxIterations)
    {
        throw std::invalid_argument(
            "PasswordHashOptions.iterations must be in [" +
            std::to_string(kMinIterations) + ", " +
            std::to_string(kMaxIterations) + "]");
    }
    if (static_cast<uint64_t>(options.memoryKiB) * options.iterations >
        kMaxWorkKiB)
    {
        throw std::invalid_argument(
            "PasswordHashOptions memoryKiB * iterations exceeds the "
            "maximum work bound");
    }
    if (options.parallelism < 1 || options.parallelism > kMaxParallelism)
    {
        throw std::invalid_argument(
            "PasswordHashOptions.parallelism must be in [1, " +
            std::to_string(kMaxParallelism) + "]");
    }
    if (requireParallelismWithinHardware)
    {
        const unsigned int hardware = std::thread::hardware_concurrency();
        uint32_t hardwareMax = 1;
        if (hardware > 1)
        {
            hardwareMax = hardware > kMaxParallelism
                              ? kMaxParallelism
                              : static_cast<uint32_t>(hardware);
        }
        if (options.parallelism > hardwareMax)
        {
            throw std::invalid_argument(
                "PasswordHashOptions.parallelism exceeds the number of "
                "hardware threads");
        }
    }
    if (options.saltLength < kMinSaltLength ||
        options.saltLength > kMaxSaltLength)
    {
        throw std::invalid_argument(
            "PasswordHashOptions.saltLength must be in [" +
            std::to_string(kMinSaltLength) + ", " +
            std::to_string(kMaxSaltLength) + "] bytes");
    }
    if (options.hashLength < kMinHashLength ||
        options.hashLength > kMaxHashLength)
    {
        throw std::invalid_argument(
            "PasswordHashOptions.hashLength must be in [" +
            std::to_string(kMinHashLength) + ", " +
            std::to_string(kMaxHashLength) + "] bytes");
    }
}
class ScrubbedBytes
{
  public:
    ScrubbedBytes() = default;
    explicit ScrubbedBytes(size_t size) : data_(size)
    {
    }
    ScrubbedBytes(const ScrubbedBytes &) = delete;
    ScrubbedBytes &operator=(const ScrubbedBytes &) = delete;
    ScrubbedBytes(ScrubbedBytes &&other) noexcept
        : data_(std::move(other.data_))
    {
    }
    ScrubbedBytes &operator=(ScrubbedBytes &&other) noexcept
    {
        if (this != &other)
        {
            scrub();
            data_ = std::move(other.data_);
        }
        return *this;
    }
    ~ScrubbedBytes()
    {
        scrub();
    }

    void resize(size_t size)
    {
        data_.resize(size);
    }
    unsigned char *data()
    {
        return data_.data();
    }
    const unsigned char *data() const
    {
        return data_.data();
    }
    size_t size() const
    {
        return data_.size();
    }
    bool empty() const
    {
        return data_.empty();
    }

  private:
    void scrub()
    {
        if (!data_.empty())
        {
            OPENSSL_cleanse(data_.data(), data_.size());
        }
    }
    std::vector<unsigned char> data_;
};
constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int base64Value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

size_t base64UnpaddedLength(size_t byteLength)
{
    return (byteLength * 8 + 5) / 6;
}

std::string encodePhcBase64(const unsigned char *data, size_t length)
{
    std::string out;
    out.reserve(base64UnpaddedLength(length));
    size_t i = 0;
    while (i + 3 <= length)
    {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                           (static_cast<uint32_t>(data[i + 1]) << 8) |
                           static_cast<uint32_t>(data[i + 2]);
        out.push_back(kBase64Alphabet[(v >> 18) & 63]);
        out.push_back(kBase64Alphabet[(v >> 12) & 63]);
        out.push_back(kBase64Alphabet[(v >> 6) & 63]);
        out.push_back(kBase64Alphabet[v & 63]);
        i += 3;
    }
    const size_t remaining = length - i;
    if (remaining == 1)
    {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(kBase64Alphabet[(v >> 18) & 63]);
        out.push_back(kBase64Alphabet[(v >> 12) & 63]);
    }
    else if (remaining == 2)
    {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                           (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(kBase64Alphabet[(v >> 18) & 63]);
        out.push_back(kBase64Alphabet[(v >> 12) & 63]);
        out.push_back(kBase64Alphabet[(v >> 6) & 63]);
    }
    return out;
}
bool decodePhcBase64(std::string_view in, ScrubbedBytes &out)
{
    if (in.empty())
        return false;
    const size_t remainder = in.size() % 4;
    if (remainder == 1)
        return false;
    for (char ch : in)
    {
        if (base64Value(static_cast<unsigned char>(ch)) < 0)
            return false;
    }
    const size_t outLength = (in.size() / 4) * 3 +
                             (remainder == 0 ? 0 : remainder - 1);
    out.resize(outLength);
    unsigned char *bytes = out.data();
    size_t inPos = 0;
    size_t outPos = 0;
    while (inPos + 4 <= in.size())
    {
        const uint32_t v0 =
            static_cast<uint32_t>(base64Value(
                static_cast<unsigned char>(in[inPos])));
        const uint32_t v1 = static_cast<uint32_t>(
            base64Value(static_cast<unsigned char>(in[inPos + 1])));
        const uint32_t v2 = static_cast<uint32_t>(
            base64Value(static_cast<unsigned char>(in[inPos + 2])));
        const uint32_t v3 = static_cast<uint32_t>(
            base64Value(static_cast<unsigned char>(in[inPos + 3])));
        bytes[outPos++] = static_cast<unsigned char>((v0 << 2) | (v1 >> 4));
        bytes[outPos++] =
            static_cast<unsigned char>(((v1 & 0xF) << 4) | (v2 >> 2));
        bytes[outPos++] =
            static_cast<unsigned char>(((v2 & 0x3) << 6) | v3);
        inPos += 4;
    }
    if (remainder == 2)
    {
        const uint32_t v0 =
            static_cast<uint32_t>(base64Value(
                static_cast<unsigned char>(in[inPos])));
        const uint32_t v1 = static_cast<uint32_t>(
            base64Value(static_cast<unsigned char>(in[inPos + 1])));
        bytes[outPos++] = static_cast<unsigned char>((v0 << 2) | (v1 >> 4));
    }
    else if (remainder == 3)
    {
        const uint32_t v0 =
            static_cast<uint32_t>(base64Value(
                static_cast<unsigned char>(in[inPos])));
        const uint32_t v1 = static_cast<uint32_t>(
            base64Value(static_cast<unsigned char>(in[inPos + 1])));
        const uint32_t v2 = static_cast<uint32_t>(
            base64Value(static_cast<unsigned char>(in[inPos + 2])));
        bytes[outPos++] = static_cast<unsigned char>((v0 << 2) | (v1 >> 4));
        bytes[outPos++] =
            static_cast<unsigned char>(((v1 & 0xF) << 4) | (v2 >> 2));
    }
    if (std::string_view(encodePhcBase64(bytes, out.size())) != in)
        return false;
    return true;
}
struct ParsedPhc
{
    uint32_t memoryKiB{0};
    uint32_t iterations{0};
    uint32_t parallelism{0};
    ScrubbedBytes salt;
    ScrubbedBytes hash;
};

bool parseUint32Decimal(std::string_view digits, uint32_t &out)
{
    if (digits.empty() || digits.size() > 10)
        return false;
    if (digits.size() > 1 && digits[0] == '0')
        return false;
    uint64_t value = 0;
    for (char ch : digits)
    {
        if (ch < '0' || ch > '9')
            return false;
        value = value * 10 + static_cast<uint64_t>(ch - '0');
        if (value > (std::numeric_limits<uint32_t>::max)())
            return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}
bool parseParameterList(std::string_view field, ParsedPhc &parsed)
{
    if (field.substr(0, 2) != "m=")
        return false;
    const size_t comma1 = field.find(',', 2);
    if (comma1 == std::string_view::npos)
        return false;
    if (!parseUint32Decimal(field.substr(2, comma1 - 2), parsed.memoryKiB))
        return false;
    const size_t tStart = comma1 + 1;
    if (field.substr(tStart, 2) != "t=")
        return false;
    const size_t comma2 = field.find(',', tStart + 2);
    if (comma2 == std::string_view::npos)
        return false;
    if (!parseUint32Decimal(field.substr(tStart + 2, comma2 - (tStart + 2)),
                            parsed.iterations))
        return false;
    const size_t pStart = comma2 + 1;
    if (field.substr(pStart, 2) != "p=")
        return false;
    if (!parseUint32Decimal(field.substr(pStart + 2), parsed.parallelism))
        return false;
    return parsed.memoryKiB >= 1 && parsed.iterations >= 1 &&
           parsed.parallelism >= 1;
}

bool splitPhcFields(std::string_view phc,
                    std::array<std::string_view, 5> &fields)
{
    if (phc.empty() || phc.size() > kMaxPhcLength || phc.front() != '$')
        return false;
    size_t start = 1;
    for (size_t i = 0; i < 4; ++i)
    {
        const size_t dollar = phc.find('$', start);
        if (dollar == std::string_view::npos)
            return false;
        fields[i] = phc.substr(start, dollar - start);
        start = dollar + 1;
    }
    fields[4] = phc.substr(start);
    if (fields[4].find('$') != std::string_view::npos)
        return false;
    for (const std::string_view field : fields)
    {
        if (field.empty())
            return false;
    }
    return true;
}
bool parsePhc(std::string_view phc, ParsedPhc &parsed)
{
    std::array<std::string_view, 5> fields;
    if (!splitPhcFields(phc, fields))
        return false;
    if (fields[0] != "argon2id")
        return false;
    if (fields[1] != "v=19")
        return false;
    if (!parseParameterList(fields[2], parsed))
        return false;
    if (!decodePhcBase64(fields[3], parsed.salt))
        return false;
    if (parsed.salt.size() < kMinStoredSaltLength ||
        parsed.salt.size() > kMaxStoredSaltLength)
        return false;
    if (!decodePhcBase64(fields[4], parsed.hash))
        return false;
    if (parsed.hash.size() < kMinStoredHashLength ||
        parsed.hash.size() > kMaxStoredHashLength)
        return false;
    return true;
}

bool withinArgon2Limits(const ParsedPhc &parsed)
{
    // Verify-path ceilings (see kVerifyMaxMemoryKiB rationale), not
    // the hash-path kMaxMemoryKiB/kMaxWorkKiB ceilings.
    if (parsed.memoryKiB > kVerifyMaxMemoryKiB)
        return false;
    if (parsed.iterations > kMaxIterations)
        return false;
    if (parsed.parallelism > kMaxParallelism)
        return false;
    if (static_cast<uint64_t>(parsed.memoryKiB) * parsed.iterations >
        kVerifyMaxWorkKiB)
        return false;
    return true;
}
void runDummyArgon2(const PasswordHashOptions &dummyOptions) noexcept
{
    // Dummy work runs at the current policy parameters so a failed
    // parse is timing-indistinguishable from a real verify under the
    // same policy. The ticket bounds concurrent dummy memory too.
    try
    {
        const Argon2Ticket ticket(dummyOptions.memoryKiB);
        unsigned char dummySalt[16] = {};
        unsigned char dummyHash[32] = {};
        const char dummyPassword[] = "drogon password-hash dummy";
        (void)argon2id_hash_raw(dummyOptions.iterations,
                                dummyOptions.memoryKiB,
                                dummyOptions.parallelism,
                                dummyPassword,
                                sizeof(dummyPassword) - 1,
                                dummySalt,
                                sizeof(dummySalt),
                                dummyHash,
                                sizeof(dummyHash));
        const unsigned char zeros[sizeof(dummyHash)] = {};
        (void)CRYPTO_memcmp(dummyHash, zeros, sizeof(dummyHash));
        OPENSSL_cleanse(dummySalt, sizeof(dummySalt));
        OPENSSL_cleanse(dummyHash, sizeof(dummyHash));
    }
    catch (...)
    {
        // Dummy timing work must never propagate; a ticket failure
        // here only weakens the timing bound, never correctness.
    }
}

const char *nonNullData(std::string_view password)
{
    return password.empty() ? "" : password.data();
}

// Shared verify core. dummyPolicy supplies the parameters for the
// dummy Argon2 run on parse/limit failure (the current policy, so
// failure timing matches a real verify under that policy); an
// invalid dummyPolicy falls back to the compiled-in defaults rather
// than throwing, because verifyPassword is noexcept. Callers that
// validate the policy themselves (verifyPasswordAndRehash via
// needsRehash) still surface policy errors from that check.
bool verifyPasswordImpl(std::string_view password,
                        std::string_view phcString,
                        const PasswordHashOptions &dummyPolicy) noexcept
{
    try
    {
        PasswordHashOptions effectiveDummy = dummyPolicy;
        try
        {
            validateOptions(effectiveDummy, false);
        }
        catch (...)
        {
            effectiveDummy = PasswordHashOptions{};
        }
        ParsedPhc parsed;
        if (!parsePhc(phcString, parsed) || !withinArgon2Limits(parsed))
        {
            runDummyArgon2(effectiveDummy);
            return false;
        }
        ScrubbedBytes computed(parsed.hash.size());
        const Argon2Ticket ticket(parsed.memoryKiB);
        const int rc = argon2id_hash_raw(parsed.iterations,
                                         parsed.memoryKiB,
                                         parsed.parallelism,
                                         nonNullData(password),
                                         password.size(),
                                         parsed.salt.data(),
                                         parsed.salt.size(),
                                         computed.data(),
                                         computed.size());
        if (rc != ARGON2_OK)
        {
            return false;
        }
        return CRYPTO_memcmp(computed.data(), parsed.hash.data(),
                             computed.size()) == 0;
    }
    catch (...)
    {
        return false;
    }
}

}

std::string hashPassword(std::string_view password,
                         const PasswordHashOptions &options)
{
    validateOptions(options, true);

    ScrubbedBytes salt(options.saltLength);
    if (!ultrantor::utils::secureRandomBytes(salt.data(), salt.size()))
    {
        throw std::runtime_error(
            "Failed to generate random salt bytes for hashPassword");
    }

    ScrubbedBytes hash(options.hashLength);
    int rc = ARGON2_OK;
    {
        // Hold a budget ticket only for the Argon2 computation
        // itself; PHC formatting below needs no ticket.
        const Argon2Ticket ticket(options.memoryKiB);
        rc = argon2id_hash_raw(options.iterations,
                               options.memoryKiB,
                               options.parallelism,
                               nonNullData(password),
                               password.size(),
                               salt.data(),
                               salt.size(),
                               hash.data(),
                               hash.size());
    }
    if (rc != ARGON2_OK)
    {
        const char *message = argon2_error_message(rc);
        throw std::runtime_error(
            std::string("Argon2id hashing failed: ") +
            (message != nullptr ? message : "unknown error") + " (" +
            std::to_string(rc) + ")");
    }

    std::string phc;
    phc.reserve(36 + base64UnpaddedLength(salt.size()) + 1 +
                base64UnpaddedLength(hash.size()));
    phc.append("$argon2id$v=19$m=");
    phc.append(std::to_string(options.memoryKiB));
    phc.append(",t=");
    phc.append(std::to_string(options.iterations));
    phc.append(",p=");
    phc.append(std::to_string(options.parallelism));
    phc.push_back('$');
    phc.append(encodePhcBase64(salt.data(), salt.size()));
    phc.push_back('$');
    phc.append(encodePhcBase64(hash.data(), hash.size()));
    return phc;
}

bool verifyPassword(std::string_view password,
                    std::string_view phcString) noexcept
{
    // No caller policy is available here, so dummy timing work runs
    // at the compiled-in default policy parameters.
    return verifyPasswordImpl(password, phcString,
                                PasswordHashOptions{});
}

bool needsRehash(std::string_view phcString,
                 const PasswordHashOptions &policy)
{
    validateOptions(policy, false);
    ParsedPhc parsed;
    try
    {
        if (!parsePhc(phcString, parsed) || !withinArgon2Limits(parsed))
            return true;
    }
    catch (...)
    {
        return true;
    }
    return parsed.memoryKiB < policy.memoryKiB ||
           parsed.iterations < policy.iterations ||
           parsed.parallelism < policy.parallelism ||
           parsed.salt.size() < policy.saltLength ||
           parsed.hash.size() < policy.hashLength;
}

bool verifyPasswordAndRehash(std::string_view password,
                             std::string_view phcString,
                             std::string &rehashOut,
                             const PasswordHashOptions &policy)
{
    rehashOut.clear();
    // Dummy timing work uses the caller's current policy.
    if (!verifyPasswordImpl(password, phcString, policy))
    {
        return false;
    }
    if (!needsRehash(phcString, policy))
    {
        return true;
    }
    rehashOut = hashPassword(password, policy);
    return true;
}

}
}

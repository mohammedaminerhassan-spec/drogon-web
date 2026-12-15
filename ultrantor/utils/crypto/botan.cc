#include <botan/hash.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/Utilities.h>

#include <cstdlib>

namespace ultrantor
{
namespace utils
{
namespace
{
[[noreturn]] void fatalHashUnavailable(const char *name)
{
    LOG_FATAL << "Botan hash function unavailable: " << name;
    std::abort();
}

// HashFunction::create (factory string lookup plus allocation) used
// to run on every hash. Each algorithm below keeps one thread_local
// object created lazily on first use and cleared before reuse; the
// one-shot helpers here always hash exactly one buffer per call, so
// no state is ever carried between calls.
template <typename Hash>
Hash runHash(const char *name,
             const void* data,
             size_t len,
             Botan::HashFunction *hashObj)
{
    Hash hash{};
    if (hashObj == nullptr)
        fatalHashUnavailable(name);
    hashObj->clear();
    hashObj->update((const unsigned char*)data, len);
    hashObj->final((unsigned char*)&hash);
    return hash;
}
}  // namespace

Hash128 md5(const void* data, size_t len)
{
    thread_local auto hashObj = Botan::HashFunction::create("MD5");
    return runHash<Hash128>("MD5", data, len, hashObj.get());
}

Hash160 sha1(const void* data, size_t len)
{
    thread_local auto hashObj = Botan::HashFunction::create("SHA-1");
    return runHash<Hash160>("SHA-1", data, len, hashObj.get());
}

Hash256 sha256(const void* data, size_t len)
{
    thread_local auto hashObj = Botan::HashFunction::create("SHA-256");
    return runHash<Hash256>("SHA-256", data, len, hashObj.get());
}

Hash256 sha3(const void* data, size_t len)
{
    thread_local auto hashObj = Botan::HashFunction::create("SHA-3(256)");
    return runHash<Hash256>("SHA-3(256)", data, len, hashObj.get());
}

Hash256 blake2b(const void* data, size_t len)
{
    thread_local auto hashObj =
        Botan::HashFunction::create("BLAKE2b(256)");
    return runHash<Hash256>("BLAKE2b(256)", data, len, hashObj.get());
}

}  // namespace utils
}  // namespace ultrantor

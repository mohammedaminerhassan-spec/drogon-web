#include <ultrantor/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>

#include <openssl/evp.h>

#include <cstdlib>

#if OPENSSL_VERSION_MAJOR < 3
#include <openssl/md5.h>
#include <openssl/sha.h>
#endif

#include "sha3.h"
#include "sha3.cc"
#include "blake2.h"
#include "blake2.cc"

namespace ultrantor
{
namespace utils
{
namespace
{
// One reused context per thread: EVP_MD_fetch (provider lookup plus
// refcounting) and EVP_MD_CTX_new otherwise dominated the cost of
// hashing small inputs. The EVP_MD objects cached per algorithm in
// the functions below are intentionally leaked (never EVP_MD_free):
// one per algorithm for the process lifetime, and freeing them would
// race with contexts still referencing them at static destruction.
bool digestWithMd(const EVP_MD *md,
                  const void* data,
                  size_t len,
                  unsigned char *out)
{
    if (md == nullptr)
        return false;
    thread_local EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (ctx == nullptr)
        return false;
    (void)EVP_MD_CTX_reset(ctx);
    if (EVP_DigestInit_ex(ctx, md, nullptr) != 1)
        return false;
    if (len > 0 && EVP_DigestUpdate(ctx, data, len) != 1)
        return false;
    return EVP_DigestFinal_ex(ctx, out, nullptr) == 1;
}
}  // namespace

Hash128 md5(const void* data, size_t len)
{
#if OPENSSL_VERSION_MAJOR >= 3
    Hash128 hash{};
    static const EVP_MD *md = EVP_MD_fetch(nullptr, "MD5", nullptr);
    if (!digestWithMd(md, data, len, (unsigned char*)&hash))
    {
        LOG_FATAL << "OpenSSL MD5 digest computation failed";
        abort();
    }
    return hash;
#else
    Hash128 hash{};
    MD5_CTX ctx;
    if (MD5_Init(&ctx) != 1 || MD5_Update(&ctx, data, len) != 1 ||
        MD5_Final((unsigned char*)&hash, &ctx) != 1)
    {
        LOG_FATAL << "OpenSSL MD5 digest computation failed";
        abort();
    }
    return hash;
#endif
}

Hash160 sha1(const void* data, size_t len)
{
#if OPENSSL_VERSION_MAJOR >= 3
    Hash160 hash{};
    static const EVP_MD *md = EVP_MD_fetch(nullptr, "SHA1", nullptr);
    if (!digestWithMd(md, data, len, (unsigned char*)&hash))
    {
        LOG_FATAL << "OpenSSL SHA-1 digest computation failed";
        abort();
    }
    return hash;
#else
    Hash160 hash{};
    SHA_CTX ctx;
    if (SHA1_Init(&ctx) != 1 || SHA1_Update(&ctx, data, len) != 1 ||
        SHA1_Final((unsigned char*)&hash, &ctx) != 1)
    {
        LOG_FATAL << "OpenSSL SHA-1 digest computation failed";
        abort();
    }
    return hash;
#endif
}

Hash256 sha256(const void* data, size_t len)
{
#if OPENSSL_VERSION_MAJOR >= 3
    Hash256 hash{};
    static const EVP_MD *md = EVP_MD_fetch(nullptr, "SHA256", nullptr);
    if (!digestWithMd(md, data, len, (unsigned char*)&hash))
    {
        LOG_FATAL << "OpenSSL SHA-256 digest computation failed";
        abort();
    }
    return hash;
#else
    Hash256 hash{};
    SHA256_CTX ctx;
    if (SHA256_Init(&ctx) != 1 || SHA256_Update(&ctx, data, len) != 1 ||
        SHA256_Final((unsigned char*)&hash, &ctx) != 1)
    {
        LOG_FATAL << "OpenSSL SHA-256 digest computation failed";
        abort();
    }
    return hash;
#endif
}

Hash256 sha3(const void* data, size_t len)
{
    Hash256 hash{};
#if OPENSSL_VERSION_MAJOR >= 3
    static const EVP_MD *md = EVP_MD_fetch(nullptr, "SHA3-256", nullptr);
    if (md != nullptr)
    {
        if (digestWithMd(md, data, len, (unsigned char*)&hash))
            return hash;
        LOG_ERROR << "OpenSSL SHA3-256 digest failed; using the "
                     "bundled software implementation";
    }
#elif !defined(LIBRESSL_VERSION_NUMBER)
    if (digestWithMd(EVP_sha3_256(), data, len, (unsigned char*)&hash))
        return hash;
    LOG_ERROR << "OpenSSL SHA3-256 digest failed; using the "
                 "bundled software implementation";
#endif
    ultrantor_sha3((const unsigned char*)data, len, &hash, sizeof(hash));
    return hash;
}

Hash256 blake2b(const void* data, size_t len)
{
    Hash256 hash{};
#if OPENSSL_VERSION_MAJOR >= 3
    static const EVP_MD *md =
        EVP_MD_fetch(nullptr, "BLAKE2b-256", nullptr);
    if (md != nullptr)
    {
        if (digestWithMd(md, data, len, (unsigned char*)&hash))
            return hash;
        LOG_ERROR << "OpenSSL BLAKE2b-256 digest failed; using the "
                     "bundled software implementation";
    }
#endif
    ultrantor_blake2b(&hash, sizeof(hash), data, len, nullptr, 0);
    return hash;
}

}  // namespace utils
}  // namespace ultrantor

#include <trantor/utils/Utilities.h>
#include <trantor/utils/Logger.h>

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

namespace trantor
{
namespace utils
{
Hash128 md5(const void* data, size_t len)
{
#if OPENSSL_VERSION_MAJOR >= 3
    Hash128 hash{};
    auto md = EVP_MD_fetch(nullptr, "MD5", nullptr);
    auto ctx = md != nullptr ? EVP_MD_CTX_new() : nullptr;
    const bool ok = ctx != nullptr &&
                    EVP_DigestInit_ex(ctx, md, nullptr) == 1 &&
                    EVP_DigestUpdate(ctx, data, len) == 1 &&
                    EVP_DigestFinal_ex(ctx, (unsigned char*)&hash, nullptr) ==
                        1;
    EVP_MD_CTX_free(ctx);
    EVP_MD_free(md);
    if (!ok)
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
    auto md = EVP_MD_fetch(nullptr, "SHA1", nullptr);
    auto ctx = md != nullptr ? EVP_MD_CTX_new() : nullptr;
    const bool ok = ctx != nullptr &&
                    EVP_DigestInit_ex(ctx, md, nullptr) == 1 &&
                    EVP_DigestUpdate(ctx, data, len) == 1 &&
                    EVP_DigestFinal_ex(ctx, (unsigned char*)&hash, nullptr) ==
                        1;
    EVP_MD_CTX_free(ctx);
    EVP_MD_free(md);
    if (!ok)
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
    auto md = EVP_MD_fetch(nullptr, "SHA256", nullptr);
    auto ctx = md != nullptr ? EVP_MD_CTX_new() : nullptr;
    const bool ok = ctx != nullptr &&
                    EVP_DigestInit_ex(ctx, md, nullptr) == 1 &&
                    EVP_DigestUpdate(ctx, data, len) == 1 &&
                    EVP_DigestFinal_ex(ctx, (unsigned char*)&hash, nullptr) ==
                        1;
    EVP_MD_CTX_free(ctx);
    EVP_MD_free(md);
    if (!ok)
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
    auto md = EVP_MD_fetch(nullptr, "SHA3-256", nullptr);
    if (md != nullptr)
    {
        auto ctx = EVP_MD_CTX_new();
        const bool ok = ctx != nullptr &&
                        EVP_DigestInit_ex(ctx, md, nullptr) == 1 &&
                        EVP_DigestUpdate(ctx, data, len) == 1 &&
                        EVP_DigestFinal_ex(ctx,
                                           (unsigned char*)&hash,
                                           nullptr) == 1;
        EVP_MD_CTX_free(ctx);
        EVP_MD_free(md);
        if (ok)
            return hash;
        LOG_ERROR << "OpenSSL SHA3-256 digest failed; using the "
                     "bundled software implementation";
    }
#elif !defined(LIBRESSL_VERSION_NUMBER)
    auto md = EVP_sha3_256();
    if (md != nullptr)
    {
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        const bool ok = ctx != nullptr &&
                        EVP_DigestInit_ex(ctx, md, nullptr) == 1 &&
                        EVP_DigestUpdate(ctx, data, len) == 1 &&
                        EVP_DigestFinal_ex(ctx,
                                           (unsigned char*)&hash,
                                           nullptr) == 1;
        EVP_MD_CTX_free(ctx);
        if (ok)
            return hash;
        LOG_ERROR << "OpenSSL SHA3-256 digest failed; using the "
                     "bundled software implementation";
    }
#endif
    trantor_sha3((const unsigned char*)data, len, &hash, sizeof(hash));
    return hash;
}

Hash256 blake2b(const void* data, size_t len)
{
    Hash256 hash{};
#if OPENSSL_VERSION_MAJOR >= 3
    auto md = EVP_MD_fetch(nullptr, "BLAKE2b-256", nullptr);
    if (md != nullptr)
    {
        auto ctx = EVP_MD_CTX_new();
        const bool ok = ctx != nullptr &&
                        EVP_DigestInit_ex(ctx, md, nullptr) == 1 &&
                        EVP_DigestUpdate(ctx, data, len) == 1 &&
                        EVP_DigestFinal_ex(ctx,
                                           (unsigned char*)&hash,
                                           nullptr) == 1;
        EVP_MD_CTX_free(ctx);
        EVP_MD_free(md);
        if (ok)
            return hash;
        LOG_ERROR << "OpenSSL BLAKE2b-256 digest failed; using the "
                     "bundled software implementation";
    }
#endif
    trantor_blake2b(&hash, sizeof(hash), data, len, nullptr, 0);
    return hash;
}

}
}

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
#undef KECCAKF_ROUNDS
#undef ROTL64

#include "blake2.h"
#include "blake2.cc"
#undef ROTR64
#undef LOAD64
#undef G

#if OPENSSL_VERSION_MAJOR >= 3
// Bundled MD5/SHA-1/SHA-256 used as fallbacks when the OpenSSL 3 provider
// lacks an algorithm (e.g. MD5 lives in the legacy provider). These .cc
// files are only compiled into the library when no TLS provider is
// configured; under USE_OPENSSL they are pulled in here (like sha3/blake2
// above). Macros each file defines are #undef'd to keep this translation
// unit clean - notably blake2's 6-arg G collides with md5's 3-arg G, and
// md5/sha256 both define ROTLEFT with different bodies. The bundled
// headers are included only for OpenSSL 3: on 1.x, openssl/md5.h and
// openssl/sha.h (included above) already claim MD5_CTX/SHA256_CTX.
#include "md5.h"
#include "md5.cc"
#undef ROTLEFT
#undef F
#undef G
#undef H
#undef I
#undef FF
#undef GG
#undef HH
#undef II

#include "sha1.h"
#include "sha1.cc"
#undef SHA1HANDSOFF
#undef rol
#undef blk0
#undef blk
#undef R0
#undef R1
#undef R2
#undef R3
#undef R4
#undef BYTE_ORDER
#undef LITTLE_ENDIAN
#undef BIG_ENDIAN
#undef PDP_ENDIAN

#include "sha256.h"
#include "sha256.cc"
#undef ROTLEFT
#undef ROTRIGHT
#undef CH
#undef MAJ
#undef EP0
#undef EP1
#undef SIG0
#undef SIG1
#endif

namespace ultrantor
{
namespace utils
{
namespace
{
// Per-thread EVP_MD_CTX that is actually freed at thread exit (the raw
// thread_local pointer leaked one context per thread).
struct MdCtxHolder
{
    EVP_MD_CTX *ctx{EVP_MD_CTX_new()};
    ~MdCtxHolder()
    {
        if (ctx != nullptr)
        {
            EVP_MD_CTX_free(ctx);
        }
    }
    MdCtxHolder() = default;
    MdCtxHolder(const MdCtxHolder &) = delete;
    MdCtxHolder &operator=(const MdCtxHolder &) = delete;
};

bool digestWithMd(const EVP_MD *md,
                  const void* data,
                  size_t len,
                  unsigned char *out)
{
    if (md == nullptr)
        return false;
    thread_local MdCtxHolder holder;
    EVP_MD_CTX *ctx = holder.ctx;
    if (ctx == nullptr)
        return false;
    (void)EVP_MD_CTX_reset(ctx);
    if (EVP_DigestInit_ex(ctx, md, nullptr) != 1)
        return false;
    if (len > 0 && EVP_DigestUpdate(ctx, data, len) != 1)
        return false;
    return EVP_DigestFinal_ex(ctx, out, nullptr) == 1;
}

#if OPENSSL_VERSION_MAJOR >= 3
// Fetches an EVP_MD once per process and frees it at static-destruction
// time (EVP_MD_fetch returns a reference that must be EVP_MD_free'd).
class FetchedMd
{
  public:
    explicit FetchedMd(const char *name)
        : md_(EVP_MD_fetch(nullptr, name, nullptr))
    {
    }
    ~FetchedMd()
    {
        if (md_ != nullptr)
        {
            EVP_MD_free(const_cast<EVP_MD *>(md_));
        }
    }
    FetchedMd(const FetchedMd &) = delete;
    FetchedMd &operator=(const FetchedMd &) = delete;
    const EVP_MD *get() const noexcept
    {
        return md_;
    }

  private:
    const EVP_MD *md_{nullptr};
};
#endif
}

Hash128 md5(const void* data, size_t len)
{
#if OPENSSL_VERSION_MAJOR >= 3
    Hash128 hash{};
    static const FetchedMd md("MD5");
    if (md.get() != nullptr &&
        digestWithMd(md.get(), data, len, (unsigned char*)&hash))
    {
        return hash;
    }
    if (md.get() != nullptr)
    {
        LOG_ERROR << "OpenSSL MD5 digest failed; using the bundled "
                     "software implementation";
    }
    // Bundled fallback (provider lacks MD5, e.g. legacy provider not
    // loaded on OpenSSL 3): never abort the process over this.
    MD5_CTX ctx;
    ultrantor_md5_init(&ctx);
    ultrantor_md5_update(&ctx, (const unsigned char*)data, len);
    ultrantor_md5_final(&ctx, (unsigned char*)&hash);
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
    static const FetchedMd md("SHA1");
    if (md.get() != nullptr &&
        digestWithMd(md.get(), data, len, (unsigned char*)&hash))
    {
        return hash;
    }
    if (md.get() != nullptr)
    {
        LOG_ERROR << "OpenSSL SHA-1 digest failed; using the bundled "
                     "software implementation";
    }
    SHA1_CTX ctx;
    ultrantor_sha1_init(&ctx);
    ultrantor_sha1_update(&ctx, (const unsigned char*)data, len);
    ultrantor_sha1_final((unsigned char*)&hash, &ctx);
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
    static const FetchedMd md("SHA256");
    if (md.get() != nullptr &&
        digestWithMd(md.get(), data, len, (unsigned char*)&hash))
    {
        return hash;
    }
    if (md.get() != nullptr)
    {
        LOG_ERROR << "OpenSSL SHA-256 digest failed; using the bundled "
                     "software implementation";
    }
    SHA256_CTX ctx;
    ultrantor_sha256_init(&ctx);
    ultrantor_sha256_update(&ctx, (const unsigned char*)data, len);
    ultrantor_sha256_final(&ctx, (unsigned char*)&hash);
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
    static const FetchedMd md("SHA3-256");
    if (md.get() != nullptr)
    {
        if (digestWithMd(md.get(), data, len, (unsigned char*)&hash))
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
    static const FetchedMd md("BLAKE2b-256");
    if (md.get() != nullptr)
    {
        if (digestWithMd(md.get(), data, len, (unsigned char*)&hash))
            return hash;
        LOG_ERROR << "OpenSSL BLAKE2b-256 digest failed; using the "
                     "bundled software implementation";
    }
#endif
    ultrantor_blake2b(&hash, sizeof(hash), data, len, nullptr, 0);
    return hash;
}

}
}

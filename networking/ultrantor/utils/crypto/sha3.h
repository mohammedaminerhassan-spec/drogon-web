#ifndef SHA3_H
#define SHA3_H

#include <stddef.h>
#include <stdint.h>

#ifndef KECCAKF_ROUNDS
#define KECCAKF_ROUNDS 24
#endif

#ifndef ROTL64
#define ROTL64(x, y) (((x) << (y)) | ((x) >> (64 - (y))))
#endif
typedef struct
{
    union
    {
        uint8_t b[200];
        uint64_t q[25];
    } st;
    int pt, rsiz, mdlen;
} sha3_ctx_t;
void ultrantor_sha3_keccakf(uint64_t st[25]);
int ultrantor_sha3_init(sha3_ctx_t *c,
                      int mdlen);
int ultrantor_sha3_update(sha3_ctx_t *c, const void *data, size_t len);
int ultrantor_sha3_final(void *md, sha3_ctx_t *c);
void *ultrantor_sha3(const void *in, size_t inlen, void *md, int mdlen);
#define ultrantor_shake128_init(c) ultrantor_sha3_init(c, 16)
#define ultrantor_shake256_init(c) ultrantor_sha3_init(c, 32)
#define ultrantor_shake_update ultrantor_sha3_update

void ultrantor_shake_xof(sha3_ctx_t *c);
void ultrantor_shake_out(sha3_ctx_t *c, void *out, size_t len);

#endif

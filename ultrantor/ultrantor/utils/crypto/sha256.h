#ifndef SHA256_H
#define SHA256_H
#include <stdint.h>
#define SHA256_BLOCK_SIZE 64

typedef struct
{
    uint8_t data[64];
    uint32_t datalen;
    uint64_t bitlen;
    uint32_t state[8];
} SHA256_CTX;
void ultrantor_sha256_init(SHA256_CTX *ctx);
void ultrantor_sha256_update(SHA256_CTX *ctx, const uint8_t data[], size_t len);
void ultrantor_sha256_final(SHA256_CTX *ctx, uint8_t hash[]);

#endif
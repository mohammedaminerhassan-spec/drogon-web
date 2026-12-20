#ifndef MD5_H
#define MD5_H
#include <stddef.h>
#include <stdint.h>
#define MD5_BLOCK_SIZE 64

typedef struct
{
    uint8_t data[64];
    uint32_t datalen;
    uint64_t bitlen;
    uint32_t state[4];
} MD5_CTX;
void ultrantor_md5_init(MD5_CTX *ctx);
void ultrantor_md5_update(MD5_CTX *ctx, const uint8_t data[], size_t len);
void ultrantor_md5_final(MD5_CTX *ctx, uint8_t hash[]);

#endif
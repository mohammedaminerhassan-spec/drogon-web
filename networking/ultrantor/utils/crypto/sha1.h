#pragma once

#include <stdint.h>

typedef struct
{
    uint32_t state[5];
    // MUST be 32-bit: the carry logic in ultrantor_sha1_update relies on
    // count[0] wrapping at 2^32 bits into count[1]. A 64-bit count[0]
    // (e.g. size_t on x64) never wraps while count[1] += len >> 29 still
    // fires, double-counting the length for inputs >= 2^29 bytes.
    uint32_t count[2];
    unsigned char buffer[64];
} SHA1_CTX;

void ultrantor_sha1_transform(uint32_t state[5], const unsigned char buffer[64]);
void ultrantor_sha1_init(SHA1_CTX* context);
void ultrantor_sha1_update(SHA1_CTX* context,
                         const unsigned char* data,
                         size_t len);
void ultrantor_sha1_final(unsigned char digest[20], SHA1_CTX* context);

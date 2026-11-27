#ifndef PS5EMU_SHA1_H
#define PS5EMU_SHA1_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[5];
    uint64_t total;      /* octets traités */
    uint8_t  buf[64];
    size_t   fill;
} sha1_ctx;

void sha1_init(sha1_ctx *c);
void sha1_update(sha1_ctx *c, const void *data, size_t len);
void sha1_final(sha1_ctx *c, uint8_t out[20]);
void sha1(const void *data, size_t len, uint8_t out[20]);

#endif

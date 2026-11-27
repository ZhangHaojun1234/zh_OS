/* sha256.h - M50：TLS 用的 SHA-256 / HMAC-SHA256 */

#ifndef ZH_OS_SHA256_H
#define ZH_OS_SHA256_H

#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint8_t  buf[64];
    uint32_t used;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, uint32_t len);
void sha256_final(sha256_ctx *c, uint8_t out[32]);
void sha256(const void *data, uint32_t len, uint8_t out[32]);

typedef struct {
    sha256_ctx inner;
    sha256_ctx outer;
} hmac_sha256_ctx;

void hmac_sha256_init(hmac_sha256_ctx *c, const uint8_t *key, uint32_t keylen);
void hmac_sha256_update(hmac_sha256_ctx *c, const void *data, uint32_t len);
void hmac_sha256_final(hmac_sha256_ctx *c, uint8_t out[32]);

#endif

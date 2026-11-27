/* sha256.c - M50：FIPS 180-4 SHA-256 与 RFC 2104 HMAC-SHA256。
 * 纯软件实现，无堆分配；HMAC 的 ipad/opad 块在栈上，调用方只传 key。 */

#include "sha256.h"

#include <stdint.h>

static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t ror32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_block(sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64];
    uint32_t a, b, d, e, f, g, h, cc;
    uint32_t i;

    for (i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)p[i * 4u] << 24u) |
               ((uint32_t)p[i * 4u + 1u] << 16u) |
               ((uint32_t)p[i * 4u + 2u] << 8u) |
               (uint32_t)p[i * 4u + 3u];
    }
    for (i = 16u; i < 64u; ++i) {
        uint32_t s0 = ror32(w[i - 15u], 7u) ^ ror32(w[i - 15u], 18u) ^
                      (w[i - 15u] >> 3u);
        uint32_t s1 = ror32(w[i - 2u], 17u) ^ ror32(w[i - 2u], 19u) ^
                      (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];

    for (i = 0u; i < 64u; ++i) {
        uint32_t S1 = ror32(e, 6u) ^ ror32(e, 11u) ^ ror32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = ror32(a, 2u) ^ ror32(a, 13u) ^ ror32(a, 22u);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }

    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void sha256_init(sha256_ctx *c)
{
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u;
    c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu;
    c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total = 0u;
    c->used = 0u;
}

void sha256_update(sha256_ctx *c, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t i;

    c->total += (uint64_t)len;
    while (len != 0u) {
        uint32_t n = 64u - c->used;
        if (n > len) {
            n = len;
        }
        for (i = 0u; i < n; ++i) {
            c->buf[c->used + i] = p[i];
        }
        c->used += n;
        p += n;
        len -= n;
        if (c->used == 64u) {
            sha256_block(c, c->buf);
            c->used = 0u;
        }
    }
}

void sha256_final(sha256_ctx *c, uint8_t out[32])
{
    uint64_t bits = c->total * 8u;
    uint32_t i;
    uint8_t pad[72];
    uint32_t padlen;

    pad[0] = 0x80u;
    padlen = (c->used < 56u) ? (56u - c->used) : (120u - c->used);
    for (i = 1u; i < padlen; ++i) {
        pad[i] = 0u;
    }
    sha256_update(c, pad, padlen);
    for (i = 0u; i < 8u; ++i) {
        pad[i] = (uint8_t)(bits >> (56u - i * 8u));
    }
    sha256_update(c, pad, 8u);

    for (i = 0u; i < 8u; ++i) {
        out[i * 4u] = (uint8_t)(c->h[i] >> 24u);
        out[i * 4u + 1u] = (uint8_t)(c->h[i] >> 16u);
        out[i * 4u + 2u] = (uint8_t)(c->h[i] >> 8u);
        out[i * 4u + 3u] = (uint8_t)c->h[i];
    }
}

void sha256(const void *data, uint32_t len, uint8_t out[32])
{
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, data, len);
    sha256_final(&c, out);
}

void hmac_sha256_init(hmac_sha256_ctx *c, const uint8_t *key, uint32_t keylen)
{
    uint8_t k[64];
    uint8_t pad[64];
    uint32_t i;

    for (i = 0u; i < 64u; ++i) {
        k[i] = 0u;
    }
    if (keylen > 64u) {
        sha256(key, keylen, k);
    } else {
        for (i = 0u; i < keylen; ++i) {
            k[i] = key[i];
        }
    }
    for (i = 0u; i < 64u; ++i) {
        pad[i] = (uint8_t)(k[i] ^ 0x36u);
    }
    sha256_init(&c->inner);
    sha256_update(&c->inner, pad, 64u);
    for (i = 0u; i < 64u; ++i) {
        pad[i] = (uint8_t)(k[i] ^ 0x5cu);
    }
    sha256_init(&c->outer);
    sha256_update(&c->outer, pad, 64u);
}

void hmac_sha256_update(hmac_sha256_ctx *c, const void *data, uint32_t len)
{
    sha256_update(&c->inner, data, len);
}

void hmac_sha256_final(hmac_sha256_ctx *c, uint8_t out[32])
{
    uint8_t ih[32];
    sha256_final(&c->inner, ih);
    sha256_update(&c->outer, ih, 32u);
    sha256_final(&c->outer, out);
}

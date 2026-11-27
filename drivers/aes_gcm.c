/* aes_gcm.c - M50：AES-128 分组加密 + GCM 认证。
 * 只实现 TLS 1.2 需要的 AEAD：128 位密钥、96 位 IV、16 字节 tag。
 * S-box 由 GF(2^8) 求逆生成，避免手抄 256 字节表出错。 */

#include "aes_gcm.h"

#include <stdint.h>

static uint8_t SBOX[256];
static int     g_sbox_ready;

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; ++i) {
        if ((b & 1u) != 0u) {
            p ^= a;
        }
        {
            uint8_t hi = (uint8_t)(a & 0x80u);
            a = (uint8_t)(a << 1u);
            if (hi != 0u) {
                a ^= 0x1bu;
            }
        }
        b = (uint8_t)(b >> 1u);
    }
    return p;
}

static uint8_t rotl8(uint8_t x, uint32_t n)
{
    return (uint8_t)((x << n) | (x >> (8u - n)));
}

static void sbox_init(void)
{
    uint32_t a;
    if (g_sbox_ready) {
        return;
    }
    for (a = 0u; a < 256u; ++a) {
        uint8_t inv = 0u;
        if (a != 0u) {
            uint32_t b;
            for (b = 1u; b < 256u; ++b) {
                if (gmul((uint8_t)a, (uint8_t)b) == 1u) {
                    inv = (uint8_t)b;
                    break;
                }
            }
        }
        SBOX[a] = (uint8_t)(inv ^ rotl8(inv, 1u) ^ rotl8(inv, 2u) ^
                            rotl8(inv, 3u) ^ rotl8(inv, 4u) ^ 0x63u);
    }
    g_sbox_ready = 1;
}

void aes128_init(aes128_ctx *c, const uint8_t key[16])
{
    uint32_t i;
    uint8_t rcon = 1u;

    sbox_init();
    for (i = 0u; i < 16u; ++i) {
        c->rk[i] = key[i];
    }
    for (i = 16u; i < 176u; i += 4u) {
        uint8_t t0 = c->rk[i - 4u];
        uint8_t t1 = c->rk[i - 3u];
        uint8_t t2 = c->rk[i - 2u];
        uint8_t t3 = c->rk[i - 1u];
        if ((i % 16u) == 0u) {
            uint8_t tmp = t0;
            t0 = (uint8_t)(SBOX[t1] ^ rcon);
            t1 = SBOX[t2];
            t2 = SBOX[t3];
            t3 = SBOX[tmp];
            rcon = gmul(rcon, 2u);
        }
        c->rk[i + 0u] = (uint8_t)(c->rk[i - 16u] ^ t0);
        c->rk[i + 1u] = (uint8_t)(c->rk[i - 15u] ^ t1);
        c->rk[i + 2u] = (uint8_t)(c->rk[i - 14u] ^ t2);
        c->rk[i + 3u] = (uint8_t)(c->rk[i - 13u] ^ t3);
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *rk)
{
    uint32_t i;
    for (i = 0u; i < 16u; ++i) {
        s[i] ^= rk[i];
    }
}

static void sub_bytes(uint8_t s[16])
{
    uint32_t i;
    for (i = 0u; i < 16u; ++i) {
        s[i] = SBOX[s[i]];
    }
}

static void shift_rows(uint8_t s[16])
{
    uint8_t t[16];
    uint32_t r, c;
    for (r = 0u; r < 4u; ++r) {
        for (c = 0u; c < 4u; ++c) {
            t[r + 4u * c] = s[r + 4u * ((c + r) % 4u)];
        }
    }
    for (r = 0u; r < 16u; ++r) {
        s[r] = t[r];
    }
}

static uint8_t xtime(uint8_t x)
{
    return (uint8_t)((x << 1u) ^ (((x & 0x80u) != 0u) ? 0x1bu : 0u));
}

static void mix_columns(uint8_t s[16])
{
    uint32_t c;
    for (c = 0u; c < 4u; ++c) {
        uint8_t *p = &s[4u * c];
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        uint8_t t = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
        p[0] = (uint8_t)(a0 ^ t ^ xtime((uint8_t)(a0 ^ a1)));
        p[1] = (uint8_t)(a1 ^ t ^ xtime((uint8_t)(a1 ^ a2)));
        p[2] = (uint8_t)(a2 ^ t ^ xtime((uint8_t)(a2 ^ a3)));
        p[3] = (uint8_t)(a3 ^ t ^ xtime((uint8_t)(a3 ^ a0)));
    }
}

void aes128_encrypt_block(const aes128_ctx *c, const uint8_t in[16],
                          uint8_t out[16])
{
    uint8_t s[16];
    uint32_t i, round;

    sbox_init();
    for (i = 0u; i < 16u; ++i) {
        s[i] = in[i];
    }
    add_round_key(s, c->rk);
    for (round = 1u; round < 10u; ++round) {
        sub_bytes(s);
        shift_rows(s);
        mix_columns(s);
        add_round_key(s, c->rk + round * 16u);
    }
    sub_bytes(s);
    shift_rows(s);
    add_round_key(s, c->rk + 160u);
    for (i = 0u; i < 16u; ++i) {
        out[i] = s[i];
    }
}

/* ---- GHASH：GF(2^128)，按位 Russian peasant ---- */

static void ghash_mul(uint64_t *xh, uint64_t *xl, uint64_t yh, uint64_t yl)
{
    uint64_t zh = 0u, zl = 0u;
    uint64_t vh = yh, vl = yl;
    uint32_t i;

    for (i = 0u; i < 128u; ++i) {
        uint64_t bit;
        if (i < 64u) {
            bit = (*xh >> (63u - i)) & 1u;
        } else {
            bit = (*xl >> (127u - i)) & 1u;
        }
        if (bit != 0u) {
            zh ^= vh;
            zl ^= vl;
        }
        {
            uint64_t old_vh = vh;
            uint64_t lsb = vl & 1u;
            vl = (vl >> 1u) | (old_vh << 63u);
            vh = (vh >> 1u) ^ (lsb ? 0xe100000000000000ull : 0ull);
        }
    }
    *xh = zh;
    *xl = zl;
}

static void ghash_block(uint64_t *xh, uint64_t *xl, const uint8_t *p,
                        uint64_t yh, uint64_t yl)
{
    *xh ^= ((uint64_t)p[0] << 56u) | ((uint64_t)p[1] << 48u) |
           ((uint64_t)p[2] << 40u) | ((uint64_t)p[3] << 32u) |
           ((uint64_t)p[4] << 24u) | ((uint64_t)p[5] << 16u) |
           ((uint64_t)p[6] << 8u) | (uint64_t)p[7];
    *xl ^= ((uint64_t)p[8] << 56u) | ((uint64_t)p[9] << 48u) |
           ((uint64_t)p[10] << 40u) | ((uint64_t)p[11] << 32u) |
           ((uint64_t)p[12] << 24u) | ((uint64_t)p[13] << 16u) |
           ((uint64_t)p[14] << 8u) | (uint64_t)p[15];
    ghash_mul(xh, xl, yh, yl);
}

static void ghash_update(uint64_t *xh, uint64_t *xl,
                         const uint8_t *aad, uint32_t aadlen,
                         const uint8_t *ct, uint32_t len,
                         uint64_t yh, uint64_t yl)
{
    uint32_t i;
    uint8_t blk[16];

    for (i = 0u; i < aadlen; i += 16u) {
        uint32_t n = aadlen - i;
        uint32_t j;
        if (n > 16u) { n = 16u; }
        for (j = 0u; j < 16u; ++j) { blk[j] = 0u; }
        for (j = 0u; j < n; ++j) { blk[j] = aad[i + j]; }
        ghash_block(xh, xl, blk, yh, yl);
    }
    for (i = 0u; i < len; i += 16u) {
        uint32_t n = len - i;
        uint32_t j;
        if (n > 16u) { n = 16u; }
        for (j = 0u; j < 16u; ++j) { blk[j] = 0u; }
        for (j = 0u; j < n; ++j) { blk[j] = ct[i + j]; }
        ghash_block(xh, xl, blk, yh, yl);
    }
    for (i = 0u; i < 16u; ++i) { blk[i] = 0u; }
    {
        uint64_t ab = (uint64_t)aadlen * 8u;
        uint64_t cb = (uint64_t)len * 8u;
        for (i = 0u; i < 8u; ++i) {
            blk[i] = (uint8_t)(ab >> (56u - i * 8u));
            blk[8u + i] = (uint8_t)(cb >> (56u - i * 8u));
        }
    }
    ghash_block(xh, xl, blk, yh, yl);
}

static void ctr_crypt(const aes128_ctx *aes, const uint8_t iv[12],
                      const uint8_t *in, uint32_t len, uint8_t *out)
{
    uint8_t ctr[16];
    uint8_t ks[16];
    uint32_t off = 0u;
    uint32_t i;

    for (i = 0u; i < 12u; ++i) {
        ctr[i] = iv[i];
    }
    ctr[12] = 0u; ctr[13] = 0u; ctr[14] = 0u; ctr[15] = 2u;

    while (off < len) {
        uint32_t n = len - off;
        uint32_t j;
        if (n > 16u) { n = 16u; }
        aes128_encrypt_block(aes, ctr, ks);
        for (j = 0u; j < n; ++j) {
            out[off + j] = (uint8_t)(in[off + j] ^ ks[j]);
        }
        off += n;
        for (j = 16u; j > 12u; --j) {
            ctr[j - 1u] = (uint8_t)(ctr[j - 1u] + 1u);
            if (ctr[j - 1u] != 0u) {
                break;
            }
        }
    }
}

static void gcm_setup(const uint8_t key[16], aes128_ctx *aes,
                      uint64_t *yh, uint64_t *yl)
{
    uint8_t h[16];
    aes128_init(aes, key);
    aes128_encrypt_block(aes, (const uint8_t *)"\0\0\0\0\0\0\0\0"
                                          "\0\0\0\0\0\0\0\0", h);
    *yh = ((uint64_t)h[0] << 56u) | ((uint64_t)h[1] << 48u) |
          ((uint64_t)h[2] << 40u) | ((uint64_t)h[3] << 32u) |
          ((uint64_t)h[4] << 24u) | ((uint64_t)h[5] << 16u) |
          ((uint64_t)h[6] << 8u) | (uint64_t)h[7];
    *yl = ((uint64_t)h[8] << 56u) | ((uint64_t)h[9] << 48u) |
          ((uint64_t)h[10] << 40u) | ((uint64_t)h[11] << 32u) |
          ((uint64_t)h[12] << 24u) | ((uint64_t)h[13] << 16u) |
          ((uint64_t)h[14] << 8u) | (uint64_t)h[15];
}

int aes128_gcm_encrypt(const uint8_t key[16], const uint8_t iv[12],
                       const uint8_t *aad, uint32_t aadlen,
                       const uint8_t *in, uint32_t len,
                       uint8_t *out, uint8_t tag[16])
{
    aes128_ctx aes;
    uint64_t yh, yl, xh = 0u, xl = 0u;
    uint8_t j0[16], ek[16];
    uint32_t i;

    gcm_setup(key, &aes, &yh, &yl);
    ctr_crypt(&aes, iv, in, len, out);
    ghash_update(&xh, &xl, aad, aadlen, out, len, yh, yl);

    for (i = 0u; i < 12u; ++i) { j0[i] = iv[i]; }
    j0[12] = 0u; j0[13] = 0u; j0[14] = 0u; j0[15] = 1u;
    aes128_encrypt_block(&aes, j0, ek);
    tag[0] = (uint8_t)(ek[0] ^ (uint8_t)(xh >> 56u));
    tag[1] = (uint8_t)(ek[1] ^ (uint8_t)(xh >> 48u));
    tag[2] = (uint8_t)(ek[2] ^ (uint8_t)(xh >> 40u));
    tag[3] = (uint8_t)(ek[3] ^ (uint8_t)(xh >> 32u));
    tag[4] = (uint8_t)(ek[4] ^ (uint8_t)(xh >> 24u));
    tag[5] = (uint8_t)(ek[5] ^ (uint8_t)(xh >> 16u));
    tag[6] = (uint8_t)(ek[6] ^ (uint8_t)(xh >> 8u));
    tag[7] = (uint8_t)(ek[7] ^ (uint8_t)xh);
    tag[8] = (uint8_t)(ek[8] ^ (uint8_t)(xl >> 56u));
    tag[9] = (uint8_t)(ek[9] ^ (uint8_t)(xl >> 48u));
    tag[10] = (uint8_t)(ek[10] ^ (uint8_t)(xl >> 40u));
    tag[11] = (uint8_t)(ek[11] ^ (uint8_t)(xl >> 32u));
    tag[12] = (uint8_t)(ek[12] ^ (uint8_t)(xl >> 24u));
    tag[13] = (uint8_t)(ek[13] ^ (uint8_t)(xl >> 16u));
    tag[14] = (uint8_t)(ek[14] ^ (uint8_t)(xl >> 8u));
    tag[15] = (uint8_t)(ek[15] ^ (uint8_t)xl);
    return 0;
}

int aes128_gcm_decrypt(const uint8_t key[16], const uint8_t iv[12],
                       const uint8_t *aad, uint32_t aadlen,
                       const uint8_t *in, uint32_t len,
                       uint8_t *out, const uint8_t tag[16])
{
    aes128_ctx aes;
    uint64_t yh, yl, xh = 0u, xl = 0u;
    uint8_t j0[16], ek[16];
    uint8_t calc[16], diff = 0u;
    uint32_t i;

    gcm_setup(key, &aes, &yh, &yl);
    ghash_update(&xh, &xl, aad, aadlen, in, len, yh, yl);

    for (i = 0u; i < 12u; ++i) { j0[i] = iv[i]; }
    j0[12] = 0u; j0[13] = 0u; j0[14] = 0u; j0[15] = 1u;
    aes128_encrypt_block(&aes, j0, ek);
    calc[0] = (uint8_t)(ek[0] ^ (uint8_t)(xh >> 56u));
    calc[1] = (uint8_t)(ek[1] ^ (uint8_t)(xh >> 48u));
    calc[2] = (uint8_t)(ek[2] ^ (uint8_t)(xh >> 40u));
    calc[3] = (uint8_t)(ek[3] ^ (uint8_t)(xh >> 32u));
    calc[4] = (uint8_t)(ek[4] ^ (uint8_t)(xh >> 24u));
    calc[5] = (uint8_t)(ek[5] ^ (uint8_t)(xh >> 16u));
    calc[6] = (uint8_t)(ek[6] ^ (uint8_t)(xh >> 8u));
    calc[7] = (uint8_t)(ek[7] ^ (uint8_t)xh);
    calc[8] = (uint8_t)(ek[8] ^ (uint8_t)(xl >> 56u));
    calc[9] = (uint8_t)(ek[9] ^ (uint8_t)(xl >> 48u));
    calc[10] = (uint8_t)(ek[10] ^ (uint8_t)(xl >> 40u));
    calc[11] = (uint8_t)(ek[11] ^ (uint8_t)(xl >> 32u));
    calc[12] = (uint8_t)(ek[12] ^ (uint8_t)(xl >> 24u));
    calc[13] = (uint8_t)(ek[13] ^ (uint8_t)(xl >> 16u));
    calc[14] = (uint8_t)(ek[14] ^ (uint8_t)(xl >> 8u));
    calc[15] = (uint8_t)(ek[15] ^ (uint8_t)xl);

    for (i = 0u; i < 16u; ++i) {
        diff |= (uint8_t)(calc[i] ^ tag[i]);
    }
    if (diff != 0u) {
        return -1;
    }
    ctr_crypt(&aes, iv, in, len, out);
    return 0;
}

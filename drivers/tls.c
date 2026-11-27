/* tls.c - M50：TLS 1.2 客户端最小实现。
 *
 * 套件：ECDHE_RSA/ECDSA_WITH_AES_128_GCM_SHA256（0xC02F / 0xC02B）
 * 曲线：X25519；PRF：P_SHA256；记录层：AES-128-GCM。
 *
 * 本版只做加密与握手完整性（Finished 校验），**不校验证书链**，
 * 等价于 curl -k。后续 M51 再加证书验签。
 */

#include "tls.h"

#include <stdint.h>

#include "http.h"
#include "sha256.h"
#include "aes_gcm.h"
#include "x25519.h"
#include "p256.h"
#include "pit.h"
#include "shell.h"

#define TLS_MAX_PLAIN 16384u
#define TLS_REC_MAX   (TLS_MAX_PLAIN + 256u)
#define TLS_HS_MAX    32768u

static uint8_t  g_rec[TLS_REC_MAX];
static uint8_t  g_plain[TLS_MAX_PLAIN];
static uint8_t  g_app[TLS_MAX_PLAIN];
static uint32_t g_app_len;
static uint32_t g_app_pos;
static uint8_t  g_out[TLS_REC_MAX + 64u];

static uint8_t  g_hsbuf[TLS_HS_MAX];
static uint32_t g_hs_len;
static uint32_t g_hs_pos;
static sha256_ctx g_hash;

static uint8_t  g_client_random[32];
static uint8_t  g_server_random[32];
static uint8_t  g_master[48];
static uint8_t  g_ck[16];
static uint8_t  g_sk[16];
static uint8_t  g_civ[4];
static uint8_t  g_siv[4];
static uint64_t g_cseq;
static uint64_t g_sseq;
static int      g_ready;
static int      g_plain_first;

/* ---- 小工具 ---- */

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8u);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr24(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 16u);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)(v & 0xFFu);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

static uint32_t rd24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16u) | ((uint32_t)p[1] << 8u) | (uint32_t)p[2];
}

static void cpyn(uint8_t *d, const uint8_t *s, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static void zero(uint8_t *d, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        d[i] = 0u;
    }
}

/* ---- 随机数：优先 RDRAND，缺失时 xorshift 混 TSC/PIT ---- */

static uint64_t g_rand_state;

static uint64_t rdtsc64(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32u) | (uint64_t)lo;
}

static uint32_t cpuid_ecx1(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u));
    return c;
}

static uint32_t rdrand32(int *ok)
{
    uint32_t v = 0u;
    uint8_t carry = 0u;
    __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(carry));
    *ok = (carry != 0u);
    return v;
}

static uint64_t xorshift64(void)
{
    uint64_t x = g_rand_state;
    x ^= x << 13u;
    x ^= x >> 7u;
    x ^= x << 17u;
    g_rand_state = x;
    return x;
}

static void tls_random(uint8_t *out, uint32_t n)
{
    uint32_t i = 0u;
    int have_rdrand = ((cpuid_ecx1() & (1u << 30u)) != 0u);

    if (g_rand_state == 0u) {
        g_rand_state = rdtsc64() ^ ((uint64_t)pit_get_ticks() << 17u) ^
                      0x9E3779B97F4A7C15ull;
        if (g_rand_state == 0u) {
            g_rand_state = 1u;
        }
    }
    while (i < n) {
        uint32_t v;
        if (have_rdrand) {
            int ok = 0;
            int tries = 8;
            while (tries-- > 0) {
                v = rdrand32(&ok);
                if (ok) { break; }
            }
            if (!ok) { v = (uint32_t)xorshift64(); }
        } else {
            v = (uint32_t)xorshift64();
        }
        out[i++] = (uint8_t)(v >> 24u);
        if (i < n) { out[i++] = (uint8_t)(v >> 16u); }
        if (i < n) { out[i++] = (uint8_t)(v >> 8u); }
        if (i < n) { out[i++] = (uint8_t)v; }
    }
}

/* ---- TCP 记录收发 ---- */

static int read_exact(uint8_t *buf, uint32_t n, uint32_t timeout_ms)
{
    uint32_t off = 0u;
    while (off < n) {
        int r = http_net_recv(buf + off, n - off, timeout_ms);
        if (r <= 0) {
            return -1;
        }
        off += (uint32_t)r;
    }
    return 0;
}

/* 读一条 TLS 记录，payload 放进 g_rec；返回记录类型，-1 失败。 */
static int read_record(uint8_t *type, uint32_t *len, uint32_t timeout_ms)
{
    uint8_t hdr[5];
    uint32_t l;

    if (read_exact(hdr, 5u, timeout_ms) != 0) {
        return -1;
    }
    if (hdr[0] != 20u && hdr[0] != 21u && hdr[0] != 22u && hdr[0] != 23u) {
        return -1;
    }
    if (rd16(hdr + 1) != 0x0301u && rd16(hdr + 1) != 0x0303u) {
        return -1;
    }
    l = rd16(hdr + 3);
    if (l > TLS_REC_MAX) {
        return -1;
    }
    if (l != 0u && read_exact(g_rec, l, timeout_ms) != 0) {
        return -1;
    }
    *type = hdr[0];
    *len = l;
    return 0;
}

/* 明文记录发送 */
static int send_plain(uint8_t type, const uint8_t *data, uint32_t len)
{
    uint8_t hdr[5];
    if (len > TLS_MAX_PLAIN) {
        return -1;
    }
    hdr[0] = type;
    hdr[1] = 0x03u;
    /* 第一条 ClientHello 的 record 版本必须是 TLS 1.0(0x0301)；
     * 之后统一 0x0303。 */
    hdr[2] = g_plain_first ? 0x01u : 0x03u;
    g_plain_first = 0;
    wr16(hdr + 3, (uint16_t)len);
    if (http_net_send(hdr, 5u) != 0) {
        return -1;
    }
    if (len != 0u && http_net_send(data, len) != 0) {
        return -1;
    }
    return 0;
}

/* 加密记录发送；seq 用当前 g_cseq。 */
static int send_encrypted(uint8_t type, const uint8_t *data, uint32_t len)
{
    uint8_t aad[13];
    uint8_t iv[12];
    uint8_t tag[16];
    uint8_t seq[8];
    uint32_t i;
    uint32_t plen = 8u + len + 16u;

    if (len > TLS_MAX_PLAIN) {
        return -1;
    }
    for (i = 0u; i < 8u; ++i) {
        seq[i] = (uint8_t)(g_cseq >> (56u - i * 8u));
    }
    for (i = 0u; i < 4u; ++i) {
        iv[i] = g_civ[i];
    }
    for (i = 0u; i < 8u; ++i) {
        iv[4u + i] = seq[i];
    }
    for (i = 0u; i < 8u; ++i) {
        aad[i] = seq[i];
    }
    aad[8] = type;
    aad[9] = 0x03u;
    aad[10] = 0x03u;
    wr16(aad + 11, (uint16_t)len);

    g_out[0] = type;
    g_out[1] = 0x03u;
    g_out[2] = 0x03u;
    wr16(g_out + 3, (uint16_t)plen);
    cpyn(g_out + 5, seq, 8u);
    if (aes128_gcm_encrypt(g_ck, iv, aad, 13u, data, len, g_out + 13, tag) != 0) {
        return -1;
    }
    cpyn(g_out + 13u + len, tag, 16u);
    if (http_net_send(g_out, 5u + plen) != 0) {
        return -1;
    }
    g_cseq++;
    return 0;
}

/* 解密记录：payload 指向 g_rec；明文写 g_plain。 */
static int decrypt_record(uint8_t type, const uint8_t *payload, uint32_t plen,
                          uint32_t *outlen)
{
    uint8_t aad[13];
    uint8_t iv[12];
    uint8_t seq[8];
    uint32_t i;
    uint32_t ctlen;

    if (plen < 8u + 16u) {
        return -1;
    }
    ctlen = plen - 8u - 16u;
    for (i = 0u; i < 8u; ++i) {
        seq[i] = (uint8_t)(g_sseq >> (56u - i * 8u));
        aad[i] = seq[i];
    }
    aad[8] = type;
    aad[9] = 0x03u;
    aad[10] = 0x03u;
    wr16(aad + 11, (uint16_t)ctlen);
    for (i = 0u; i < 4u; ++i) {
        iv[i] = g_siv[i];
    }
    for (i = 0u; i < 8u; ++i) {
        iv[4u + i] = payload[i];
    }
    if (aes128_gcm_decrypt(g_sk, iv, aad, 13u, payload + 8u, ctlen,
                           g_plain, payload + 8u + ctlen) != 0) {
        return -1;
    }
    *outlen = ctlen;
    g_sseq++;
    return 0;
}

/* ---- PRF / Finished ---- */

static uint32_t s_len(const char *s)
{
    uint32_t n = 0u;
    while (s[n] != '\0') { ++n; }
    return n;
}

static void tls_prf(const uint8_t *secret, uint32_t slen, const char *label,
                    const uint8_t *seed, uint32_t seedlen,
                    uint8_t *out, uint32_t outlen)
{
    uint8_t sd[96];
    uint8_t a[32];
    uint8_t blk[32];
    uint32_t sn = 0u;
    uint32_t done = 0u;
    uint32_t i;
    hmac_sha256_ctx hc;

    while (label[sn] != '\0' && sn + seedlen < sizeof(sd)) {
        sd[sn] = (uint8_t)label[sn];
        ++sn;
    }
    for (i = 0u; i < seedlen && sn + i < sizeof(sd); ++i) {
        sd[sn + i] = seed[i];
    }
    sn += i;

    hmac_sha256_init(&hc, secret, slen);
    hmac_sha256_update(&hc, sd, sn);
    hmac_sha256_final(&hc, a);

    while (done < outlen) {
        uint32_t n;
        hmac_sha256_init(&hc, secret, slen);
        hmac_sha256_update(&hc, a, 32u);
        hmac_sha256_update(&hc, sd, sn);
        hmac_sha256_final(&hc, blk);
        n = outlen - done;
        if (n > 32u) { n = 32u; }
        for (i = 0u; i < n; ++i) {
            out[done + i] = blk[i];
        }
        done += n;
        hmac_sha256_init(&hc, secret, slen);
        hmac_sha256_update(&hc, a, 32u);
        hmac_sha256_final(&hc, a);
    }
}

/* ---- 握手消息缓冲 ---- */

static int hs_append_record(uint32_t timeout_ms)
{
    uint8_t type;
    uint32_t len;

    if (read_record(&type, &len, timeout_ms) != 0) {
        return -1;
    }
    if (type != 22u) {
        return -1;
    }
    if (g_hs_len + len > TLS_HS_MAX) {
        return -1;
    }
    cpyn(g_hsbuf + g_hs_len, g_rec, len);
    g_hs_len += len;
    return 0;
}

static int hs_next(uint8_t *type, uint32_t *len, uint32_t *off,
                   uint32_t timeout_ms)
{
    while (1) {
        if (g_hs_pos + 4u <= g_hs_len) {
            uint32_t l = rd24(g_hsbuf + g_hs_pos + 1u);
            if (l > TLS_MAX_PLAIN) {
                return -1;
            }
            if (g_hs_pos + 4u + l <= g_hs_len) {
                *type = g_hsbuf[g_hs_pos];
                *len = l;
                *off = g_hs_pos;
                sha256_update(&g_hash, g_hsbuf + g_hs_pos, 4u + l);
                g_hs_pos += 4u + l;
                return 0;
            }
        }
        if (hs_append_record(timeout_ms) != 0) {
            return -1;
        }
    }
}

/* ---- ClientHello ---- */

static uint32_t build_client_hello(uint8_t *o, const char *host)
{
    uint32_t n = 0u;
    uint32_t ext_at;
    uint32_t e;
    uint32_t hostlen = s_len(host);
    uint32_t i;

    o[n++] = 1u;             /* ClientHello */
    o[n++] = 0u; o[n++] = 0u; o[n++] = 0u;   /* 长度占位 */
    o[n++] = 3u; o[n++] = 3u;                /* TLS 1.2 */
    tls_random(o + n, 32u);
    cpyn(g_client_random, o + n, 32u);
    n += 32u;
    o[n++] = 0u;                             /* session id 空 */

    o[n++] = 0u; o[n++] = 4u;                /* cipher suites 长度 */
    o[n++] = 0xC0u; o[n++] = 0x2Fu;          /* ECDHE_RSA_AES128_GCM_SHA256 */
    o[n++] = 0xC0u; o[n++] = 0x2Bu;          /* ECDHE_ECDSA_AES128_GCM_SHA256 */

    o[n++] = 1u; o[n++] = 0u;                /* 只支持 null 压缩 */

    ext_at = n;
    n += 2u;

    /* server_name */
    e = n;
    o[n++] = 0u; o[n++] = 0u;                /* 扩展类型 0 */
    o[n++] = 0u; o[n++] = 0u;                /* 扩展长度占位 */
    o[n++] = 0u; o[n++] = 0u;                /* server_name_list 长度占位 */
    o[n++] = 0u;                             /* host_name 类型 */
    o[n++] = 0u; o[n++] = 0u;                /* host 长度占位 */
    for (i = 0u; i < hostlen; ++i) {
        o[n++] = (uint8_t)host[i];
    }
    wr16(o + e + 2u, (uint16_t)(5u + hostlen));
    wr16(o + e + 4u, (uint16_t)(3u + hostlen));
    wr16(o + e + 7u, (uint16_t)hostlen);

    /* supported_groups: x25519(29), secp256r1(23) */
    e = n;
    o[n++] = 0u; o[n++] = 0x0Au;
    o[n++] = 0u; o[n++] = 0x06u;
    o[n++] = 0u; o[n++] = 0x04u;
    o[n++] = 0u; o[n++] = 29u;
    o[n++] = 0u; o[n++] = 23u;

    /* ec_point_formats: uncompressed */
    e = n;
    o[n++] = 0u; o[n++] = 0x0Bu;
    o[n++] = 0u; o[n++] = 0x02u;
    o[n++] = 1u; o[n++] = 0u;

    /* signature_algorithms: rsa_pkcs1_sha256 / ecdsa_sha256 / rsa_pss */
    e = n;
    o[n++] = 0u; o[n++] = 0x0Du;
    o[n++] = 0u; o[n++] = 0x08u;
    o[n++] = 0u; o[n++] = 0x06u;
    o[n++] = 0x04u; o[n++] = 0x01u;
    o[n++] = 0x04u; o[n++] = 0x03u;
    o[n++] = 0x08u; o[n++] = 0x04u;

    wr16(o + ext_at, (uint16_t)(n - ext_at - 2u));
    wr24(o + 1u, n - 4u);
    return n;
}

/* ---- 握手解析 ---- */

static int g_server_pub_set;
static uint8_t g_server_pub[32];
static uint8_t g_server_p256[64];
static int g_curve;
static uint16_t g_cipher;

static int parse_server_hello(const uint8_t *b, uint32_t len)
{
    uint32_t sidlen;
    uint32_t p;

    if (len < 38u) {
        return -1;
    }
    if (rd16(b) != 0x0303u) {
        return -1;
    }
    cpyn(g_server_random, b + 2u, 32u);
    sidlen = b[34];
    p = 35u + sidlen;
    if (p + 3u > len) {
        return -1;
    }
    g_cipher = rd16(b + p);
    if (g_cipher != 0xC02Fu && g_cipher != 0xC02Bu) {
        err("tls: server selected unsupported cipher");
        return -1;
    }
    return (b[p + 2u] == 0u) ? 0 : -1;
}

static int parse_ske(const uint8_t *b, uint32_t len)
{
    uint16_t curve;
    uint32_t plen;
    uint32_t i;

    if (len < 4u || b[0] != 3u) {
        return -1;
    }
    curve = rd16(b + 1u);
    plen = b[3];
    if (curve == 29u) {
        if (plen != 32u || 4u + plen > len) {
            return -1;
        }
        for (i = 0u; i < 32u; ++i) {
            g_server_pub[i] = b[4u + i];
        }
    } else if (curve == 23u) {
        if (plen != 65u || 4u + plen > len || b[4u] != 4u) {
            return -1;
        }
        for (i = 0u; i < 64u; ++i) {
            g_server_p256[i] = b[5u + i];
        }
    } else {
        err("tls: server picked an unsupported curve");
        return -1;
    }
    g_curve = (int)curve;
    g_server_pub_set = 1;
    return 0;
}

/* ---- 对外接口 ---- */

int tls_connect(const char *host, uint32_t timeout_ms)
{
    uint8_t ch[1024];
    uint32_t chlen;
    uint8_t type;
    uint32_t len;
    uint32_t off;
    uint8_t priv[32];
    uint8_t cpub[64];
    uint8_t shared[32];
    uint8_t keyblock[40];
    uint8_t hval[32];
    uint8_t fin[16];
    uint8_t ccs = 1u;
    sha256_ctx hc;
    int got_done = 0;
    int got_ccs = 0;
    int got_finished = 0;

    g_ready = 0;
    g_app_len = 0u;
    g_app_pos = 0u;
    g_hs_len = 0u;
    g_hs_pos = 0u;
    g_server_pub_set = 0;
    g_cseq = 0u;
    g_sseq = 0u;

    sha256_init(&g_hash);
    g_plain_first = 1;
    chlen = build_client_hello(ch, host);
    sha256_update(&g_hash, ch, chlen);
    if (send_plain(22u, ch, chlen) != 0) {
        err("tls: sending ClientHello failed");
        return -1;
    }
    plain("tls: ClientHello sent");

    while (!got_done) {
        if (hs_next(&type, &len, &off, timeout_ms) != 0) {
            err("tls: handshake read failed");
            return -1;
        }
        if (type == 2u) {
            if (parse_server_hello(g_hsbuf + off + 4u, len) != 0) {
                err("tls: ServerHello rejected");
                return -1;
            }
            plain("tls: ServerHello ok");
        } else if (type == 11u) {
            /* Certificate：本版不校验 */
            plain("tls: server certificate received (not verified)");
        } else if (type == 12u) {
            if (parse_ske(g_hsbuf + off + 4u, len) != 0) {
                err("tls: ServerKeyExchange parse failed");
                return -1;
            }
            plain(g_curve == 23 ? "tls: secp256r1 key exchange received"
                                : "tls: x25519 key exchange received");
        } else if (type == 13u) {
            warn("tls: server requested a client certificate (ignored)");
        } else if (type == 14u) {
            got_done = 1;
        } else {
            err("tls: unexpected handshake message");
            return -1;
        }
    }
    if (!g_server_pub_set) {
        err("tls: no server key exchange");
        return -1;
    }

    tls_random(priv, 32u);
    if (g_curve == 23) {
        if (p256_base(cpub, priv) != 0 ||
            p256_ecdh(shared, priv, g_server_p256) != 0) {
            err("tls: P-256 key exchange failed");
            return -1;
        }
    } else {
        x25519_base(cpub, priv);
        x25519_scalarmult(shared, priv, g_server_pub);
    }

    {
        uint8_t rs[64];
        uint32_t i;
        for (i = 0u; i < 32u; ++i) {
            rs[i] = g_client_random[i];
            rs[32u + i] = g_server_random[i];
        }
        tls_prf(shared, 32u, "master secret", rs, 64u, g_master, 48u);
        g_master[0] = g_master[0]; /* 保持内存可见性，避免被优化掉 */
    }
    {
        uint8_t rs[64];
        uint32_t i;
        for (i = 0u; i < 32u; ++i) {
            rs[i] = g_server_random[i];
            rs[32u + i] = g_client_random[i];
        }
        tls_prf(g_master, 48u, "key expansion", rs, 64u, keyblock, 40u);
    }
    cpyn(g_ck, keyblock, 16u);
    cpyn(g_sk, keyblock + 16u, 16u);
    cpyn(g_civ, keyblock + 32u, 4u);
    cpyn(g_siv, keyblock + 36u, 4u);

    /* ClientKeyExchange */
    {
        uint8_t cke[70];
        uint32_t cklen;
        if (g_curve == 23) {
            cke[0] = 16u;
            wr24(cke + 1u, 66u);
            cke[4] = 65u;
            cke[5] = 4u;
            cpyn(cke + 6u, cpub, 64u);
            cklen = 70u;
        } else {
            cke[0] = 16u;
            wr24(cke + 1u, 33u);
            cke[4] = 32u;
            cpyn(cke + 5u, cpub, 32u);
            cklen = 37u;
        }
        sha256_update(&g_hash, cke, cklen);
        if (send_plain(22u, cke, cklen) != 0) {
            err("tls: sending ClientKeyExchange failed");
            return -1;
        }
    }

    /* client Finished（先算 verify，再哈希，再加密发送） */
    hc = g_hash;
    sha256_final(&hc, hval);
    tls_prf(g_master, 48u, "client finished", hval, 32u, fin + 4u, 12u);
    fin[0] = 20u;
    wr24(fin + 1u, 12u);
    sha256_update(&g_hash, fin, 16u);

    if (send_plain(20u, &ccs, 1u) != 0) {
        err("tls: sending ChangeCipherSpec failed");
        return -1;
    }
    if (send_encrypted(22u, fin, 16u) != 0) {
        err("tls: sending Finished failed");
        return -1;
    }

    /* 等 server CCS + Finished（NewSessionTicket 明文可忽略） */
    while (!got_finished) {
        if (read_record(&type, &len, timeout_ms) != 0) {
            err("tls: waiting server Finished failed");
            return -1;
        }
        if (type == 21u) {
            err("tls: server sent alert");
            return -1;
        }
        if (type == 20u) {
            got_ccs = 1;
            continue;
        }
        if (type == 22u) {
            uint32_t plainlen;
            if (!got_ccs) {
                continue;    /* 明文 NewSessionTicket */
            }
            if (decrypt_record(22u, g_rec, len, &plainlen) != 0) {
                err("tls: server Finished decrypt failed");
                return -1;
            }
            if (plainlen >= 16u && g_plain[0] == 20u) {
                uint8_t expect[12];
                sha256_ctx hs;
                hs = g_hash;
                sha256_final(&hs, hval);
                tls_prf(g_master, 48u, "server finished", hval, 32u, expect, 12u);
                {
                    uint32_t i;
                    uint8_t diff = 0u;
                    for (i = 0u; i < 12u; ++i) {
                        diff |= (uint8_t)(expect[i] ^ g_plain[4u + i]);
                    }
                    if (diff != 0u) {
                        err("tls: server Finished verify failed");
                        return -1;
                    }
                }
                got_finished = 1;
            }
            continue;
        }
        err("tls: unexpected record before Finished");
        return -1;
    }

    g_ready = 1;
    g_app_len = 0u;
    g_app_pos = 0u;
    warn("tls: handshake ok (certificate not verified)");
    return 0;
}

int tls_write(const uint8_t *buf, uint32_t len)
{
    while (len != 0u) {
        uint32_t n = len > TLS_MAX_PLAIN ? TLS_MAX_PLAIN : len;
        if (send_encrypted(23u, buf, n) != 0) {
            return -1;
        }
        buf += n;
        len -= n;
    }
    return 0;
}

int tls_read(uint8_t *buf, uint32_t max, uint32_t timeout_ms)
{
    if (!g_ready) {
        return -1;
    }
    if (g_app_pos < g_app_len) {
        uint32_t n = g_app_len - g_app_pos;
        uint32_t i;
        if (n > max) { n = max; }
        for (i = 0u; i < n; ++i) {
            buf[i] = g_app[g_app_pos + i];
        }
        g_app_pos += n;
        if (g_app_pos == g_app_len) {
            g_app_pos = 0u;
            g_app_len = 0u;
        }
        return (int)n;
    }

    while (1) {
        uint8_t type;
        uint32_t len;
        if (read_record(&type, &len, timeout_ms) != 0) {
            return -1;
        }
        if (type == 20u) {
            continue;
        }
        if (type == 21u) {
            return 0;       /* close_notify / alert 当作结束 */
        }
        if (type == 23u) {
            uint32_t plainlen;
            if (decrypt_record(23u, g_rec, len, &plainlen) != 0) {
                err("tls: application record decrypt failed");
                return -1;
            }
            if (plainlen == 0u) {
                continue;
            }
            cpyn(g_app, g_plain, plainlen);
            g_app_len = plainlen;
            g_app_pos = 0u;
            return tls_read(buf, max, timeout_ms);
        }
        if (type == 22u) {
            uint32_t plainlen;
            if (decrypt_record(22u, g_rec, len, &plainlen) != 0) {
                return -1;
            }
            continue;       /* post-handshake 消息忽略 */
        }
        return -1;
    }
}

/* http.c - M48：最小 TCP 客户端 + HTTP/1.0 GET + ext2 流式落盘。
 *
 * 目标很朴素：`wget http://10.0.2.2:8000/test.bin /test.bin`。
 *  - TCP 只做客户端，单连接、轮询收发，不实现窗口缩放 / SACK / 拥塞控制；
 *  - 收到的段严格按 seq 顺序吃，乱序/重复就回一个 ACK 等对方重传；
 *  - HTTP 只认 Content-Length（没有就报错，不猜 chunked）；
 *  - 内容边收边写盘：ext2_create_stream 的生成回调里直接向 TCP 要下一块，
 *    不把整份文件先塞进内存。
 */

#include "http.h"

#include "tls.h"

#include <stdint.h>

#include "e1000.h"
#include "pit.h"
#include "shell.h"
#include "../fs/ext2.h"

#define TCP_FIN 0x01u
#define TCP_SYN 0x02u
#define TCP_RST 0x04u
#define TCP_PSH 0x08u
#define TCP_ACK 0x10u

#define TCP_WINDOW 64240u

static uint8_t  g_mac[6];
static uint8_t  g_my_ip[4];
static uint8_t  g_peer_ip[4];
static uint8_t  g_peer_mac[6];
static uint16_t g_sport;
static uint16_t g_dport;
static uint32_t g_snd_nxt;
static uint32_t g_rcv_nxt;
static uint16_t g_ip_id;
static int      g_estab;
static int      g_eof;

/* 一个写满的段（MSS 1460）先落在这里，调用方要多少取多少 */
static uint32_t g_seg_reads;      /* [ADD] M48d */
static uint32_t g_seg_bytes;
static uint32_t g_ack_sends;
static uint32_t g_unacked;   /* [ADD] M48f：延迟 ACK 累计字节 */
static uint32_t g_port_seq;   /* [ADD] M48g：每次重连换源端口，避开 TIME_WAIT */
static uint32_t g_gap_ticks;   /* [ADD] M48e：相邻数据段到达间隔累计 */
static uint32_t g_gap_last;
static uint32_t g_gap_count;
static uint32_t g_gap_max;
static uint8_t  g_rxpend[1500];
static uint32_t g_rxpend_len;
static uint32_t g_rxpend_pos;

static uint8_t  g_tx[1514];
static uint8_t  g_rx[1514];

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8u);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24u);
    p[1] = (uint8_t)((v >> 16u) & 0xFFu);
    p[2] = (uint8_t)((v >> 8u) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint16_t rd16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

static uint32_t rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u) | (uint32_t)p[3];
}

static uint32_t sum_be(const uint8_t *p, uint32_t n, uint32_t sum)
{
    uint32_t i;

    for (i = 0u; i + 1u < n; i += 2u) {
        sum += ((uint32_t)p[i] << 8u) | (uint32_t)p[i + 1u];
    }
    if ((n & 1u) != 0u) {
        sum += (uint32_t)p[n - 1u] << 8u;
    }
    return sum;
}

static uint16_t fold_csum(uint32_t sum)
{
    while ((sum >> 16u) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16u);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t ip_csum(const uint8_t *ip)
{
    uint8_t tmp[20];
    uint32_t i;

    for (i = 0u; i < 20u; ++i) {
        tmp[i] = ip[i];
    }
    tmp[10] = 0u;
    tmp[11] = 0u;
    return fold_csum(sum_be(tmp, 20u, 0u));
}

static uint16_t tcp_csum(const uint8_t *tcp, uint32_t len)
{
    uint32_t s = 0u;

    s = sum_be(g_my_ip, 4u, s);
    s = sum_be(g_peer_ip, 4u, s);
    s += 0x0006u;                     /* zero + protocol */
    s += (uint16_t)len;               /* TCP 长度（16 位大端字） */
    s = sum_be(tcp, len, s);
    return fold_csum(s);
}

/* 发一个 TCP 段（以太 + IP + TCP 都现拼，内核低 1GB 恒等映射） */
static int send_tcp(uint8_t flags, const uint8_t *payload, uint32_t len)
{
    uint8_t *ip = g_tx + 14;
    uint8_t *tcp = ip + 20;
    uint32_t total = 20u + 20u + len;
    uint32_t i;

    if (len > 1460u) {
        return -1;
    }

    for (i = 0u; i < 6u; ++i) {
        g_tx[i] = g_peer_mac[i];
        g_tx[6u + i] = g_mac[i];
    }
    put16(g_tx + 12, 0x0800u);

    ip[0] = 0x45u;
    ip[1] = 0u;
    put16(ip + 2, (uint16_t)total);
    put16(ip + 4, (uint16_t)(g_ip_id++));
    put16(ip + 6, 0u);
    ip[8] = 64u;
    ip[9] = 6u;                        /* TCP */
    put16(ip + 10, 0u);
    for (i = 0u; i < 4u; ++i) {
        ip[12u + i] = g_my_ip[i];
        ip[16u + i] = g_peer_ip[i];
    }
    put16(ip + 10, ip_csum(ip));

    put16(tcp + 0, g_sport);
    put16(tcp + 2, g_dport);
    put32(tcp + 4, g_snd_nxt);
    put32(tcp + 8, ((flags & TCP_ACK) != 0u) ? g_rcv_nxt : 0u);
    tcp[12] = 0x50u;                   /* data offset = 5 */
    tcp[13] = flags;
    put16(tcp + 14, (uint16_t)TCP_WINDOW);
    put16(tcp + 16, 0u);
    put16(tcp + 18, 0u);

    for (i = 0u; i < len; ++i) {
        tcp[20u + i] = payload[i];
    }
    put16(tcp + 16, tcp_csum(tcp, 20u + len));

    return e1000_send(g_tx, 14u + total);
}

typedef struct {
    uint8_t        flags;
    uint32_t       seq;
    uint32_t       ack;
    uint32_t       payload_len;
    const uint8_t *payload;
} seg_t;

/* 收一个属于本连接的段；超时返回 -1 */
static int wait_seg(uint32_t timeout_ms, seg_t *out)
{
    uint64_t deadline = pit_get_ticks() + (uint64_t)(timeout_ms / 10u) + 1u;

    while (pit_get_ticks() <= deadline) {
        uint64_t left_ticks = deadline - pit_get_ticks();
        int n = e1000_recv(g_rx, sizeof(g_rx), (uint32_t)(left_ticks * 10u) + 1u);
        uint8_t *ip;
        uint8_t *tcp;
        uint32_t ihl;
        uint32_t thl;
        uint32_t total;
        uint32_t plen;
        uint32_t i;

        if (n < 44) {
            if (n < 0) {
                break;
            }
            continue;
        }
        if (rd16be(g_rx + 12) != 0x0800u) {
            continue;
        }
        ip = g_rx + 14;
        if (ip[9] != 6u) {
            continue;
        }
        for (i = 0u; i < 4u; ++i) {
            if (ip[12u + i] != g_peer_ip[i]) {
                break;
            }
        }
        if (i != 4u) {
            continue;
        }
        ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
        if (ihl < 20u || ihl > 60u) {
            continue;
        }
        tcp = ip + ihl;
        if (rd16be(tcp + 0) != g_dport || rd16be(tcp + 2) != g_sport) {
            continue;
        }
        thl = (uint32_t)(tcp[12] >> 4u) * 4u;
        if (thl < 20u) {
            continue;
        }
        total = rd16be(ip + 2);
        if (total < ihl + thl) {
            continue;
        }
        plen = total - ihl - thl;
        if (plen > 1460u) {
            plen = 1460u;
        }
        out->flags = tcp[13];
        out->seq = rd32be(tcp + 4);
        out->ack = rd32be(tcp + 8);
        out->payload_len = plen;
        out->payload = tcp + thl;
        return 1;
    }
    return -1;
}

static void send_ack(void)
{
    (void)send_tcp(TCP_ACK, (const uint8_t *)0, 0u);
}

/* [ADD] M48d：极简字符串/十进制拼接，避免多处手写倒序数字 */
static uint32_t s_app(char *d, uint32_t n, const char *str)
{
    while (*str != '\0') {
        d[n++] = *str++;
    }
    return n;
}

static uint32_t n_app(char *d, uint32_t n, uint32_t v)
{
    char tmp[10];
    uint32_t t = 0u;
    if (v == 0u) {
        tmp[t++] = '0';
    }
    while (v != 0u) {
        tmp[t++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (t != 0u) {
        d[n++] = tmp[--t];
    }
    return n;
}

static void pl_num(const char *pre, uint32_t v, const char *post)
{
    char buf[96];
    uint32_t n = 0u;
    n = s_app(buf, n, pre);
    n = n_app(buf, n, v);
    n = s_app(buf, n, post);
    buf[n] = '\0';
    sh_println(SH_PLAIN, buf);
}

static int tcp_connect(uint32_t timeout_ms)
{
    uint32_t isn = 0x5A5A0000u | ((uint32_t)pit_get_ticks() & 0xFFFFu);
    uint32_t base = isn;
    int tries;

    g_estab = 0;
    g_eof = 0;
    g_rxpend_len = 0u;
    g_rxpend_pos = 0u;
    g_rcv_nxt = 0u;

    for (tries = 0; tries < 3; ++tries) {
        uint64_t deadline;
        ++g_port_seq;
        g_sport = (uint16_t)(49152u + ((g_port_seq * 7919u + (uint32_t)pit_get_ticks()) & 0x3FFFu));
        g_unacked = 0u;
        g_snd_nxt = base;
        (void)send_tcp(TCP_SYN, (const uint8_t *)0, 0u);
        g_snd_nxt = base + 1u;

        deadline = pit_get_ticks() + (uint64_t)(timeout_ms / 10u) + 1u;
        while (pit_get_ticks() <= deadline) {
            seg_t s;
            uint64_t left = deadline - pit_get_ticks();
            if (wait_seg((uint32_t)(left * 10u) + 1u, &s) < 0) {
                break;
            }
            if ((s.flags & TCP_RST) != 0u) {
                return -1;
            }
            if ((s.flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
                s.ack == g_snd_nxt) {
                g_rcv_nxt = s.seq + 1u;
                g_snd_nxt = s.ack;
                send_ack();
                g_estab = 1;
                return 0;
            }
        }
    }
    return -1;
}

/* 读数据：>0 字节数，0 = 对端 FIN，-1 = 超时 / 复位 / 未建立 */
static int tcp_read(uint8_t *out, uint32_t max, uint32_t timeout_ms)
{
    uint64_t deadline;

    if (g_estab == 0) {
        return -1;
    }
    if (g_rxpend_pos < g_rxpend_len) {
        uint32_t n = g_rxpend_len - g_rxpend_pos;
        uint32_t i;
        if (n > max) {
            n = max;
        }
        for (i = 0u; i < n; ++i) {
            out[i] = g_rxpend[g_rxpend_pos + i];
        }
        g_rxpend_pos += n;
        if (g_rxpend_pos == g_rxpend_len) {
            g_rxpend_len = 0u;
            g_rxpend_pos = 0u;
        }
        return (int)n;
    }
    if (g_eof != 0) {
        return 0;
    }

    deadline = pit_get_ticks() + (uint64_t)(timeout_ms / 10u) + 1u;
    while (pit_get_ticks() <= deadline) {
        seg_t s;
        uint64_t left = deadline - pit_get_ticks();
        int r = wait_seg((uint32_t)(left * 10u) + 1u, &s);
        uint32_t i;

        if (r < 0) {
            break;
        }
        if ((s.flags & TCP_RST) != 0u) {
            return -1;
        }
        if (s.payload_len != 0u) {
            if (s.seq == g_rcv_nxt) {
                for (i = 0u; i < s.payload_len; ++i) {
                    g_rxpend[i] = s.payload[i];
                }
                g_rxpend_len = s.payload_len;
                g_rxpend_pos = 0u;
                g_rcv_nxt += s.payload_len;
                if ((s.flags & TCP_FIN) != 0u) {
                    g_rcv_nxt += 1u;
                    g_eof = 1;
                }
                ++g_seg_reads;              /* [ADD] M48d */
                g_seg_bytes += s.payload_len;
                {
                    uint32_t now = pit_get_ticks();
                    uint32_t gap = now - g_gap_last;
                    g_gap_last = now;
                    if (g_gap_count != 0u) {
                        g_gap_ticks += gap;
                        if (gap > g_gap_max) { g_gap_max = gap; }
                        ++g_gap_count;
                    } else {
                        ++g_gap_count;
                    }
                }
                g_unacked += s.payload_len;
                if (g_unacked >= 4096u || (s.flags & TCP_FIN) != 0u) {
                    send_ack();
                    ++g_ack_sends;
                    g_unacked = 0u;
                }
                return tcp_read(out, max, timeout_ms);
            }
            send_ack();      /* 乱序/重复：把当前 ACK 再报一遍，等重传 */
            continue;
        }
        if ((s.flags & TCP_FIN) != 0u) {
            g_rcv_nxt += 1u;
            g_eof = 1;
            send_ack();
            return 0;
        }
        /* 纯 ACK：忽略 */
    }
    return -1;
}

/* ---- HTTP 解析 ---- */

static int ci_starts(const char *s, const char *pre)
{
    while (*pre != '\0') {
        char a = *s++;
        char b = *pre++;
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a + 32);
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b + 32);
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

static int parse_u64(const char *s, uint64_t *out)
{
    uint64_t v = 0u;
    int any = 0;

    while (*s == ' ' || *s == '\t') {
        ++s;
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint64_t)(*s - '0');
        ++s;
        any = 1;
    }
    if (!any) {
        return -1;
    }
    *out = v;
    return 0;
}

static int parse_url(const char *url, char *host, uint32_t host_cap,
                     uint16_t *port, char *path, uint32_t path_cap,
                     int *is_tls)
{
    const char *p = url;
    uint32_t hn = 0u;
    uint32_t pn = 0u;
    uint32_t i;
    int tls = 0;

    if (ci_starts(p, "https://")) {
        tls = 1;
        p += 8;
    } else if (ci_starts(p, "http://")) {
        p += 7;
    } else {
        return -1;
    }

    while (*p != '\0' && *p != '/' && *p != ':' && hn + 1u < host_cap) {
        host[hn++] = *p++;
    }
    host[hn] = '\0';
    if (hn == 0u) {
        return -1;
    }

    *port = (uint16_t)(tls ? 443u : 80u);
    if (*p == ':') {
        uint64_t v = 0u;
        ++p;
        if (parse_u64(p, &v) != 0 || v == 0u || v > 65535u) {
            return -1;
        }
        *port = (uint16_t)v;
        while (*p >= '0' && *p <= '9') {
            ++p;
        }
    }

    if (*p == '\0') {
        path[0] = '/';
        path[1] = '\0';
        return 0;
    }
    if (*p != '/') {
        return -1;
    }
    for (i = 0u; *p != '\0' && i + 1u < path_cap; ++p) {
        path[i++] = *p;
    }
    path[i] = '\0';
    *is_tls = tls;
    return 0;
}

static int parse_ip4(const char *s, uint8_t out[4])
{
    uint32_t part = 0u;
    uint32_t n = 0u;
    int digits = 0;

    while (*s != '\0') {
        if (*s >= '0' && *s <= '9') {
            part = part * 10u + (uint32_t)(*s - '0');
            if (part > 255u) {
                return -1;
            }
            digits = 1;
        } else if (*s == '.') {
            if (!digits || n >= 3u) {
                return -1;
            }
            out[n++] = (uint8_t)part;
            part = 0u;
            digits = 0;
        } else {
            return -1;
        }
        ++s;
    }
    if (!digits || n != 3u) {
        return -1;
    }
    out[3] = (uint8_t)part;
    return 0;
}

/* 身体读取上下文：gen 回调直接向 TCP 要数据 */
typedef struct {
    const uint8_t *pend;
    uint32_t       pend_len;
    uint32_t       pend_pos;
    uint64_t       remain;
    uint32_t       timeout_ms;
    int            is_tls;
    uint64_t       done_bytes;   /* [ADD] M48b：已写入字节，用于进度打印 */
    uint32_t       next_mark;    /* [ADD] M48b：下一个进度阈值（KB） */
    int            err;
} body_ctx_t;

static void body_gen(uint64_t off, uint8_t *buf, uint32_t n, void *vctx)
{
    body_ctx_t *c = (body_ctx_t *)vctx;
    uint32_t done = 0u;

    (void)off;
    while (done < n) {
        if (c->pend_pos < c->pend_len) {
            uint32_t take = c->pend_len - c->pend_pos;
            uint32_t i;
            if (take > n - done) {
                take = n - done;
            }
            for (i = 0u; i < take; ++i) {
                buf[done + i] = c->pend[c->pend_pos + i];
            }
            c->pend_pos += take;
            done += take;
            continue;
        }
        if (c->remain == 0u) {
            c->err = 1;
            break;
        }
        {
            uint32_t want = n - done;
            int r;
            if (want > 1400u) {
                want = 1400u;
            }
            r = c->is_tls ? tls_read(buf + done, want, c->timeout_ms)
                          : tcp_read(buf + done, want, c->timeout_ms);
            if (r <= 0) {
                c->err = 1;
                break;
            }
            done += (uint32_t)r;
            if ((uint64_t)r > c->remain) {
                c->remain = 0u;
            } else {
                c->remain -= (uint64_t)r;
            }
        }
    }
    if (done < n) {
        uint32_t i;
        for (i = done; i < n; ++i) {
            buf[i] = 0u;
        }
    } else {
        c->done_bytes += (uint64_t)n;
        if (c->done_bytes >= ((uint64_t)c->next_mark << 10)) {
            uint32_t kb = (uint32_t)(c->done_bytes >> 10);
            pl_num("wget: ", kb, " KB written");
        }
    }
}

/* [ADD] M52.2a：浏览器内存模式的 chunked 解码。
 * 只服务“整页读进内存”的场景；wget 落盘仍要求 Content-Length。 */
typedef struct {
    const uint8_t *pend;
    uint32_t       pend_len;
    uint32_t       pend_pos;
    uint8_t        buf[2048];
    uint32_t       buf_len;
    uint32_t       buf_pos;
    uint32_t       timeout_ms;
    int            is_tls;
    int            err;
    int            eof;
} chunk_reader_t;

static int chunk_byte(chunk_reader_t *r, uint8_t *out)
{
    if (r->pend_pos < r->pend_len) {
        *out = r->pend[r->pend_pos++];
        return 0;
    }
    if (r->buf_pos < r->buf_len) {
        *out = r->buf[r->buf_pos++];
        return 0;
    }
    int n = r->is_tls
          ? tls_read(r->buf, (uint32_t)sizeof(r->buf), r->timeout_ms)
          : tcp_read(r->buf, (uint32_t)sizeof(r->buf), r->timeout_ms);
    if (n == 0) {
        r->eof = 1;
        r->err = 1;
        return -1;
    }
    if (n < 0) {
        r->err = 1;
        return -1;
    }
    r->buf_len = (uint32_t)n;
    r->buf_pos = 1u;
    *out = r->buf[0];
    return 0;
}

static int chunk_line(chunk_reader_t *r, char *out, uint32_t cap)
{
    uint32_t n = 0u;
    uint8_t c;

    if (cap == 0u) return -1;
    while (chunk_byte(r, &c) == 0) {
        if (c == '\n') {
            if (n > 0u && out[n - 1u] == '\r') --n;
            out[n] = '\0';
            return 0;
        }
        if (n + 1u < cap) out[n++] = (char)c;
    }
    return -1;
}

static int chunk_parse_size(const char *s, uint64_t *out)
{
    uint64_t v = 0u;
    int any = 0;

    while (*s == ' ' || *s == '\t') ++s;
    while (*s != '\0') {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else break;
        if (v > 0x10000000u) return -1;
        v = (v << 4u) | (uint64_t)d;
        any = 1;
        ++s;
    }
    if (!any) return -1;
    *out = v;
    return 0;
}

/* 返回 0 成功，-1 网络/格式错误，-2 页面超过缓冲上限。 */
static int http_read_chunked_mem(const uint8_t *pend, uint32_t pend_len,
                                 uint8_t *mem, uint32_t cap, uint32_t *used,
                                 uint32_t timeout_ms, int is_tls)
{
    chunk_reader_t r;
    uint32_t n = 0u;

    r.pend = pend;
    r.pend_len = pend_len;
    r.pend_pos = 0u;
    r.buf_len = 0u;
    r.buf_pos = 0u;
    r.timeout_ms = timeout_ms;
    r.is_tls = is_tls;
    r.err = 0;
    r.eof = 0;

    while (1) {
        char line[80];
        uint64_t size;
        if (chunk_line(&r, line, (uint32_t)sizeof(line)) != 0) return -1;
        if (chunk_parse_size(line, &size) != 0) return -1;
        if (size == 0u) {
            /* 吃掉 trailer，直到空行 */
            while (1) {
                if (chunk_line(&r, line, (uint32_t)sizeof(line)) != 0) return -1;
                if (line[0] == '\0') break;
            }
            break;
        }
        if (size > (uint64_t)(cap - n)) return -2;
        for (uint64_t k = 0u; k < size; ++k) {
            uint8_t c;
            if (chunk_byte(&r, &c) != 0) return -1;
            mem[n++] = c;
        }
        /* 每个 chunk 后面必须有 CRLF（容忍只有 LF） */
        uint8_t a, b;
        if (chunk_byte(&r, &a) != 0) return -1;
        if (a == '\r') {
            if (chunk_byte(&r, &b) != 0 || b != '\n') return -1;
        } else if (a != '\n') {
            return -1;
        }
    }
    *used = n;
    return 0;
}

/* [ADD] M52.2b：没有 Content-Length、也没有 chunked 的响应。
 * HTTP/1.0 请求下 Cloudflare 会直接在 FIN 处结束正文，只能读到连接关闭。 */
static int http_read_close_mem(const uint8_t *pend, uint32_t pend_len,
                               uint8_t *mem, uint32_t cap, uint32_t *used,
                               uint32_t timeout_ms, int is_tls)
{
    chunk_reader_t r;
    uint32_t n = 0u;
    uint8_t c;

    r.pend = pend;
    r.pend_len = pend_len;
    r.pend_pos = 0u;
    r.buf_len = 0u;
    r.buf_pos = 0u;
    r.timeout_ms = timeout_ms;
    r.is_tls = is_tls;
    r.err = 0;
    r.eof = 0;

    while (chunk_byte(&r, &c) == 0) {
        if (n >= cap) {
            return -2;
        }
        mem[n++] = c;
    }
    if (r.eof == 0 && n == 0u) {
        return -1;
    }
    *used = n;
    return 0;
}

static int http_get_depth(const char *url, const char *save_path, uint64_t *out_len,
                           uint8_t *mem, uint32_t mem_cap, uint32_t *mem_used,
                           uint32_t timeout_ms, uint32_t depth)
{
    static char host[64];
    static char path[192];
    static char req[320];
    static uint8_t hdr[8192];
    static char req_host[64];
    uint16_t port;
    uint32_t hlen = 0u;
    uint32_t head_end = 0u;
    uint32_t i;
    uint64_t content_len = 0u;
    int have_len = 0;
    int chunked = 0;
    int status = 0;
    body_ctx_t body;
    uint32_t ino = 0u, blocks = 0u, ptrs = 0u, i1 = 0u, i2 = 0u, i3 = 0u;
    uint32_t t_start = 0u;
    int is_tls = 0;
    int rc;

    t_start = pit_get_ticks();

    if (out_len != (uint64_t *)0) {
        *out_len = 0u;
    }
    if (mem_used != (uint32_t *)0) {
        *mem_used = 0u;
    }
    if (!e1000_present()) {
        err("wget: no e1000 controller");
        return -1;
    }
    if (save_path != (const char *)0 && ext2_mounted() == 0) {
        err("wget: ext2 not mounted, run ext2mount first");
        return -1;
    }
    if (parse_url(url, host, sizeof(host), &port, path, sizeof(path), &is_tls) != 0) {
        err("wget: only http:// or https://host[:port]/path is supported");
        return -1;
    }

    for (i = 0u; host[i] != '\0' && i + 1u < sizeof(req_host); ++i) {
        req_host[i] = host[i];
    }
    req_host[i] = '\0';

    if (parse_ip4(host, g_peer_ip) != 0) {
        plain("wget: resolving host ...");
        if (net_dns_lookup(host, g_peer_ip, 800u) != 0) {
            err("wget: DNS lookup failed");
            return -1;
        }
    }

    e1000_mac(g_mac);
    net_get_ip(g_my_ip);
    g_dport = port;
    g_ip_id = (uint16_t)(0x4000u | ((uint32_t)pit_get_ticks() & 0x3FFFu));

    if (net_arp_next_hop(g_peer_ip, g_peer_mac) != 0) {
        err("wget: ARP failed (no gateway?)");
        return -1;
    }
    plain("wget: connecting ...");
    if (tcp_connect(1000u) != 0) {
        err("wget: TCP connect failed");
        return -1;
    }
    ok("wget: TCP connected");
    if (is_tls) {
        if (tls_connect(req_host, 3000u) != 0) {
            err("wget: TLS handshake failed");
            return -1;
        }
    }

    /* 拼 GET 请求 */
    {
        uint32_t n = 0u;
        const char *parts[5];
        parts[0] = "GET ";
        parts[1] = path;
        parts[2] = " HTTP/1.0\r\nHost: ";
        parts[3] = req_host;
        parts[4] = "\r\nUser-Agent: zh_OS-downloader\r\nConnection: close\r\n\r\n";
        for (i = 0u; i < 5u; ++i) {
            const char *s = parts[i];
            while (*s != '\0' && n + 1u < sizeof(req)) {
                req[n++] = *s++;
            }
        }
        req[n] = '\0';
        if (is_tls) {
            if (tls_write((const uint8_t *)req, n) != 0) {
                err("wget: sending request failed");
                return -1;
            }
        } else {
            if (send_tcp((uint8_t)(TCP_PSH | TCP_ACK), (const uint8_t *)req, n) != 0) {
                err("wget: sending request failed");
                return -1;
            }
            g_snd_nxt += n;
        }
    }

    /* 读响应头，直到 \r\n\r\n（头最多 8KB） */
    while (hlen < sizeof(hdr)) {
        int r = is_tls ? tls_read(hdr + hlen, (uint32_t)(sizeof(hdr) - hlen), timeout_ms)
                       : tcp_read(hdr + hlen, (uint32_t)(sizeof(hdr) - hlen), timeout_ms);
        if (r <= 0) {
            err("wget: bad HTTP response");
            return -1;
        }
        hlen += (uint32_t)r;
        for (i = 3u; i < hlen; ++i) {
            if (hdr[i - 3u] == '\r' && hdr[i - 2u] == '\n' &&
                hdr[i - 1u] == '\r' && hdr[i] == '\n') {
                head_end = i + 1u;
                break;
            }
        }
        if (head_end != 0u) {
            break;
        }
    }
    if (head_end == 0u) {
        err("wget: HTTP header too large");
        return -1;
    }

    /* 状态行：HTTP/1.x NNN */
    {
        uint32_t p = 0u;
        while (p < head_end && hdr[p] != ' ') {
            ++p;
        }
        while (p < head_end && (hdr[p] == ' ' || hdr[p] == '\t')) {
            ++p;
        }
        while (p < head_end && hdr[p] >= '0' && hdr[p] <= '9') {
            status = status * 10 + (int)(hdr[p] - '0');
            ++p;
        }
    }
    if (status != 200) {
        int is_redirect = (status == 301 || status == 302 || status == 303 ||
                           status == 307 || status == 308);
        const char *loc = (const char *)0;
        uint32_t loc_len = 0u;

        if (is_redirect) {
            uint32_t p = 0u;
            while (p < head_end) {
                uint32_t eol = p;
                while (eol < head_end && hdr[eol] != '\n') {
                    ++eol;
                }
                if (ci_starts((const char *)hdr + p, "location:")) {
                    loc = (const char *)hdr + p + 9u;
                    while (loc_len < (eol - p) &&
                           (*loc == ' ' || *loc == '\t')) {
                        ++loc;
                    }
                    loc_len = (eol - p) - (uint32_t)(loc - ((const char *)hdr + p));
                    while (loc_len > 0u &&
                           (loc[loc_len - 1u] == '\r' || loc[loc_len - 1u] == ' ')) {
                        --loc_len;
                    }
                }
                p = eol + 1u;
            }
        }

        if (is_redirect && loc != (const char *)0 && loc_len > 0u && depth < 3u) {
            char newurl[256];
            uint32_t n = 0u, k;

            pl_num("wget: HTTP redirect ", (uint32_t)status, ", following ...");
            if ((loc_len >= 7u &&
                 loc[0] == 'h' && loc[1] == 't' && loc[2] == 't' && loc[3] == 'p' &&
                 loc[4] == ':' && loc[5] == '/' && loc[6] == '/') ||
                (loc_len >= 8u &&
                 loc[0] == 'h' && loc[1] == 't' && loc[2] == 't' && loc[3] == 'p' &&
                 loc[4] == 's' && loc[5] == ':' && loc[6] == '/' && loc[7] == '/')) {
                for (k = 0u; k < loc_len && n + 1u < sizeof(newurl); ++k) {
                    newurl[n++] = loc[k];
                }
            } else if (loc[0] == '/') {
                const char *pre = is_tls ? "https://" : "http://";
                while (*pre != '\0' && n + 1u < sizeof(newurl)) { newurl[n++] = *pre++; }
                for (k = 0u; req_host[k] != '\0' && n + 1u < sizeof(newurl); ++k) {
                    newurl[n++] = req_host[k];
                }
                if ((is_tls && port != 443u) || (!is_tls && port != 80u)) {
                    newurl[n++] = ':';
                    n = n_app(newurl, n, (uint32_t)port);
                }
                for (k = 0u; k < loc_len && n + 1u < sizeof(newurl); ++k) {
                    newurl[n++] = loc[k];
                }
            } else {
                err("wget: only http:// or https:// redirect targets are supported");
                return -1;
            }
            newurl[n] = '\0';

            (void)send_tcp(TCP_FIN | TCP_ACK, (const uint8_t *)0, 0u);
            g_snd_nxt += 1u;
            g_estab = 0;
            return http_get_depth(newurl, save_path, out_len, mem, mem_cap,
                                  mem_used, timeout_ms, depth + 1u);
        }

        err("wget: HTTP status is not 200");
        return -1;
    }

    /* 逐行找 Content-Length */
    {
        uint32_t p = 0u;
        while (p < head_end) {
            uint32_t eol = p;
            while (eol < head_end && hdr[eol] != '\n') {
                ++eol;
            }
            if (ci_starts((const char *)hdr + p, "content-length:")) {
                uint64_t v = 0u;
                const char *vptr = (const char *)hdr + p + 15u;
                if (parse_u64(vptr, &v) == 0) {
                    content_len = v;
                    have_len = 1;
                }
            } else if (ci_starts((const char *)hdr + p, "transfer-encoding:")) {
                for (uint32_t q = p; q < eol; ++q) {
                    if (ci_starts((const char *)hdr + q, "chunked")) {
                        chunked = 1;
                    }
                }
            }
            p = eol + 1u;
        }
    }
    if (!have_len && !chunked && mem == (uint8_t *)0) {
        err("wget: no Content-Length (chunked not supported)");
        return -1;
    }
    if (chunked && mem == (uint8_t *)0) {
        err("wget: chunked needs the browser memory reader");
        return -1;
    }

    ok("http: HTTP 200");

    /* [ADD] M52.2：浏览器内存模式，直接收进调用方缓冲，不碰 ext2。 */
    if (mem != (uint8_t *)0) {
        uint32_t got = 0u;
        if (chunked) {
            int cr = http_read_chunked_mem(hdr + head_end, hlen - head_end,
                                           mem, mem_cap, &got,
                                           timeout_ms, is_tls);
            if (cr == -2) {
                err("http: page larger than buffer");
                return -2;
            }
            if (cr != 0) {
                err("http: chunked body failed");
                return -1;
            }
        } else if (!have_len) {
            int cr = http_read_close_mem(hdr + head_end, hlen - head_end,
                                         mem, mem_cap, &got,
                                         timeout_ms, is_tls);
            if (cr == -2) {
                err("http: page larger than buffer");
                return -2;
            }
            if (cr != 0) {
                err("http: connection ended early");
                return -1;
            }
        } else {
            if (content_len > (uint64_t)mem_cap) {
                err("http: page larger than buffer");
                return -2;
            }
            body.pend = hdr + head_end;
            body.pend_len = hlen - head_end;
            body.pend_pos = 0u;
            body.remain = content_len;
            body.timeout_ms = timeout_ms;
            body.is_tls = is_tls;
            body.done_bytes = 0u;
            body.next_mark = 1024u;
            body.err = 0;
            if (content_len > 0u) {
                body_gen(0u, mem, (uint32_t)content_len, &body);
            }
            if (body.err != 0) {
                err("http: connection ended early");
                return -1;
            }
            got = (uint32_t)content_len;
        }
        if (mem_used != (uint32_t *)0) {
            *mem_used = got;
        }
        (void)send_tcp(TCP_FIN | TCP_ACK, (const uint8_t *)0, 0u);
        g_snd_nxt += 1u;
        g_estab = 0;
        if (out_len != (uint64_t *)0) {
            *out_len = (uint64_t)got;
        }
        return 0;
    }

    /* [ADD] M48b：目标已存在则先删除（覆盖下载） */
    {
        uint64_t old_size = 0u;
        if (ext2_size(save_path, &old_size) == 0) {
            uint32_t dummy_ino = 0u, dummy_free = 0u;
            pl_num("wget: overwriting existing file, ", (uint32_t)old_size, " bytes");
            if (ext2_unlink(save_path, &dummy_ino, &dummy_free) != EXT2_OK) {
                err("wget: cannot remove old file");
                return -1;
            }
        }
    }

    body.pend = hdr + head_end;
    body.pend_len = hlen - head_end;
    body.pend_pos = 0u;
    body.remain = content_len;
    body.timeout_ms = timeout_ms;
    body.is_tls = is_tls;
    body.done_bytes = 0u;
    body.next_mark = 1024u;
    body.err = 0;

    if (save_path == (const char *)0) {
        /* [ADD] M48c：-n 模式，只测网络，不写盘 */
        static uint8_t sink[4096];
        uint64_t left = content_len;
        while (left > 0u) {
            uint32_t want = (left > (uint64_t)sizeof(sink))
                            ? (uint32_t)sizeof(sink) : (uint32_t)left;
            body_gen(content_len - left, sink, want, &body);
            if (body.err != 0) {
                err("wget: connection ended early");
                return -1;
            }
            left -= (uint64_t)want;
        }
        rc = EXT2_OK;
    } else {
        rc = ext2_create_stream(save_path, content_len, body_gen, &body,
                                &ino, &blocks, &ptrs, &i1, &i2, &i3);
        if (rc != EXT2_OK) {
            uint32_t dummy_ino = 0u, dummy_free = 0u;
            err("wget: ext2 write failed");
            (void)ext2_unlink(save_path, &dummy_ino, &dummy_free);
            return -1;
        }
        if (body.err != 0) {
            uint32_t dummy_ino = 0u, dummy_free = 0u;
            err("wget: connection ended early, file removed");
            (void)ext2_unlink(save_path, &dummy_ino, &dummy_free);
            return -1;
        }
    }

    /* 礼貌收尾：ACK 之后发 FIN 不等待（服务器通常已经 close） */
    (void)send_tcp(TCP_FIN | TCP_ACK, (const uint8_t *)0, 0u);
    g_snd_nxt += 1u;
    g_estab = 0;

    {
        uint32_t elapsed = pit_get_ticks() - t_start;
        char buf[80];
        uint32_t n = 0u;
        uint32_t kbs = 0u;

        if (elapsed > 0u) {
            kbs = (uint32_t)((content_len / 1024u) * 100u / (uint64_t)elapsed);
        }
        n = s_app(buf, n, "wget: done in ");
        n = n_app(buf, n, elapsed / 100u);
        n = s_app(buf, n, ".");
        buf[n++] = (char)('0' + (elapsed % 100u) / 10u);
        buf[n++] = (char)('0' + (elapsed % 100u) % 10u);
        n = s_app(buf, n, " s, avg ");
        n = n_app(buf, n, kbs);
        n = s_app(buf, n, " KB/s");
        buf[n] = '\0';
        plain(buf);
    }
    {
        char st[96];
        uint32_t n = 0u;
        n = s_app(st, n, "net stats: segs=");
        n = n_app(st, n, g_seg_reads);
        n = s_app(st, n, " bytes=");
        n = n_app(st, n, g_seg_bytes);
        n = s_app(st, n, " txwait_ms=");
        n = n_app(st, n, e1000_tx_wait_ms());
        n = s_app(st, n, " gap_avg_ms=");
        n = n_app(st, n, (g_gap_count > 1u) ? (g_gap_ticks * 10u / (g_gap_count - 1u)) : 0u);
        n = s_app(st, n, " gap_max_ms=");
        n = n_app(st, n, g_gap_max * 10u);
        st[n] = '\0';
        plain(st);
    }

    if (out_len != (uint64_t *)0) {
        *out_len = content_len;
    }
    return 0;
}

/* [ADD] M50：把 TCP 连接/收发暴露给 TLS 层。
 * http_get_depth 先设置 g_peer_ip/g_dport/ARP/MAC，再调 http_net_connect。 */
int http_net_connect(uint32_t timeout_ms)
{
    return tcp_connect(timeout_ms);
}

int http_net_send(const uint8_t *buf, uint32_t len)
{
    while (len != 0u) {
        uint32_t n = len > 1460u ? 1460u : len;
        if (send_tcp((uint8_t)(TCP_PSH | TCP_ACK), buf, n) != 0) {
            return -1;
        }
        g_snd_nxt += n;
        buf += n;
        len -= n;
    }
    return 0;
}

int http_net_recv(uint8_t *buf, uint32_t max, uint32_t timeout_ms)
{
    return tcp_read(buf, max, timeout_ms);
}

/* [ADD] M52：通用 TCP 打开。复用 wget 的 peer_ip/端口/ARP 状态，
 * RFB 客户端只需要传 host + port，不需要伪造一个 HTTP URL。 */
int net_tcp_open(const char *host, uint16_t port, uint32_t timeout_ms)
{
    if (!e1000_present()) {
        return -1;
    }
    if (parse_ip4(host, g_peer_ip) != 0) {
        if (net_dns_lookup(host, g_peer_ip, 800u) != 0) {
            return -2;
        }
    }

    e1000_mac(g_mac);
    net_get_ip(g_my_ip);
    g_dport = port;
    g_ip_id = (uint16_t)(0x4000u | ((uint32_t)pit_get_ticks() & 0x3FFFu));
    if (net_arp_next_hop(g_peer_ip, g_peer_mac) != 0) {
        return -3;
    }
    return tcp_connect(timeout_ms);
}

void net_tcp_close(void)
{
    if (g_estab != 0) {
        (void)send_tcp(TCP_FIN | TCP_ACK, (const uint8_t *)0, 0u);
        g_estab = 0;
    }
}

/* [ADD] M48g：每次下载重置统计；重定向从 depth=0 起步 */
int net_http_get(const char *url, const char *save_path, uint64_t *out_len,
                 uint32_t timeout_ms)
{
    g_seg_reads = 0u;
    g_seg_bytes = 0u;
    g_ack_sends = 0u;
    g_gap_ticks = 0u;
    g_gap_last = 0u;
    g_gap_count = 0u;
    g_gap_max = 0u;
    g_unacked = 0u;
    return http_get_depth(url, save_path, out_len, (uint8_t *)0, 0u,
                          (uint32_t *)0, timeout_ms, 0u);
}

int net_http_get_mem(const char *url, uint8_t *buf, uint32_t cap,
                     uint32_t *out_len, uint32_t timeout_ms)
{
    g_seg_reads = 0u;
    g_seg_bytes = 0u;
    g_ack_sends = 0u;
    g_gap_ticks = 0u;
    g_gap_last = 0u;
    g_gap_count = 0u;
    g_gap_max = 0u;
    g_unacked = 0u;
    return http_get_depth(url, (const char *)0, (uint64_t *)0, buf, cap,
                          out_len, timeout_ms, 0u);
}

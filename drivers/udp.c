/* udp.c - [N5.4b] 最小 UDP 收发：给 ring3 的 SOCK_DGRAM 和 glibc 的 DNS 解析器用。
 *
 * 只做单机单队列：一个 1514 字节发送缓冲 + 一个 1514 字节接收缓冲，
 * 不排队、不做分片重组（DF 置位，超过 1472 字节直接返回 -1）。
 * UDP 校验和填 0——IPv4 下这是显式合法的“未校验”。
 */

#include "udp.h"

#include "e1000.h"
#include "pit.h"

#include <stdint.h>

static uint8_t g_udp_tx[1514];
static uint8_t g_udp_rx[1514];
static uint16_t g_udp_id = 1u;

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8u);
    p[1] = (uint8_t)(v & 0xFFu);
}

static uint16_t rd16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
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

/* UDP 校验和（含 IPv4 伪头）。0x0000 的校验和字段在协议里表示“不算校验和”，
 * 计算结果正好为 0 时要写成 0xFFFF（RFC 768）。 */
static uint16_t udp_csum(const uint8_t *udp, uint32_t len,
                         const uint8_t *src, const uint8_t *dst)
{
    uint32_t s = 0u;
    uint16_t c;

    s = sum_be(src, 4u, s);
    s = sum_be(dst, 4u, s);
    s += 0x0011u;                      /* 0 + protocol(17) */
    s += (uint16_t)len;
    s = sum_be(udp, len, s);
    c = fold_csum(s);
    return (c == 0u) ? 0xFFFFu : c;
}

int net_udp_send(const uint8_t dst_ip[4], uint16_t sport, uint16_t dport,
                 const void *payload, uint32_t len)
{
    uint8_t peer_mac[6];
    uint8_t my_mac[6];
    uint8_t my_ip[4];
    uint8_t *ip = g_udp_tx + 14;
    uint8_t *udp = ip + 20;
    uint32_t total;
    uint32_t i;

    if (dst_ip == (const uint8_t *)0 || len > 1472u) {
        return -1;
    }
    if (payload == (const void *)0 && len != 0u) {
        return -1;
    }
    if (net_arp_next_hop(dst_ip, peer_mac) != 0) {
        return -1;
    }
    net_get_ip(my_ip);
    e1000_mac(my_mac);

    for (i = 0u; i < 6u; ++i) {
        g_udp_tx[i] = peer_mac[i];
        g_udp_tx[6u + i] = my_mac[i];
    }
    put16(g_udp_tx + 12, 0x0800u);

    total = 20u + 8u + len;
    ip[0] = 0x45u;
    ip[1] = 0u;
    put16(ip + 2, (uint16_t)total);
    put16(ip + 4, (uint16_t)(g_udp_id++));
    put16(ip + 6, 0x4000u);            /* DF：不分片 */
    ip[8] = 64u;
    ip[9] = 17u;                       /* UDP */
    put16(ip + 10, 0u);
    for (i = 0u; i < 4u; ++i) {
        ip[12u + i] = my_ip[i];
        ip[16u + i] = dst_ip[i];
    }
    put16(ip + 10, fold_csum(sum_be(ip, 20u, 0u)));

    put16(udp + 0, sport);
    put16(udp + 2, dport);
    put16(udp + 4, (uint16_t)(8u + len));
    put16(udp + 6, 0u);
    for (i = 0u; i < len; ++i) {
        udp[8u + i] = ((const uint8_t *)payload)[i];
    }
    put16(udp + 6, udp_csum(udp, 8u + len, my_ip, dst_ip));
    return e1000_send(g_udp_tx, 14u + total);
}

int net_udp_recv(uint16_t local_port, uint8_t out_src[4], uint16_t *out_sport,
                 void *buf, uint32_t max, uint32_t timeout_ms)
{
    uint64_t deadline = pit_get_ticks() + ((uint64_t)(timeout_ms / 10u) + 1u);

    while (pit_get_ticks() <= deadline) {
        uint64_t left = deadline - pit_get_ticks();
        int n = e1000_recv(g_udp_rx, sizeof(g_udp_rx) - 1u,
                           (uint32_t)(left * 10u) + 1u);
        uint8_t *ip;
        uint8_t *udp;
        uint32_t ihl;
        uint32_t total;
        uint32_t ulen;
        uint32_t plen;
        uint32_t i;

        if (n < 42) {
            if (n < 0) {
                continue;
            }
            continue;
        }
        if (rd16be(g_udp_rx + 12) != 0x0800u) {
            continue;
        }
        ip = g_udp_rx + 14;
        if (ip[9] != 17u) {
            continue;
        }
        ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
        if (ihl < 20u || ihl > 60u) {
            continue;
        }
        total = rd16be(ip + 2);
        if (total < ihl + 8u) {
            continue;
        }
        udp = ip + ihl;
        if (rd16be(udp + 2) != local_port) {
            continue;
        }
        ulen = rd16be(udp + 4);
        if (ulen < 8u || ulen > total - ihl) {
            continue;
        }
        plen = ulen - 8u;
        if (plen > max) {
            plen = max;
        }
        if (buf != (void *)0) {
            for (i = 0u; i < plen; ++i) {
                ((uint8_t *)buf)[i] = udp[8u + i];
            }
        }
        if (out_src != (uint8_t *)0) {
            for (i = 0u; i < 4u; ++i) {
                out_src[i] = ip[12u + i];
            }
        }
        if (out_sport != (uint16_t *)0) {
            *out_sport = rd16be(udp + 0);
        }
        return (int)plen;
    }
    return -1;
}

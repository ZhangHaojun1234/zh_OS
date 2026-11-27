/* cmd_net.c - M40: `net` / `ping` 两条命令
 *
 * `net`   打印网卡状态（MAC、链路、收发计数）和本机 IP/掩码/网关，可改本机 IP；
 * `ping`  先 ARP 解析网关 MAC，再发 4 个 ICMP echo，打印每个回包和 RTT。
 */

#include <stdint.h>

#include "../drivers/e1000.h"
#include "shell.h"

static void put_hex(uint32_t v, uint32_t digits, enum sh_level lv)
{
    char b[12];
    uint32_t i;
    const char *hex = "0123456789abcdef";

    if (digits > 8u) {
        digits = 8u;
    }
    for (i = 0u; i < digits; ++i) {
        b[digits - 1u - i] = hex[v & 0xFu];
        v >>= 4u;
    }
    b[digits] = '\0';
    sh_print(lv, b);
}

static void put_mac(const uint8_t mac[6])
{
    for (uint32_t i = 0u; i < 6u; ++i) {
        put_hex((uint32_t)mac[i], 2u, SH_PLAIN);
        if (i != 5u) {
            sh_print(SH_PLAIN, ":");
        }
    }
}

static void put_ip(const uint8_t ip[4])
{
    for (uint32_t i = 0u; i < 4u; ++i) {
        sh_print_u32(SH_PLAIN, (uint32_t)ip[i]);
        if (i != 3u) {
            sh_print(SH_PLAIN, ".");
        }
    }
}

/* 解析 "a.b.c.d"，成功返回 0 */
static int parse_ip(const char *s, uint8_t out[4])
{
    uint32_t part = 0u;
    uint32_t n = 0u;
    int digits = 0;

    if (s == (const char *)0) {
        return -1;
    }
    for (;;) {
        char c = *s;

        if (c >= '0' && c <= '9') {
            part = part * 10u + (uint32_t)(c - '0');
            if (part > 255u) {
                return -1;
            }
            digits = 1;
        } else if (c == '.' || c == '\0') {
            if (digits == 0 || n >= 4u) {
                return -1;
            }
            out[n++] = (uint8_t)part;
            part = 0u;
            digits = 0;
            if (c == '\0') {
                break;
            }
        } else {
            return -1;
        }
        ++s;
    }
    return (n == 4u) ? 0 : -1;
}

int cmd_net(int argc, char **argv)
{
    uint8_t mac[6];
    uint8_t ip[4];
    uint8_t mask[4];
    uint8_t gw[4];

    if (argc >= 3 && argv[1][0] == 'i' && argv[1][1] == 'p') {
        if (parse_ip(argv[2], ip) != 0) {
            err("net: bad IPv4 address");
            return SHELL_CONTINUE;
        }
        net_set_ip(ip);
    } else if (argc >= 2 && argv[1][0] != '\0' &&
               !(argv[1][0] == 's' && argv[1][1] == 't')) {
        sh_print(SH_WARN, "usage: net | net ip a.b.c.d\n");
        return SHELL_CONTINUE;
    }

    if (!e1000_present()) {
        sh_print(SH_WARN, "net: no e1000 controller\n");
        return SHELL_CONTINUE;
    }

    e1000_mac(mac);
    net_get_ip(ip);
    net_get_mask(mask);
    net_get_gateway(gw);

    sh_print(SH_OK, "net: e1000 8086:");
    put_hex((uint32_t)e1000_dev_id(), 4u, SH_OK);
    sh_print(SH_PLAIN, ", link ");
    sh_print(e1000_link_up() ? SH_OK : SH_WARN, e1000_link_up() ? "up" : "down");
    sh_newline();

    sh_print(SH_PLAIN, "  mac ");
    put_mac(mac);
    sh_newline();

    sh_print(SH_PLAIN, "  ip ");
    put_ip(ip);
    sh_print(SH_PLAIN, "  mask ");
    put_ip(mask);
    sh_print(SH_PLAIN, "  gw ");
    put_ip(gw);
    sh_newline();

    sh_print(SH_PLAIN, "  status 0x");
    put_hex(e1000_status_raw(), 8u, SH_PLAIN);
    sh_newline();

    sh_print(SH_PLAIN, "  tx ");
    sh_print_u32(SH_PLAIN, e1000_tx_packets());
    sh_print(SH_PLAIN, "  rx ");
    sh_print_u32(SH_PLAIN, e1000_rx_packets());
    sh_newline();
    return SHELL_CONTINUE;
}

int cmd_ping(int argc, char **argv)
{
    uint8_t ip[4];
    uint8_t mac[6];
    uint32_t i;
    int rc;
    int32_t rtt;

    if (!e1000_present()) {
        sh_print(SH_WARN, "ping: no e1000 controller\n");
        return SHELL_CONTINUE;
    }

    if (argc >= 2) {
        if (parse_ip(argv[1], ip) != 0) {
            /* [ADD] M45：不是点分十进制就当成域名，先查 DNS */
            uint8_t resolved[4];
            if (net_dns_lookup(argv[1], resolved, 800u) != 0) {
                err("ping: bad IPv4 address (DNS lookup failed)");
                return SHELL_CONTINUE;
            }
            sh_print(SH_INFO, "  dns: ");
            sh_print(SH_INFO, argv[1]);
            sh_print(SH_PLAIN, " -> ");
            put_ip(resolved);
            sh_newline();
            for (i = 0u; i < 4u; ++i) {
                ip[i] = resolved[i];
            }
        }
    } else {
        net_get_gateway(ip);
    }

    sh_print(SH_PLAIN, "PING ");
    put_ip(ip);
    sh_print(SH_PLAIN, " via e1000\n");

    if (net_arp_next_hop(ip, mac) != 0) {
        sh_print(SH_WARN, "  arp: no reply (target unreachable)\n");
        return SHELL_CONTINUE;
    }
    sh_print(SH_INFO, "  arp reply: ");
    put_mac(mac);
    sh_newline();

    for (i = 0u; i < 4u; ++i) {
        rtt = -1;
        rc = net_ping(ip, (uint16_t)(i + 1u), 1000u, &rtt);
        if (rc == 0) {
            sh_print(SH_OK, "  reply from ");
            put_ip(ip);
            sh_print(SH_OK, " seq ");
            sh_print_u32(SH_OK, i + 1u);
            sh_print(SH_PLAIN, " rtt ");
            if (rtt <= 0) {
                sh_print(SH_PLAIN, "<10");
            } else {
                sh_print_u32(SH_PLAIN, (uint32_t)rtt);
            }
            sh_print(SH_PLAIN, " ms\n");
        } else {
            sh_print(SH_WARN, "  timeout seq ");
            sh_print_u32(SH_WARN, i + 1u);
            sh_newline();
        }
    }
    return SHELL_CONTINUE;
}

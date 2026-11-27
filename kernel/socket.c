/* socket.c - [N5.4a/N5.4b] 把内核的网络能力包成 ring3 能用的 socket 槽。
 *
 * 这一版的定位很明确：让 glibc 的 socket()/connect()/send()/recv()/close()
 * 在 zh_OS 上跑通真实 IPv4 通信（N5.4a 的 TCP，N5.4b 的 UDP+DNS），
 * 而不是一次做完 BSD socket 的全部语义。限制写在 socket.h 里：
 * TCP 同时只有一个连接，没有 bind/listen/accept（DGRAM 的 bind 只是记端口）。
 */

#include "socket.h"

/* drivers/http.h 里的通用 TCP 传输层（M50/M52 就为 TLS 和 RFB 抽出来的） */
#include "../drivers/http.h"
/* [N5.4b] 通用 UDP 收发 */
#include "../drivers/udp.h"
#include "../shell/shell.h"

static zh_sock_t g_socks[ZH_MAX_SOCKETS];
static int g_sock_debug = 0;

void socket_debug(int on)
{
    g_sock_debug = on;
}

int socket_debug_on(void)
{
    return g_sock_debug;
}

static void sockdbg(const char *tag, int a, int b)
{
    if (g_sock_debug == 0) {
        return;
    }
    sh_print(SH_PLAIN, "[sock] ");
    sh_print(SH_PLAIN, tag);
    sh_print(SH_PLAIN, " ");
    if (a >= 0) {
        sh_print_u32(SH_PLAIN, (uint32_t)a);
        sh_print(SH_PLAIN, " ");
    }
    if (b >= 0) {
        sh_print_u32(SH_PLAIN, (uint32_t)b);
    }
    sh_newline();
}

void socket_reset_all(void)
{
    int i;

    for (i = 0; i < ZH_MAX_SOCKETS; ++i) {
        g_socks[i].used = 0u;
        g_socks[i].state = ZH_SOCK_FREE;
        g_socks[i].type = 0u;
        g_socks[i].local_port = 0u;
        g_socks[i].peer_set = 0u;
        g_socks[i].rx_len = 0u;
        g_socks[i].rx_sport = 0u;
        g_socks[i].ip[0] = 0u;
        g_socks[i].ip[1] = 0u;
        g_socks[i].ip[2] = 0u;
        g_socks[i].ip[3] = 0u;
        g_socks[i].rx_src[0] = 0u;
        g_socks[i].rx_src[1] = 0u;
        g_socks[i].rx_src[2] = 0u;
        g_socks[i].rx_src[3] = 0u;
        g_socks[i].port = 0u;
    }
}

int socket_alloc(uint32_t type)
{
    int i;

    for (i = 0; i < ZH_MAX_SOCKETS; ++i) {
        if (g_socks[i].used == 0u) {
            g_socks[i].used = 1u;
            g_socks[i].state = ZH_SOCK_CREATED;
            g_socks[i].type = type;
            g_socks[i].local_port = 0u;
            g_socks[i].peer_set = 0u;
            g_socks[i].rx_len = 0u;
            g_socks[i].rx_sport = 0u;
            sockdbg("alloc type", (int)type, i);
            return i;
        }
    }
    return -1;
}

zh_sock_t *socket_at(int id)
{
    if (id < 0 || id >= ZH_MAX_SOCKETS || g_socks[id].used == 0u) {
        return (zh_sock_t *)0;
    }
    return &g_socks[id];
}

int socket_id_of(void *node)
{
    int i;

    if (node == (void *)0) {
        return -1;
    }
    for (i = 0; i < ZH_MAX_SOCKETS; ++i) {
        if ((void *)&g_socks[i] == node) {
            return i;
        }
    }
    return -1;
}

int socket_link_busy(void)
{
    int i;

    for (i = 0; i < ZH_MAX_SOCKETS; ++i) {
        if (g_socks[i].used != 0u && g_socks[i].type == ZH_SOCK_STREAM &&
            g_socks[i].state == ZH_SOCK_CONNECTED) {
            return 1;
        }
    }
    return 0;
}

static int append_octet(char *dst, int n, uint8_t v)
{
    if (v >= 100u) {
        dst[n++] = (char)('0' + (char)(v / 100u));
    }
    if (v >= 10u) {
        dst[n++] = (char)('0' + (char)((v / 10u) % 10u));
    }
    dst[n++] = (char)('0' + (char)(v % 10u));
    return n;
}

int socket_bind(int id, const uint8_t ip[4], uint16_t port)
{
    zh_sock_t *s = socket_at(id);

    (void)ip;                          /* 只有一个网卡，绑定地址没有意义 */
    if (s == (zh_sock_t *)0) {
        return -9;                     /* EBADF */
    }
    if (s->type != ZH_SOCK_DGRAM) {
        return -95;                    /* EOPNOTSUPP：STREAM 不支持 bind */
    }
    s->local_port = (port != 0u) ? port : (uint32_t)(40000 + id);
    sockdbg("dgram bind port", (int)s->local_port, -1);
    return 0;
}

static uint32_t dgram_local_port(zh_sock_t *s, int id)
{
    if (s->local_port == 0u) {
        s->local_port = (uint32_t)(40000 + id);
    }
    return s->local_port;
}

int socket_connect(int id, const uint8_t ip[4], uint16_t port)
{
    zh_sock_t *s = socket_at(id);
    char host[20];
    int n;

    if (s == (zh_sock_t *)0 || ip == (const uint8_t *)0) {
        return -9;                     /* EBADF */
    }
    if (s->type == ZH_SOCK_DGRAM) {
        /* UDP 的 connect 只是记住默认对端，不做 TCP 握手 */
        s->peer_set = 1u;
        s->ip[0] = ip[0];
        s->ip[1] = ip[1];
        s->ip[2] = ip[2];
        s->ip[3] = ip[3];
        s->port = port;
        (void)dgram_local_port(s, id);
        sockdbg("dgram connect port", (int)port, -1);
        return 0;
    }
    if (s->state == ZH_SOCK_CONNECTED) {
        return -106;                   /* EISCONN */
    }
    if (socket_link_busy()) {
        return -16;                    /* EBUSY：物理链路只有一条 */
    }

    n = append_octet(host, 0, ip[0]);
    host[n++] = '.';
    n = append_octet(host, n, ip[1]);
    host[n++] = '.';
    n = append_octet(host, n, ip[2]);
    host[n++] = '.';
    n = append_octet(host, n, ip[3]);
    host[n] = '\0';

    if (net_tcp_open(host, port, 1500u) != 0) {
        return -111;                   /* ECONNREFUSED / 超时 */
    }
    s->state = ZH_SOCK_CONNECTED;
    s->ip[0] = ip[0];
    s->ip[1] = ip[1];
    s->ip[2] = ip[2];
    s->ip[3] = ip[3];
    s->port = port;
    return 0;
}

int socket_send_dgram(int id, const uint8_t dst[4], uint16_t dport,
                      const uint8_t *buf, uint32_t len)
{
    zh_sock_t *s = socket_at(id);
    uint16_t sport;

    if (s == (zh_sock_t *)0) {
        return -9;
    }
    if (s->type != ZH_SOCK_DGRAM) {
        return -95;                    /* EOPNOTSUPP */
    }
    if (buf == (const uint8_t *)0 || len == 0u) {
        return -22;
    }
    if (dst == (const uint8_t *)0) {
        if (s->peer_set == 0u) {
            return -107;               /* ENOTCONN：没有默认目的，也没给地址 */
        }
        dst = s->ip;
        dport = s->port;
    } else if (dport == 0u) {
        return -22;
    }
    sport = (uint16_t)dgram_local_port(s, id);
    sockdbg("dgram send dport", (int)dport, (int)len);
    if (net_udp_send(dst, sport, dport, buf, len) != 0) {
        sockdbg("dgram send FAILED", -1, -1);
        return -5;                     /* EIO：链路/ARP 失败 */
    }
    return (int)len;
}

int socket_send(int id, const uint8_t *buf, uint32_t len)
{
    zh_sock_t *s = socket_at(id);

    if (s == (zh_sock_t *)0) {
        return -9;                     /* EBADF */
    }
    if (s->type == ZH_SOCK_DGRAM) {
        return socket_send_dgram(id, (const uint8_t *)0, 0u, buf, len);
    }
    if (s->state != ZH_SOCK_CONNECTED) {
        return -107;                   /* ENOTCONN */
    }
    if (buf == (const uint8_t *)0 || len == 0u) {
        return -22;                    /* EINVAL */
    }
    if (http_net_send(buf, len) != 0) {
        return -32;                    /* EPIPE */
    }
    return (int)len;
}

int socket_recv_dgram(int id, uint8_t *buf, uint32_t max, uint32_t timeout_ms,
                      uint8_t out_src[4], uint16_t *out_sport)
{
    zh_sock_t *s = socket_at(id);
    uint32_t plen;
    uint32_t i;
    int n;

    if (s == (zh_sock_t *)0) {
        return -9;
    }
    if (s->type != ZH_SOCK_DGRAM) {
        return -95;
    }
    if (buf == (uint8_t *)0 || max == 0u) {
        return -22;
    }
    if (s->rx_len == 0u) {
        n = net_udp_recv((uint16_t)dgram_local_port(s, id), s->rx_src, &s->rx_sport,
                         s->rx, ZH_DGRAM_BUF, timeout_ms);
        if (n <= 0) {
            sockdbg("dgram recv timeout", (int)timeout_ms, -1);
            return -11;                /* EAGAIN */
        }
        sockdbg("dgram recv bytes", n, (int)s->rx_sport);
        s->rx_len = (uint32_t)n;
    }
    plen = (s->rx_len > max) ? max : s->rx_len;
    for (i = 0u; i < plen; ++i) {
        buf[i] = s->rx[i];
    }
    if (out_src != (uint8_t *)0) {
        for (i = 0u; i < 4u; ++i) {
            out_src[i] = s->rx_src[i];
        }
    }
    if (out_sport != (uint16_t *)0) {
        *out_sport = (uint16_t)s->rx_sport;
    }
    s->rx_len = 0u;
    return (int)plen;
}

int socket_recv(int id, uint8_t *buf, uint32_t max, uint32_t timeout_ms)
{
    zh_sock_t *s = socket_at(id);
    int n;

    if (s == (zh_sock_t *)0) {
        return -9;
    }
    if (s->type == ZH_SOCK_DGRAM) {
        return socket_recv_dgram(id, buf, max, timeout_ms, (uint8_t *)0, (uint16_t *)0);
    }
    if (s->state != ZH_SOCK_CONNECTED) {
        return -107;
    }
    if (buf == (uint8_t *)0 || max == 0u) {
        return -22;
    }
    n = http_net_recv(buf, max, timeout_ms);
    if (n < 0) {
        return -11;                    /* EAGAIN */
    }
    return n;
}

int socket_ready(int id)
{
    zh_sock_t *s = socket_at(id);
    int n;

    if (s == (zh_sock_t *)0) {
        return 0;
    }
    if (s->type == ZH_SOCK_DGRAM) {
        if (s->rx_len != 0u) {
            return 1;
        }
        n = net_udp_recv((uint16_t)dgram_local_port(s, id), s->rx_src, &s->rx_sport,
                         s->rx, ZH_DGRAM_BUF, 20u);
        if (n <= 0) {
            return 0;
        }
        s->rx_len = (uint32_t)n;
        return 1;
    }
    /* TCP：真的去读一块回来会破坏“先 poll 再 recv”的语义，
     * 这一版直接告诉调用方可读，让 recv 自己去等。 */
    return (s->state == ZH_SOCK_CONNECTED) ? 1 : 0;
}

int socket_shutdown(int id)
{
    zh_sock_t *s = socket_at(id);

    if (s == (zh_sock_t *)0) {
        return -9;
    }
    if (s->type == ZH_SOCK_STREAM && s->state == ZH_SOCK_CONNECTED) {
        net_tcp_close();
    }
    s->state = ZH_SOCK_CREATED;
    return 0;
}

void socket_close(int id)
{
    zh_sock_t *s = socket_at(id);

    if (s == (zh_sock_t *)0) {
        return;
    }
    if (s->type == ZH_SOCK_STREAM && s->state == ZH_SOCK_CONNECTED) {
        net_tcp_close();
    }
    s->state = ZH_SOCK_FREE;
    s->used = 0u;
    s->type = 0u;
    s->rx_len = 0u;
    s->local_port = 0u;
    s->peer_set = 0u;
}

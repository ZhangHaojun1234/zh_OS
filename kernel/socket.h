/* socket.h - [N5.4a/N5.4b] ring3 的 BSD socket 面。
 *
 * N5.4a：TCP 客户端（SOCK_STREAM），复用 drivers/http.c 的同步 TCP。
 * N5.4b：UDP（SOCK_DGRAM），走 drivers/udp.c 的通用 UDP 收发，
 *        目的是让 glibc 的 DNS 解析器（socket+bind+sendto/recvfrom+poll）能跑。
 *
 * 仍然只有一条物理链路（e1000 单队列），所以 TCP 同时只允许一个已连接 socket；
 * UDP 不占链路，可以多个并存（每个槽一个本地端口）。
 */

#ifndef ZH_OS_SOCKET_H
#define ZH_OS_SOCKET_H

#include <stdint.h>

#define ZH_MAX_SOCKETS 8

#define ZH_SOCK_STREAM 1u
#define ZH_SOCK_DGRAM  2u

/* socket 状态 */
#define ZH_SOCK_FREE      0u
#define ZH_SOCK_CREATED   1u
#define ZH_SOCK_CONNECTED 2u

#define ZH_DGRAM_BUF 1024u

typedef struct {
    uint32_t used;
    uint32_t state;
    uint32_t type;          /* ZH_SOCK_STREAM / ZH_SOCK_DGRAM */
    uint32_t local_port;    /* DGRAM 的本地端口，0 = 还没 bind */
    uint32_t peer_set;      /* DGRAM 的默认目的地址是否设置过 */
    uint32_t rx_len;        /* DGRAM 已缓存的一个报文长度，0 = 空 */
    uint16_t rx_sport;      /* 缓存报文的源端口 */
    uint8_t  ip[4];         /* STREAM：对端；DGRAM：默认目的 */
    uint8_t  rx_src[4];     /* 缓存报文的源 IP */
    uint16_t port;          /* STREAM：对端端口；DGRAM：默认目的端口 */
    uint8_t  rx[ZH_DGRAM_BUF];
} zh_sock_t;

/* 进程创建/复位时清空所有 socket 槽（不碰硬件链路）。 */
void socket_reset_all(void);

/* 分配一个未连接的 socket 槽，type 为 ZH_SOCK_STREAM/ZH_SOCK_DGRAM；表满 -1。 */
int socket_alloc(uint32_t type);

/* 下标是否有效且在用。 */
zh_sock_t *socket_at(int id);

/* 由槽指针反推下标（syscall 层把 &g_socks[i] 当 fd 的 node 存）；不认识返回 -1。 */
int socket_id_of(void *node);

/* DGRAM：绑定本地端口。port == 0 时自动分配（40000 + 槽号）。 */
int socket_bind(int id, const uint8_t ip[4], uint16_t port);

/* STREAM：用 e1000 建一条 IPv4 TCP 连接。成功 0；已连接 -EISCONN(106)；
 * 别的 socket 占着唯一链路 -EBUSY(16)；失败 -ECONNREFUSED(111)。
 * DGRAM：只记默认目的地址，不产生任何网络动作。 */
int socket_connect(int id, const uint8_t ip[4], uint16_t port);

/* STREAM：往已连接的对端发。DGRAM：往默认目的发（dst 为 0 时用默认目的）。 */
int socket_send(int id, const uint8_t *buf, uint32_t len);
int socket_send_dgram(int id, const uint8_t dst[4], uint16_t dport,
                      const uint8_t *buf, uint32_t len);

/* 阻塞式收，最多 max 字节。STREAM 超时返回 -EAGAIN(11)。
 * DGRAM 会顺带回填源地址/端口。 */
int socket_recv(int id, uint8_t *buf, uint32_t max, uint32_t timeout_ms);
int socket_recv_dgram(int id, uint8_t *buf, uint32_t max, uint32_t timeout_ms,
                      uint8_t out_src[4], uint16_t *out_sport);

/* poll 用：这个 socket 现在有没有数据可读（1 = 有）。会顺手把 DGRAM 的
 * 报文搬进槽内缓冲，这样紧跟着的 recv 不会再丢。 */
int socket_ready(int id);

/* 主动断链但保留槽（还能重新 connect）。 */
int socket_shutdown(int id);

/* 断链并释放槽。 */
void socket_close(int id);

/* 当前是否有已连接的 STREAM socket（单链路约束用）。 */
int socket_link_busy(void);

/* [N5.4b] socket 层的调试打印开关（`elf dnstest` 会打开）。 */
void socket_debug(int on);
int socket_debug_on(void);

#endif /* ZH_OS_SOCKET_H */

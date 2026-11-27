/* udp.h - [N5.4b] 通用 UDP 报文收发（无连接、单队列）。
 *
 * N5.4a 只把 TCP 包成了 socket；N5.4b 让 glibc 的 DNS 解析器能工作，
 * 它需要“任意源端口发一个 UDP 到 53，再把回包读回来”。这两个函数就是那层。
 */

#ifndef ZH_OS_UDP_H
#define ZH_OS_UDP_H

#include <stdint.h>

/* 发一个 UDP 报文到 dst_ip:dport，源端口 sport。成功 0，失败 -1。
 * 会自己做 ARP next-hop（同网段直连，跨网段走网关）。 */
int net_udp_send(const uint8_t dst_ip[4], uint16_t sport, uint16_t dport,
                 const void *payload, uint32_t len);

/* 等一个目的端口是 local_port 的 UDP 报文，最多 timeout_ms。
 * 成功返回 payload 字节数，并回填源 IP/端口；超时返回 -1。
 * 注意：报文头会在这里剥掉，调用方拿到的是纯 payload。 */
int net_udp_recv(uint16_t local_port, uint8_t out_src[4], uint16_t *out_sport,
                 void *buf, uint32_t max, uint32_t timeout_ms);

#endif /* ZH_OS_UDP_H */

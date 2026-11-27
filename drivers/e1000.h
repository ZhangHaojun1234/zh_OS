/* e1000.h - M40: Intel 82540EM（QEMU 的 `-device e1000`）驱动 + 最小 ARP/ICMP
 *
 * 只做"能 ping 通网关"这一件事：轮询式收发，不开中断，不收任何协议栈的活。
 * 默认网络参数按 QEMU user-mode（slirp）：guest 10.0.2.15/24，网关 10.0.2.2。
 */

#ifndef ZH_OS_E1000_H
#define ZH_OS_E1000_H

#include <stdint.h>

int  e1000_init(void);                 /* 成功返回 0 */
int  e1000_present(void);
void e1000_mac(uint8_t mac[6]);        /* 6 字节 MAC */
int  e1000_link_up(void);              /* STATUS.LU */
uint32_t e1000_tx_packets(void);
uint32_t e1000_rx_packets(void);
uint16_t e1000_dev_id(void);           /* PCI device id，用于确认型号 */
uint32_t e1000_status_raw(void);       /* STATUS 寄存器原值，排查链路用 */

/* 发一帧（不含 CRC，硬件补）。成功返回 0。 */
int e1000_send(const void *frame, uint32_t len);
uint32_t e1000_tx_wait_ms(void);   /* [ADD] M48d */
uint32_t e1000_tx_calls(void);
/* 收一帧：最多等 timeout_ms（按 100Hz 的 tick 算）。收到返回长度，超时返回 -1。 */
int e1000_recv(void *buf, uint32_t max_len, uint32_t timeout_ms);

/* --- 网络配置（本机） --- */
void net_get_ip(uint8_t out[4]);
void net_get_mask(uint8_t out[4]);
void net_get_gateway(uint8_t out[4]);
int  net_set_ip(const uint8_t ip[4]);  /* 只改本机 IP，mask/gw 保持默认 */

/* --- 最小协议 --- */
/* ARP 请求：解析 ip 对应的 MAC。成功返回 0 并把 MAC 写进 out。 */
int net_arp_resolve(const uint8_t ip[4], uint8_t out_mac[6], uint32_t timeout_ms);
/* ICMP echo：成功（收到 type 0 回包）返回 0，*rtt_ms 写往返毫秒（<=0 表示不足 1ms）。 */
int net_ping(const uint8_t ip[4], uint16_t seq, uint32_t timeout_ms, int32_t *rtt_ms);
/* [ADD] M45：域名 -> IPv4（UDP 查 A 记录，先 10.0.2.3 再 8.8.8.8）。成功返回 0。 */
int net_dns_lookup(const char *name, uint8_t out_ip[4], uint32_t timeout_ms);
/* [ADD] M45：解析目标的下一跳 MAC（外网地址会先 ARP 网关）。成功返回 0。 */
int net_arp_next_hop(const uint8_t ip[4], uint8_t out_mac[6]);

#endif /* ZH_OS_E1000_H */

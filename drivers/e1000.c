/* e1000.c - M40: 82540EM（QEMU e1000）轮询收发 + ARP/ICMP
 *
 * 设计取舍：
 *  - 不用中断，全靠轮询。教学内核里中断线一多，调试成本指数上升；
 *    ping 这种"发一帧、等一小会儿"的用法，轮询足够。
 *  - 不写 DHCP。QEMU user-mode 的地址空间是固定约定（10.0.2.15/24，网关 10.0.2.2），
 *    直接写死，`net ip` 可以覆盖。真机上换成 DHCP 是下一步的事。
 *  - 内核是低 1GB 恒等映射，静态数组的虚拟地址就是物理地址，描述符里直接填。
 */

#include "e1000.h"

#include <stdint.h>

#include "pci.h"
#include "paging.h"
#include "pit.h"

/* ---- 寄存器偏移（82540EM 数据手册） ---- */
#define E1000_CTRL      0x0000u
#define E1000_STATUS    0x0008u
#define E1000_EECD      0x0010u
#define E1000_EERD      0x0014u
#define E1000_ICR       0x00C0u
#define E1000_IMC       0x00D8u

#define E1000_RCTL      0x0100u
#define E1000_TCTL      0x0400u

#define E1000_RDBAL     0x2800u
#define E1000_RDBAH     0x2804u
#define E1000_RDLEN     0x2808u
#define E1000_RDH       0x2810u
#define E1000_RDT       0x2818u

#define E1000_TDBAL     0x3800u
#define E1000_TDBAH     0x3804u
#define E1000_TDLEN     0x3808u
#define E1000_TDH       0x3810u
#define E1000_TDT       0x3818u

#define E1000_RAL       0x5400u
#define E1000_RAH       0x5404u

/* CTRL 位 */
#define CTRL_RST        (1u << 26)
#define CTRL_SLU        (1u << 6)     /* Set Link Up */

/* RCTL 位 */
#define RCTL_EN         (1u << 1)
#define RCTL_BAM        (1u << 15)    /* Broadcast Accept Mode */
#define RCTL_BSIZE_2048 (0u << 16)    /* 接收缓冲 2048，00 = 2048 */
#define RCTL_SECRC      (1u << 26)    /* 硬件剥掉 CRC */
#define RCTL_UPE        (1u << 3)
#define RCTL_MPE        (1u << 4)

/* TCTL 位 */
#define TCTL_EN         (1u << 1)
#define TCTL_PSP        (1u << 3)
#define TCTL_CT_SHIFT   4u
#define TCTL_COLD_SHIFT 12u

/* 描述符 */
#define TX_DESC_CMD_EOP  (1u << 0)
#define TX_DESC_CMD_IFCS (1u << 1)
#define TX_DESC_CMD_RS   (1u << 3)
#define DESC_STATUS_DD   (1u << 0)

#define RING_SIZE 8u
#define BUF_SIZE  2048u

typedef struct {
    uint64_t addr;
    uint16_t length;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
} __attribute__((packed)) tx_desc_t;

typedef struct {
    uint64_t addr;
    uint16_t length;
    uint16_t csum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} __attribute__((packed)) rx_desc_t;

static uint8_t  g_present;
static volatile uint8_t *g_reg;
static uint8_t  g_mac[6];
static uint16_t g_devid;
static tx_desc_t g_tx_ring[RING_SIZE] __attribute__((aligned(16)));
static rx_desc_t g_rx_ring[RING_SIZE] __attribute__((aligned(16)));
static uint8_t  g_tx_buf[BUF_SIZE] __attribute__((aligned(16)));
static uint8_t  g_rx_buf[RING_SIZE][BUF_SIZE] __attribute__((aligned(16)));
static uint32_t g_tx_head;             /* 下一次要写的描述符 */
static uint32_t g_tx_packets;
static uint32_t g_tx_wait_ticks;   /* [ADD] M48d：TX 完成轮询累计 tick */
static uint32_t g_tx_wait_calls;
static uint32_t g_rx_packets;

/* 本机网络参数（QEMU user-mode 默认） */
static uint8_t g_ip[4]   = { 10u, 0u, 2u, 15u };
static uint8_t g_mask[4] = { 255u, 255u, 255u, 0u };
static uint8_t g_gw[4]   = { 10u, 0u, 2u, 2u };

static inline uint32_t reg_read(uint32_t off)
{
    return *(volatile uint32_t *)(g_reg + off);
}

static inline void reg_write(uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(g_reg + off) = val;
}

static uint64_t phys_of(const void *p)
{
    /* 内核在低 1GB 恒等映射里，VA == PA */
    return (uint64_t)(uintptr_t)p;
}

/* EEPROM 读字：EERD bit0=start, bit1=done, bit8..15=addr, bit16..31=data */
static uint16_t eeprom_read(uint8_t addr)
{
    uint32_t v;
    uint32_t guard;

    reg_write(E1000_EERD, ((uint32_t)addr << 8u) | 0x1u);
    for (guard = 0u; guard < 100000u; ++guard) {
        v = reg_read(E1000_EERD);
        if ((v & 0x2u) != 0u) {
            return (uint16_t)(v >> 16u);
        }
    }
    return 0u;
}

static void read_mac(void)
{
    uint32_t ral = reg_read(E1000_RAL);
    uint32_t rah = reg_read(E1000_RAH);
    int i;
    uint16_t w;

    if ((ral != 0u) || ((rah & 0xFFFFu) != 0u)) {
        g_mac[0] = (uint8_t)(ral & 0xFFu);
        g_mac[1] = (uint8_t)((ral >> 8u) & 0xFFu);
        g_mac[2] = (uint8_t)((ral >> 16u) & 0xFFu);
        g_mac[3] = (uint8_t)((ral >> 24u) & 0xFFu);
        g_mac[4] = (uint8_t)(rah & 0xFFu);
        g_mac[5] = (uint8_t)((rah >> 8u) & 0xFFu);
        return;
    }
    /* RAL/RAH 空的话从 EEPROM 读前三个字（QEMU 把 MAC 放在 0/1/2） */
    for (i = 0; i < 3; ++i) {
        w = eeprom_read((uint8_t)i);
        g_mac[i * 2] = (uint8_t)(w & 0xFFu);
        g_mac[i * 2 + 1] = (uint8_t)((w >> 8u) & 0xFFu);
    }
}

int e1000_init(void)
{
    pci_dev_t dev;
    uint64_t bar;
    uint32_t i;
    uint32_t guard;
    uint32_t status;

    g_present = 0;
    g_reg = (volatile uint8_t *)0;
    g_tx_head = 0u;
    g_tx_packets = 0u;
    g_rx_packets = 0u;

    if (!pci_find_class(2u, 0u, &dev)) {   /* class 0x02/0x00 = Ethernet */
        return -1;
    }
    /* 只认 Intel 的以太网卡：QEMU `-device e1000` 报 82540EM(0x100E)，
     * e1000e 报 0x10D3，两者的寄存器布局在本驱动用到的部分一致。 */
    if (dev.vendor != 0x8086u) {
        return -1;
    }
    g_devid = dev.device;

    bar = pci_bar_mmio64(&dev, 0u);
    if (bar == 0ull) {
        return -1;
    }
    if (paging_map_2mb_range(bar & ~0xFFFull, 0x200000u) == 0) {
        return -1;
    }
    g_reg = (volatile uint8_t *)(uintptr_t)bar;
    pci_enable_mem_busmaster(&dev);

    /* 1) 复位，等 RST 位自己清掉 */
    reg_write(E1000_CTRL, reg_read(E1000_CTRL) | CTRL_RST);
    for (guard = 0u; guard < 100000u; ++guard) {
        if ((reg_read(E1000_CTRL) & CTRL_RST) == 0u) {
            break;
        }
    }
    if ((reg_read(E1000_CTRL) & CTRL_RST) != 0u) {
        return -1;
    }

    /* 2) 关中断（轮询） */
    reg_write(E1000_IMC, 0xFFFFFFFFu);
    (void)reg_read(E1000_ICR);

    /* 3) 收发包引擎先关掉再配置 */
    reg_write(E1000_RCTL, 0u);
    reg_write(E1000_TCTL, 0u);

    read_mac();

    /* 4) 接收环 */
    for (i = 0u; i < RING_SIZE; ++i) {
        g_rx_ring[i].addr = phys_of(g_rx_buf[i]);
        g_rx_ring[i].length = 0u;
        g_rx_ring[i].status = 0u;
        g_rx_ring[i].errors = 0u;
    }
    reg_write(E1000_RDBAL, (uint32_t)(phys_of(g_rx_ring) & 0xFFFFFFFFull));
    reg_write(E1000_RDBAH, 0u);
    reg_write(E1000_RDLEN, RING_SIZE * (uint32_t)sizeof(rx_desc_t));
    reg_write(E1000_RDH, 0u);
    reg_write(E1000_RDT, RING_SIZE - 1u);   /* 最后一个留给硬件写 */

    /* 5) 发送环 */
    for (i = 0u; i < RING_SIZE; ++i) {
        g_tx_ring[i].addr = phys_of(g_tx_buf);
        g_tx_ring[i].length = 0u;
        g_tx_ring[i].status = DESC_STATUS_DD;  /* 初始视为"空闲" */
        g_tx_ring[i].cmd = 0u;
    }
    reg_write(E1000_TDBAL, (uint32_t)(phys_of(g_tx_ring) & 0xFFFFFFFFull));
    reg_write(E1000_TDBAH, 0u);
    reg_write(E1000_TDLEN, RING_SIZE * (uint32_t)sizeof(tx_desc_t));
    reg_write(E1000_TDH, 0u);
    reg_write(E1000_TDT, 0u);

    /* 6) 打开：广播接收 + 2048 缓冲 + 硬件剥 CRC；发送：PSP + CT/COLD */
    reg_write(E1000_RCTL, RCTL_EN | RCTL_BAM | RCTL_BSIZE_2048 | RCTL_SECRC |
                          RCTL_UPE | RCTL_MPE);
    reg_write(E1000_TCTL, TCTL_EN | TCTL_PSP |
                          ((uint32_t)0x10u << TCTL_CT_SHIFT) |
                          ((uint32_t)0x40u << TCTL_COLD_SHIFT));

    /* 7) 让链路起来（QEMU 上一写 SLU 就有 link） */
    reg_write(E1000_CTRL, reg_read(E1000_CTRL) | CTRL_SLU);
    status = reg_read(E1000_STATUS);
    (void)status;

    g_present = 1;
    return 0;
}

int e1000_present(void)      { return g_present; }
/* STATUS.LU 是 bit1（0x2），不是 bit2；bit0 是 FD（全双工） */
int e1000_link_up(void)      { return (g_present && ((reg_read(E1000_STATUS) & 0x2u) != 0u)) ? 1 : 0; }
uint32_t e1000_tx_packets(void) { return g_tx_packets; }
uint32_t e1000_rx_packets(void) { return g_rx_packets; }

uint16_t e1000_dev_id(void) { return g_devid; }
uint32_t e1000_status_raw(void) { return g_present ? reg_read(E1000_STATUS) : 0u; }

void e1000_mac(uint8_t mac[6])
{
    for (uint32_t i = 0u; i < 6u; ++i) {
        mac[i] = g_mac[i];
    }
}

int e1000_send(const void *frame, uint32_t len)
{
    uint32_t idx;
    uint32_t guard;
    tx_desc_t *d;

    if (!g_present || frame == (const void *)0 || len == 0u || len > BUF_SIZE) {
        return -1;
    }
    for (uint32_t i = 0u; i < len; ++i) {
        g_tx_buf[i] = ((const uint8_t *)frame)[i];
    }

    idx = g_tx_head;
    d = &g_tx_ring[idx];
    /* 等这条描述符空闲（上一轮已经被硬件发走） */
    for (guard = 0u; guard < 200000u; ++guard) {
        if ((d->status & DESC_STATUS_DD) != 0u) {
            break;
        }
    }
    if ((d->status & DESC_STATUS_DD) == 0u) {
        return -1;
    }

    uint32_t tx_start = pit_get_ticks();   /* [ADD] M48d */
    d->addr = phys_of(g_tx_buf);
    d->length = (uint16_t)len;
    d->cso = 0u;
    d->cmd = TX_DESC_CMD_EOP | TX_DESC_CMD_IFCS | TX_DESC_CMD_RS;
    d->status = 0u;
    d->css = 0u;
    d->special = 0u;

    g_tx_head = (idx + 1u) % RING_SIZE;
    reg_write(E1000_TDT, g_tx_head);     /* 门铃：告诉硬件有新包 */

    for (guard = 0u; guard < 200000u; ++guard) {
        if ((d->status & DESC_STATUS_DD) != 0u) {
            ++g_tx_packets;
            /* [ADD] M48d */
            g_tx_wait_ticks += pit_get_ticks() - tx_start;
            ++g_tx_wait_calls;
            return 0;
        }
    }
    g_tx_wait_ticks += pit_get_ticks() - tx_start;
    ++g_tx_wait_calls;
    return -1;
}

int e1000_recv(void *buf, uint32_t max_len, uint32_t timeout_ms)
{
    uint32_t tail;
    uint64_t start;
    uint64_t deadline;
    rx_desc_t *d;
    uint32_t n;
    uint8_t *out = (uint8_t *)buf;

    if (!g_present || buf == (void *)0) {
        return -1;
    }
    start = pit_get_ticks();
    deadline = start + (uint64_t)((timeout_ms / 10u) + 1u);

    while (pit_get_ticks() <= deadline) {
        tail = reg_read(E1000_RDT);
        d = &g_rx_ring[(tail + 1u) % RING_SIZE];
        if ((d->status & DESC_STATUS_DD) != 0u) {
            if ((d->errors != 0u) || (d->length == 0u)) {
                d->status = 0u;
                d->length = 0u;
                reg_write(E1000_RDT, (tail + 1u) % RING_SIZE);
                continue;
            }
            n = d->length;
            if (n > max_len) {
                n = max_len;
            }
            for (uint32_t i = 0u; i < n; ++i) {
                out[i] = g_rx_buf[(tail + 1u) % RING_SIZE][i];
            }
            d->status = 0u;
            d->length = 0u;
            reg_write(E1000_RDT, (tail + 1u) % RING_SIZE);
            ++g_rx_packets;
            return (int)n;
        }
    }
    return -1;
}

uint32_t e1000_tx_wait_ms(void)   { return g_tx_wait_ticks * 10u; }
uint32_t e1000_tx_calls(void)     { return g_tx_wait_calls; }

/* ---- 网络配置 ---- */
void net_get_ip(uint8_t out[4])   { for (uint32_t i = 0u; i < 4u; ++i) { out[i] = g_ip[i]; } }
void net_get_mask(uint8_t out[4]) { for (uint32_t i = 0u; i < 4u; ++i) { out[i] = g_mask[i]; } }
void net_get_gateway(uint8_t out[4]) { for (uint32_t i = 0u; i < 4u; ++i) { out[i] = g_gw[i]; } }

int net_set_ip(const uint8_t ip[4])
{
    if (ip == (const uint8_t *)0) {
        return -1;
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        g_ip[i] = ip[i];
    }
    return 0;
}

/* ---- 协议辅助 ---- */
/* 返回可以直接写进小端 16 位字段的校验和（即已按网络序摆好字节） */
static uint16_t csum16_be(const uint8_t *p, uint32_t n, uint32_t sum);

static uint16_t csum16(const uint8_t *p, uint32_t n, uint32_t sum)
{
    uint32_t i;

    for (i = 0u; i + 1u < n; i += 2u) {
        sum += ((uint32_t)p[i] << 8u) | (uint32_t)p[i + 1u];
    }
    if ((n & 1u) != 0u) {
        sum += ((uint32_t)p[n - 1u] << 8u);
    }
    while ((sum >> 16u) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16u);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t csum16_be(const uint8_t *p, uint32_t n, uint32_t sum)
{
    uint16_t v = csum16(p, n, sum);
    return (uint16_t)((v >> 8u) | (v << 8u));   /* 网络序 -> 小端字段 */
}

#define ETH_ARP  0x0806u
#define ETH_IPV4 0x0800u

typedef struct {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;
} __attribute__((packed)) eth_hdr_t;

typedef struct {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t op;
} __attribute__((packed)) arp_hdr_t;

typedef struct {
    uint8_t  vihl;
    uint8_t  tos;
    uint16_t total;
    uint16_t id;
    uint16_t frag;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t csum;
    uint8_t  src[4];
    uint8_t  dst[4];
} __attribute__((packed)) ip_hdr_t;

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t csum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed)) icmp_hdr_t;

#define ICMP_ECHO_REQ 8u
#define ICMP_ECHO_REP 0u

static uint32_t be32(uint32_t v)
{
    return ((v & 0xFFu) << 24u) | ((v & 0xFF00u) << 8u) |
           ((v >> 8u) & 0xFF00u) | ((v >> 24u) & 0xFFu);
}

int net_arp_resolve(const uint8_t ip[4], uint8_t out_mac[6], uint32_t timeout_ms)
{
    uint8_t frame[64];
    eth_hdr_t *eth = (eth_hdr_t *)(void *)frame;
    arp_hdr_t *arp = (arp_hdr_t *)(void *)(frame + sizeof(eth_hdr_t));
    uint8_t *a = (uint8_t *)(void *)(frame + sizeof(eth_hdr_t) + sizeof(arp_hdr_t));
    uint64_t deadline;
    int n;
    uint32_t i;

    if (!g_present) {
        return -1;
    }
    for (i = 0u; i < 6u; ++i) {
        eth->dst[i] = 0xFFu;             /* 广播 */
        eth->src[i] = g_mac[i];
    }
    eth->type = 0x0608u;                 /* 0x0806，小端 */
    arp->htype = 0x0100u;                /* 1 */
    arp->ptype = 0x0008u;                /* 0x0800 */
    arp->hlen = 6u;
    arp->plen = 4u;
    arp->op = 0x0100u;                   /* 1 = request */

    /* ARP 载荷：sender MAC(6) sender IP(4) target MAC(6) target IP(4) */
    for (i = 0u; i < 6u; ++i) {
        a[i] = g_mac[i];
        a[10u + i] = 0u;                 /* target MAC 未知填 0 */
    }
    for (i = 0u; i < 4u; ++i) {
        a[6u + i] = g_ip[i];
        a[16u + i] = ip[i];
    }

    if (e1000_send(frame, sizeof(eth_hdr_t) + sizeof(arp_hdr_t) + 20u) != 0) {
        return -1;
    }

    deadline = pit_get_ticks() + (uint64_t)((timeout_ms / 10u) + 1u);
    while (pit_get_ticks() <= deadline) {
        n = e1000_recv(frame, sizeof(frame) - 1u, 20u);
        if (n < (int)(sizeof(eth_hdr_t) + sizeof(arp_hdr_t) + 20u)) {
            continue;
        }
        if (eth->type != 0x0608u) {      /* 只认 0x0806 */
            continue;
        }
        if (arp->op != 0x0200u) {        /* 只认 reply */
            continue;
        }
        /* target IP 必须是我们自己的地址，否则是别人的 ARP */
        for (i = 0u; i < 4u; ++i) {
            if (a[16u + i] != g_ip[i]) {
                break;
            }
        }
        if (i != 4u) {
            continue;
        }
        for (i = 0u; i < 6u; ++i) {
            out_mac[i] = a[i];           /* reply 的 sender MAC */
        }
        return 0;
    }
    return -1;
}

/* [ADD] M45：解析"下一跳"的 MAC。目标不在本网段就先 ARP 网关，
 * 以太帧照样发给网关，IP 头里的目的地址还是最终目标。 */
static int arp_next_hop(const uint8_t ip[4], uint8_t out_mac[6])
{
    uint8_t hop[4];
    int remote = 0;
    uint32_t i;

    for (i = 0u; i < 4u; ++i) {
        if ((ip[i] & g_mask[i]) != (g_ip[i] & g_mask[i])) {
            remote = 1;
            break;
        }
    }
    for (i = 0u; i < 4u; ++i) {
        hop[i] = remote ? g_gw[i] : ip[i];
    }
    return net_arp_resolve(hop, out_mac, 500u);
}

/* 公开版：给 shell 的 ping 打印 arp reply 用 */
int net_arp_next_hop(const uint8_t ip[4], uint8_t out_mac[6])
{
    return arp_next_hop(ip, out_mac);
}

int net_ping(const uint8_t ip[4], uint16_t seq, uint32_t timeout_ms, int32_t *rtt_ms)
{
    uint8_t mac[6];
    uint8_t frame[128];
    eth_hdr_t *eth = (eth_hdr_t *)(void *)frame;
    ip_hdr_t *iph = (ip_hdr_t *)(void *)(frame + sizeof(eth_hdr_t));
    icmp_hdr_t *ic = (icmp_hdr_t *)(void *)(frame + sizeof(eth_hdr_t) + sizeof(ip_hdr_t));
    uint32_t total;
    uint32_t i;
    uint64_t t0;
    uint64_t deadline;
    int n;

    if (!g_present) {
        return -1;
    }
    if (arp_next_hop(ip, mac) != 0) {
        return -2;                       /* ARP 失败：网关不在 */
    }

    for (i = 0u; i < 6u; ++i) {
        eth->dst[i] = mac[i];
        eth->src[i] = g_mac[i];
    }
    eth->type = 0x0008u;                 /* 0x0800 小端 */

    for (i = 0u; i < sizeof(ip_hdr_t); ++i) {
        ((uint8_t *)(void *)iph)[i] = 0u;
    }
    iph->vihl = 0x45u;
    iph->tos = 0u;
    iph->total = 0u;                     /* 回头填 */
    iph->id = 0x0100u;
    iph->frag = 0u;
    iph->ttl = 64u;
    iph->proto = 1u;                     /* ICMP */
    iph->csum = 0u;
    for (i = 0u; i < 4u; ++i) {
        iph->src[i] = g_ip[i];
        iph->dst[i] = ip[i];
    }

    ic->type = ICMP_ECHO_REQ;
    ic->code = 0u;
    ic->csum = 0u;
    ic->id = 0x2200u;                    /* 任意，用于配对 */
    ic->seq = (uint16_t)((seq << 8u) | (seq >> 8u));
    /* 数据区 32 字节，填点东西好算长度 */
    for (i = 0u; i < 32u; ++i) {
        ((uint8_t *)(void *)(ic + 1))[i] = (uint8_t)('a' + (i % 26u));
    }
    total = (uint32_t)sizeof(ip_hdr_t) + (uint32_t)sizeof(icmp_hdr_t) + 32u;

    iph->total = (uint16_t)((total << 8u) | (total >> 8u));   /* 小端 */
    iph->csum = csum16_be((const uint8_t *)(const void *)iph, sizeof(ip_hdr_t), 0u);
    ic->csum = csum16_be((const uint8_t *)(const void *)ic, (uint32_t)sizeof(icmp_hdr_t) + 32u, 0u);

    t0 = pit_get_ticks();
    if (e1000_send(frame, sizeof(eth_hdr_t) + total) != 0) {
        return -1;
    }

    deadline = t0 + (uint64_t)((timeout_ms / 10u) + 1u);
    while (pit_get_ticks() <= deadline) {
        n = e1000_recv(frame, sizeof(frame) - 1u, 20u);
        if (n < (int)(sizeof(eth_hdr_t) + sizeof(ip_hdr_t) + sizeof(icmp_hdr_t))) {
            continue;
        }
        if (eth->type != 0x0008u) {       /* 只认 IPv4（0x0800 小端） */
            continue;
        }
        if ((iph->vihl & 0xF0u) != 0x40u || iph->proto != 1u) {
            continue;
        }
        if (ic->type != ICMP_ECHO_REP) {
            continue;
        }
        if (ic->id != 0x2200u) {
            continue;
        }
        if (rtt_ms != (int32_t *)0) {
            uint64_t dt = pit_get_ticks() - t0;
            *rtt_ms = (dt == 0ull) ? 0 : (int32_t)dt * 10;
        }
        return 0;
    }
    return -3;                            /* 超时 */
}

/* ------------------------------------------------------------------ *
 * [ADD] M45：最小 DNS 客户端（UDP 查询 A 记录）
 *
 * 只做一件事：把 "www.baidu.com" 变成一个 IPv4 地址，好让 `ping` 能吃域名。
 * 报文按 RFC 1035 手搓，不压缩、不重试 EDNS：一个问题、一条答案就够用。
 * 不缓存（每次查一次，几十毫秒），也不做 TCP 回退（答案超过 512 字节才需要）。
 * ------------------------------------------------------------------ */

typedef struct {
    uint16_t sport;
    uint16_t dport;
    uint16_t len;
    uint16_t csum;
} __attribute__((packed)) udp_hdr_t;

#define DNS_PORT_FIELD 0x3500u        /* 53 的网络序，按小端存 */
#define DNS_MY_PORT    0x3930u        /* 12345 */

static uint16_t rd16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

/* "a.b.c" -> 长度前缀标签 + 结尾 0，成功返回 0 */
static int dns_build_qname(const char *name, uint8_t *out, uint32_t cap, uint32_t *used)
{
    const char *s = name;
    uint32_t p = 0u;

    if (name == (const char *)0 || name[0] == '\0') {
        return -1;
    }
    while (s[0] != '\0') {
        uint32_t lab = 0u;
        uint32_t i;

        while (s[lab] != '\0' && s[lab] != '.') {
            ++lab;
        }
        if (lab == 0u || lab > 63u || p + lab + 2u > cap) {
            return -1;
        }
        out[p++] = (uint8_t)lab;
        for (i = 0u; i < lab; ++i) {
            out[p++] = (uint8_t)s[i];
        }
        s += lab;
        if (s[0] == '.') {
            ++s;
        }
    }
    out[p++] = 0u;
    *used = p;
    return 0;
}

/* 发一次查询给 server；成功拿到 A 记录返回 0 */
static int dns_query_once(const uint8_t server[4], const char *name, uint16_t id,
                          uint8_t out_ip[4], uint32_t timeout_ms)
{
    uint8_t mac[6];
    uint8_t frame[512];
    uint8_t qname[260];
    eth_hdr_t *eth = (eth_hdr_t *)(void *)frame;
    ip_hdr_t *iph = (ip_hdr_t *)(void *)(frame + sizeof(eth_hdr_t));
    udp_hdr_t *udp = (udp_hdr_t *)(void *)(frame + sizeof(eth_hdr_t) + sizeof(ip_hdr_t));
    uint8_t *dns = (uint8_t *)(void *)(udp + 1);
    uint32_t qn = 0u;
    uint32_t qlen;
    uint32_t total;
    uint32_t i;
    uint64_t deadline;
    int n;

    if (!g_present) {
        return -1;
    }
    if (dns_build_qname(name, qname, 250u, &qn) != 0) {
        return -1;
    }
    if (arp_next_hop(server, mac) != 0) {
        return -1;
    }

    /* 以太头 */
    for (i = 0u; i < 6u; ++i) {
        eth->dst[i] = mac[i];
        eth->src[i] = g_mac[i];
    }
    eth->type = 0x0008u;                 /* IPv4，小端 */

    /* IP 头 */
    for (i = 0u; i < sizeof(ip_hdr_t); ++i) {
        ((uint8_t *)(void *)iph)[i] = 0u;
    }
    iph->vihl = 0x45u;
    iph->id = (uint16_t)((id << 8u) | (id >> 8u));
    iph->ttl = 64u;
    iph->proto = 17u;                    /* UDP */
    for (i = 0u; i < 4u; ++i) {
        iph->src[i] = g_ip[i];
        iph->dst[i] = server[i];
    }

    /* DNS 查询区 */
    for (i = 0u; i < 12u; ++i) {
        dns[i] = 0u;
    }
    dns[0] = (uint8_t)(id >> 8u);
    dns[1] = (uint8_t)(id & 0xFFu);
    dns[2] = 0x01u;                      /* flags: RD */
    dns[3] = 0x00u;
    dns[5] = 0x01u;                      /* QDCOUNT = 1 */
    for (i = 0u; i < qn; ++i) {
        dns[12u + i] = qname[i];
    }
    dns[12u + qn] = 0x00u;               /* QTYPE = A */
    dns[13u + qn] = 0x01u;
    dns[14u + qn] = 0x00u;               /* QCLASS = IN */
    dns[15u + qn] = 0x01u;
    qlen = 12u + qn + 4u;

    /* UDP 头（校验和填 0，IPv4 下允许） */
    udp->sport = DNS_MY_PORT;
    udp->dport = DNS_PORT_FIELD;
    {
        uint16_t ulen = (uint16_t)(8u + qlen);
        udp->len = (uint16_t)((ulen << 8u) | (ulen >> 8u));
    }
    udp->csum = 0u;

    total = (uint32_t)sizeof(ip_hdr_t) + 8u + qlen;
    iph->total = (uint16_t)((total << 8u) | (total >> 8u));
    iph->csum = csum16_be((const uint8_t *)(const void *)iph, sizeof(ip_hdr_t), 0u);

    if (e1000_send(frame, sizeof(eth_hdr_t) + total) != 0) {
        return -1;
    }

    deadline = pit_get_ticks() + (uint64_t)((timeout_ms / 10u) + 1u);
    while (pit_get_ticks() <= deadline) {
        uint8_t *d;
        uint16_t flags;
        uint32_t qd;
        uint32_t an;
        uint32_t off;

        n = e1000_recv(frame, sizeof(frame) - 1u, 20u);
        if (n < (int)(sizeof(eth_hdr_t) + sizeof(ip_hdr_t) + 8u + 12u)) {
            continue;
        }
        if (eth->type != 0x0008u || iph->proto != 17u) {
            continue;
        }
        if (udp->dport != DNS_MY_PORT || udp->sport != DNS_PORT_FIELD) {
            continue;
        }
        d = (uint8_t *)(void *)(udp + 1);
        if (rd16be(d) != id) {
            continue;
        }
        flags = rd16be(d + 2u);
        if ((flags & 0x8000u) == 0u || (flags & 0x000Fu) != 0u) {
            continue;                    /* 不是响应，或 RCODE != 0 */
        }
        qd = rd16be(d + 4u);
        an = rd16be(d + 6u);
        off = 12u;
        for (i = 0u; i < qd; ++i) {      /* 跳过问题区 */
            while (off < 512u && d[off] != 0u) {
                off += (uint32_t)d[off] + 1u;
            }
            off += 5u;                   /* 结尾 0 + QTYPE + QCLASS */
        }
        for (i = 0u; i < an && off + 12u < 512u; ++i) {
            uint16_t type;
            uint16_t cls;
            uint16_t rdlen;

            if ((d[off] & 0xC0u) != 0u) {
                off += 2u;               /* 压缩指针 */
            } else {
                while (off < 512u && d[off] != 0u) {
                    off += (uint32_t)d[off] + 1u;
                }
                ++off;
            }
            if (off + 10u >= 512u) {
                break;
            }
            type = rd16be(d + off);
            cls = rd16be(d + off + 2u);
            rdlen = rd16be(d + off + 8u);
            off += 10u;
            if (type == 1u && cls == 1u && rdlen == 4u && off + 4u <= 512u) {
                for (uint32_t k = 0u; k < 4u; ++k) {
                    out_ip[k] = d[off + k];
                }
                return 0;
            }
            off += rdlen;
        }
    }
    return -1;
}

int net_dns_lookup(const char *name, uint8_t out_ip[4], uint32_t timeout_ms)
{
    static const uint8_t dns0[4] = { 10u, 0u, 2u, 3u };   /* slirp / VBox NAT 的 DNS */
    static const uint8_t dns1[4] = { 8u, 8u, 4u, 4u };    /* 备选 */
    uint16_t id = (uint16_t)(pit_get_ticks() & 0xFFFFu);

    if (dns_query_once(dns0, name, id, out_ip, timeout_ms) == 0) {
        return 0;
    }
    if (dns_query_once(dns1, name, (uint16_t)(id + 1u), out_ip, timeout_ms) == 0) {
        return 0;
    }
    return -1;
}

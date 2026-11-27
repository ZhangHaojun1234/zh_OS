/* smp.c - M39: 解析 ACPI MADT（"APIC" 表），把"这台机器有几个核"先弄清楚。
 *
 * 为什么先只做解析：真的把 AP 拉起来要 AP trampoline（16 位实模式入口）、
 * INIT-SIPI-SIPI 时序、每核栈和 GDT/IDT 共享，任何一步错都是三重故障重启。
 * 所以 M39 先把"看得见"的部分做完：MADT 条目、Local APIC / I/O APIC 地址、
 * ISA IRQ 覆盖、以及 CPUID 和 MSR 两个旁证。启动物理核留到下一步。
 *
 * 全流程只读：不写 APIC 寄存器，不改 MSR。
 */

#include "smp.h"

#include <stdint.h>

#include "acpi.h"
#include "paging.h"

/* MADT 表头（ACPI 6.x）：
 *   Signature "APIC" / Length / Revision / Checksum / OEMID 6 / OEM Table ID 8 /
 *   OEM Revision 4 / Creator ID 4 / Creator Revision 4
 * 之后是若干"中断控制器结构"，每条都以 [type u8][length u8] 开头。
 */
#define MADT_LAPIC        0u   /* Processor Local APIC */
#define MADT_IOAPIC       1u   /* I/O APIC */
#define MADT_ISO          2u   /* Interrupt Source Override */
#define MADT_NMI          3u
#define MADT_LAPIC_OVR    5u   /* Local APIC Address Override（64 位） */
#define MADT_LAPIC_X2     9u   /* Processor Local x2APIC */

typedef struct {
    uint8_t  apic_id;
    uint8_t  enabled;      /* MADT flags bit0 */
    uint8_t  x2;           /* 来自 x2APIC 条目 */
    uint32_t acpi_uid;
} smp_cpu_entry_t;

typedef struct {
    uint8_t  id;
    uint64_t addr;
    uint32_t gsi_base;
} smp_ioapic_entry_t;

typedef struct {
    uint8_t  isa_irq;
    uint32_t gsi;
    uint16_t flags;
} smp_iso_entry_t;

static int      g_present;
static uint32_t g_cpu_total;       /* MADT 里出现的处理器条目数（含 disabled） */
static uint32_t g_cpu_count;       /* 其中 flags bit0 = 1 的 */
static smp_cpu_entry_t  g_cpu[SMP_MAX_CPUS];
static uint64_t g_lapic_base;
static uint32_t g_ioapic_count;
static smp_ioapic_entry_t g_ioapic[8];
static uint32_t g_iso_count;
static smp_iso_entry_t g_iso[16];
static uint32_t g_cpuid_max_lp;

static const uint8_t *madt(void)
{
    return (const uint8_t *)acpi_find_table("APIC");
}

/* 表长度在偏移 4（u32，小端） */
static uint32_t madt_len(void)
{
    const volatile uint32_t *p;

    if (!g_present) {
        return 0u;
    }
    p = (const volatile uint32_t *)(const void *)(madt() + 4);
    return *p;
}

int smp_init(void)
{
    const uint8_t *t;
    uint32_t len;
    uint32_t off;
    uint32_t a, b, c, d;

    g_present = 0;
    g_cpu_total = 0u;
    g_cpu_count = 0u;
    g_ioapic_count = 0u;
    g_iso_count = 0u;
    g_lapic_base = 0ull;

    t = madt();
    if (t == (const uint8_t *)0) {
        return 0;                       /* 没有 MADT：单核或 ACPI 不可用 */
    }
    /* MADT 在 ACPI 表里，acpi.c 已经把它映射成可读的恒等地址；
     * 这里再补一次映射是为了防止"表跨越 2MB 边界"这种边角情况。 */
    (void)paging_map_2mb_range((uint64_t)(uintptr_t)t, 0x200000u);

    g_present = 1;
    len = madt_len();
    if (len < 44u || len > 0x100000u) {
        g_present = 0;
        return 0;
    }

    /* MADT 头部 44 字节：36 字节通用表头 + Local APIC 地址(4) + flags(4) */
    {
        const volatile uint32_t *lapic = (const volatile uint32_t *)(const void *)(t + 36u);
        g_lapic_base = (uint64_t)*lapic;
    }

    off = 44u;
    while (off + 2u <= len) {
        uint8_t type = t[off];
        uint8_t elen = t[off + 1u];

        if (elen < 2u || off + elen > len) {
            break;                       /* 长度坏了就停，不猜 */
        }
        if (type == MADT_LAPIC && elen >= 8u) {
            if (g_cpu_total < SMP_MAX_CPUS) {
                smp_cpu_entry_t *e = &g_cpu[g_cpu_total];
                e->apic_id = t[off + 2u];
                e->enabled = (t[off + 4u] & 0x01u) ? 1u : 0u;
                e->x2 = 0u;
                e->acpi_uid = t[off + 2u];
                if (e->enabled) {
                    ++g_cpu_count;
                }
            }
            ++g_cpu_total;
        } else if (type == MADT_LAPIC_X2 && elen >= 16u) {
            if (g_cpu_total < SMP_MAX_CPUS) {
                smp_cpu_entry_t *e = &g_cpu[g_cpu_total];
                const volatile uint32_t *xid =
                    (const volatile uint32_t *)(const void *)(t + off + 4u);
                const volatile uint32_t *xfl =
                    (const volatile uint32_t *)(const void *)(t + off + 8u);
                const volatile uint32_t *xuid =
                    (const volatile uint32_t *)(const void *)(t + off + 12u);
                e->apic_id = (uint8_t)(*xid & 0xFFu);
                e->enabled = (*xfl & 0x01u) ? 1u : 0u;
                e->x2 = 1u;
                e->acpi_uid = *xuid;
                if (e->enabled) {
                    ++g_cpu_count;
                }
            }
            ++g_cpu_total;
        } else if (type == MADT_IOAPIC && elen >= 12u) {
            if (g_ioapic_count < 8u) {
                const volatile uint32_t *addr =
                    (const volatile uint32_t *)(const void *)(t + off + 4u);
                const volatile uint32_t *gsi =
                    (const volatile uint32_t *)(const void *)(t + off + 8u);
                smp_ioapic_entry_t *e = &g_ioapic[g_ioapic_count++];
                e->id = t[off + 2u];
                e->addr = (uint64_t)*addr;
                e->gsi_base = *gsi;
            }
        } else if (type == MADT_ISO && elen >= 10u) {
            if (g_iso_count < 16u) {
                const volatile uint32_t *gsi =
                    (const volatile uint32_t *)(const void *)(t + off + 4u);
                const volatile uint16_t *fl =
                    (const volatile uint16_t *)(const void *)(t + off + 8u);
                smp_iso_entry_t *e = &g_iso[g_iso_count++];
                e->isa_irq = t[off + 2u];
                e->gsi = *gsi;
                e->flags = *fl;
            }
        } else if (type == MADT_LAPIC_OVR && elen >= 12u) {
            const volatile uint64_t *addr =
                (const volatile uint64_t *)(const void *)(t + off + 4u);
            g_lapic_base = *addr;
        }

        off += elen;
    }

    /* CPUID.1H:EBX[23:16] = 这颗封装里能寻址的最大逻辑处理器数。
     * 注意它含超线程，cppc 的 "core count" 也常从这里取。 */
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
    g_cpuid_max_lp = (b >> 16u) & 0xFFu;
    (void)a;
    (void)c;
    (void)d;

    return 1;
}

int smp_present(void)                 { return g_present; }
uint32_t smp_cpu_count(void)          { return g_cpu_count; }
uint32_t smp_cpu_entries(void)        { return g_cpu_total; }
int smp_cpu_enabled(uint32_t i)       { return (i < g_cpu_total) ? (int)g_cpu[i].enabled : 0; }
uint8_t smp_cpu_apic_id(uint32_t i)   { return (i < g_cpu_total) ? g_cpu[i].apic_id : 0xFFu; }
uint8_t smp_cpu_is_x2(uint32_t i)     { return (i < g_cpu_total) ? g_cpu[i].x2 : 0u; }
uint64_t smp_lapic_base(void)         { return g_lapic_base; }
uint32_t smp_ioapic_count(void)       { return g_ioapic_count; }
uint8_t smp_ioapic_id(uint32_t i)     { return (i < g_ioapic_count) ? g_ioapic[i].id : 0u; }
uint64_t smp_ioapic_addr(uint32_t i)  { return (i < g_ioapic_count) ? g_ioapic[i].addr : 0ull; }
uint32_t smp_ioapic_gsi_base(uint32_t i) { return (i < g_ioapic_count) ? g_ioapic[i].gsi_base : 0u; }
uint32_t smp_irq_override_count(void) { return g_iso_count; }
uint32_t smp_cpuid_max_lp(void)       { return g_cpuid_max_lp; }

int smp_irq_override(uint32_t i, uint8_t *isa_irq, uint32_t *gsi, uint16_t *flags)
{
    if (i >= g_iso_count) {
        return 0;
    }
    if (isa_irq) {
        *isa_irq = g_iso[i].isa_irq;
    }
    if (gsi) {
        *gsi = g_iso[i].gsi;
    }
    if (flags) {
        *flags = g_iso[i].flags;
    }
    return 1;
}

uint64_t smp_apic_base_msr(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

uint32_t smp_this_apic_id(void)
{
    uint64_t base;
    volatile uint32_t *p;

    base = smp_apic_base_msr() & 0xFFFFF000ull;
    if (base == 0ull) {
        base = g_lapic_base;
    }
    if (base == 0ull) {
        return 0xFFFFFFFFu;
    }
    (void)paging_map_2mb_range(base, 0x200000u);
    p = (volatile uint32_t *)(uintptr_t)(base + 0x20u);   /* APIC ID 寄存器 */
    return (*p >> 24) & 0xFFu;
}

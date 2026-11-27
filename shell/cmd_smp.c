/* cmd_smp.c - M39: `smp` 命令：把 MADT 里读到的 CPU / APIC 信息打出来。
 *
 * 只读诊断命令。真机上它的价值是：
 *   1) 确认固件确实给了 MADT（不是"没表就单核"的假象）；
 *   2) 看到 CPU 的 APIC ID 列表 —— 后面写 INIT-SIPI 就要用这些 ID；
 *   3) 看到 I/O APIC 的 MMIO 地址和 GSI 基址 —— 后面把 IRQ 从 8259 迁到 IOAPIC 要用；
 *   4) 看到 ISA IRQ 被重映射到哪个 GSI（PIC 模式下 IRQ0=GSI2 这类偏移就来自这里）。
 */

#include <stdint.h>

#include "../drivers/smp.h"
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
    sh_print(lv, "0x");
    sh_print(lv, b);
}

static void put_hex64(uint64_t v, enum sh_level lv)
{
    put_hex((uint32_t)(v >> 32), 8u, lv);
    sh_print(lv, ":");
    put_hex((uint32_t)v, 8u, lv);
}

int cmd_smp(int argc, char **argv)
{
    uint32_t cpus;
    uint32_t entries;
    uint32_t nthr;
    uint32_t this_id;
    uint64_t msr;

    (void)argc;
    (void)argv;

    if (!smp_present()) {
        sh_print(SH_WARN, "smp: no MADT (single CPU, or ACPI unavailable)\n");
        return SHELL_CONTINUE;
    }

    cpus = smp_cpu_count();
    entries = smp_cpu_entries();
    sh_print(SH_OK, "smp: MADT present, ");
    sh_print_u32(SH_OK, cpus);
    sh_print(SH_PLAIN, " usable CPU(s)");
    if (entries != cpus) {
        sh_print(SH_PLAIN, " (");
        sh_print_u32(SH_PLAIN, entries);
        sh_print(SH_PLAIN, " entries, ");
        sh_print_u32(SH_PLAIN, entries - cpus);
        sh_print(SH_PLAIN, " disabled)");
    }
    sh_newline();

    for (uint32_t i = 0u; i < entries; ++i) {
        sh_print(SH_INFO, "  cpu");
        sh_print_u32(SH_INFO, i);
        sh_print(SH_PLAIN, " apic_id ");
        sh_print_u32(SH_PLAIN, (uint32_t)smp_cpu_apic_id(i));
        if (smp_cpu_is_x2(i)) {
            sh_print(SH_PLAIN, " (x2APIC)");
        }
        if (!smp_cpu_enabled(i)) {
            sh_print(SH_WARN, "  disabled");
        }
        sh_newline();
    }

    sh_print(SH_PLAIN, "  lapic base ");
    put_hex64(smp_lapic_base(), SH_PLAIN);
    sh_newline();

    nthr = smp_ioapic_count();
    if (nthr == 0u) {
        sh_print(SH_WARN, "  ioapic: none (PIC only)\n");
    }
    for (uint32_t i = 0u; i < nthr; ++i) {
        sh_print(SH_INFO, "  ioapic");
        sh_print_u32(SH_INFO, i);
        sh_print(SH_PLAIN, " id ");
        sh_print_u32(SH_PLAIN, (uint32_t)smp_ioapic_id(i));
        sh_print(SH_PLAIN, " @ ");
        put_hex64(smp_ioapic_addr(i), SH_PLAIN);
        sh_print(SH_PLAIN, " gsi_base ");
        sh_print_u32(SH_PLAIN, smp_ioapic_gsi_base(i));
        sh_newline();
    }

    if (smp_irq_override_count() > 0u) {
        sh_print(SH_PLAIN, "  irq overrides:\n");
        for (uint32_t i = 0u; i < smp_irq_override_count(); ++i) {
            uint8_t irq = 0u;
            uint32_t gsi = 0u;
            uint16_t flags = 0u;

            if (!smp_irq_override(i, &irq, &gsi, &flags)) {
                continue;
            }
            sh_print(SH_PLAIN, "    ISA IRQ");
            sh_print_u32(SH_PLAIN, (uint32_t)irq);
            sh_print(SH_PLAIN, " -> GSI ");
            sh_print_u32(SH_PLAIN, gsi);
            sh_print(SH_PLAIN, " flags ");
            put_hex((uint32_t)flags, 4u, SH_PLAIN);
            sh_newline();
        }
    }

    this_id = smp_this_apic_id();
    msr = smp_apic_base_msr();
    sh_print(SH_PLAIN, "  this cpu: apic id ");
    if (this_id == 0xFFFFFFFFu) {
        sh_print(SH_WARN, "? (LAPIC MMIO unreadable)");
    } else {
        sh_print(SH_OK, "");
        sh_print_u32(SH_OK, (uint32_t)this_id);
    }
    sh_print(SH_PLAIN, ", apic_base_msr ");
    put_hex64(msr, SH_PLAIN);
    sh_newline();

    sh_print(SH_PLAIN, "  cpuid max logical processors ");
    sh_print_u32(SH_PLAIN, smp_cpuid_max_lp());
    sh_newline();
    return SHELL_CONTINUE;
}

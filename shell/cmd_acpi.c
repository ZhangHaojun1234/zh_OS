/* cmd_acpi.c - M38: `acpi` 命令：打印 ACPI 表和 MCFG/ECAM 信息
 *
 * 只读。用途是在真机上确认"到底有没有 MCFG、ECAM 基址是多少、PCI 走的是哪条路"。
 * 这三行直接决定 `nvme` / `pci` 能不能看到设备：老式 0xCF8 在大部分笔记本上
 * 读不到 PCIe 设备，BAR0 会是 0。
 */

#include <stdint.h>

#include "../drivers/acpi.h"
#include "../drivers/pci.h"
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

int cmd_acpi(int argc, char **argv)
{
    uint32_t count;
    uint32_t mcfg;

    (void)argc;
    (void)argv;

    if (!acpi_present()) {
        sh_print(SH_WARN, "acpi: no RSDP found (no ACPI tables)\n");
        sh_print(SH_PLAIN, "  mb2 acpi tag: ");
        if (acpi_mb2_raw_rsdp() == 0ull) {
            sh_print(SH_PLAIN, "absent\n");
        } else {
            sh_print(SH_PLAIN, "0x");
            put_hex((uint32_t)acpi_mb2_raw_rsdp(), 8u, SH_PLAIN);
            sh_print(SH_PLAIN, " (rejected)\n");
        }
        return SHELL_CONTINUE;
    }

    sh_print(SH_OK, "acpi: RSDP @ ");
    put_hex(acpi_rsdp_addr(), 8u, SH_OK);
    sh_print(SH_PLAIN, " rev ");
    sh_print_u32(SH_PLAIN, (uint32_t)acpi_rsdp_revision());
    sh_print(SH_PLAIN, " OEM ");
    sh_print(SH_PLAIN, acpi_oem_id());
    sh_print(SH_PLAIN, ", ");
    count = acpi_table_count();
    sh_print_u32(SH_PLAIN, count);
    sh_print(SH_PLAIN, " table(s)\n");
    sh_newline();

    for (uint32_t i = 0u; i < count; ++i) {
        const void *t = acpi_table_at(i);
        const uint8_t *p = (const uint8_t *)t;
        uint32_t len = *(const uint32_t *)(const void *)(p + 4u);

        sh_print(SH_INFO, "  ");
        sh_print(SH_INFO, acpi_table_sig(i));
        sh_print(SH_PLAIN, "  len ");
        sh_print_u32(SH_PLAIN, len);
        sh_print(SH_PLAIN, "  @ ");
        put_hex((uint32_t)(uintptr_t)t, 8u, SH_PLAIN);
        sh_newline();
    }

    mcfg = acpi_mcfg_count();
    sh_print(SH_PLAIN, "\nMCFG: ");
    if (mcfg == 0u) {
        sh_print(SH_WARN, "none (no PCIe ECAM description)\n");
    } else {
        sh_print_u32(SH_INFO, mcfg);
        sh_print(SH_PLAIN, " segment(s)\n");
        for (uint32_t i = 0u; i < mcfg; ++i) {
            uint64_t base = 0ull;
            uint16_t seg = 0u;
            uint8_t lo = 0u;
            uint8_t hi = 0u;

            if (!acpi_mcfg_at(i, &base, &seg, &lo, &hi)) {
                continue;
            }
            sh_print(SH_INFO, "  ecam ");
            put_hex((uint32_t)base, 8u, SH_INFO);
            sh_print(SH_PLAIN, " seg ");
            sh_print_u32(SH_PLAIN, (uint32_t)seg);
            sh_print(SH_PLAIN, " bus ");
            sh_print_u32(SH_PLAIN, (uint32_t)lo);
            sh_print(SH_PLAIN, "-");
            sh_print_u32(SH_PLAIN, (uint32_t)hi);
            sh_newline();
        }
    }

    sh_print(SH_PLAIN, "S5 shutdown: ");
    if (!acpi_s5_ready()) {
        sh_print(SH_WARN, "unavailable (no FADT PM1a_CNT_BLK)\n");
    } else {
        sh_print(SH_OK, "PM1a_CNT ");
        put_hex(acpi_s5_port(), 4u, SH_OK);
        sh_print(SH_PLAIN, "  SLP_TYP ");
        sh_print_u32(SH_PLAIN, (uint32_t)acpi_s5_type());
        sh_print(SH_PLAIN, "\n");
    }

    sh_print(SH_PLAIN, "PCI config backend: ");
    if (pci_config_backend()) {
        sh_print(SH_OK, "ECAM\n");
    } else {
        sh_print(SH_WARN, "legacy 0xCF8/0xCFC\n");
    }
    return SHELL_CONTINUE;
}

/* acpi.h - M38: ACPI 表发现（RSDP / XSDT / RSDT / MCFG） */

#ifndef ZH_OS_ACPI_H
#define ZH_OS_ACPI_H

#include <stdint.h>

#define ACPI_MAX_TABLES 40u

/* 初始化：优先用 Multiboot2 的 ACPI 标签，没给就扫 BIOS 区找 RSDP。
 * 成功返回 1；失败返回 0（内核照常跑，只是没有 ACPI 信息）。 */
int acpi_init(uint32_t mb2_info);

int acpi_present(void);
uint64_t acpi_mb2_raw_rsdp(void);
int acpi_rsdp_from_mb2(void);
uint32_t acpi_rsdp_addr(void);
uint8_t acpi_rsdp_revision(void);
const char *acpi_oem_id(void);             /* 6 字节 OEM ID，补 '\0' */
uint32_t acpi_table_count(void);
uint32_t acpi_table_sig_raw(uint32_t index);
const char *acpi_table_sig(uint32_t index); /* 4 字符签名 + '\0' */
const void *acpi_table_at(uint32_t index);  /* 表头指针（已映射） */
const void *acpi_find_table(const char *sig); /* "MCFG" 这类 4 字符签名 */

/* MCFG（PCIe ECAM 描述表） */
uint32_t acpi_mcfg_count(void);
int acpi_mcfg_at(uint32_t index, uint64_t *base, uint16_t *seg,
                 uint8_t *bus_start, uint8_t *bus_end);

/* 按 (segment, bus) 找 ECAM 基址：命中返回 1，并把基址写进 *base。 */
int acpi_ecam_for_bus(uint16_t seg, uint8_t bus, uint64_t *base);

/* S5 软关机：FADT 的 PM1a_CNT_BLK + DSDT 里 _S5_ 的 SLP_TYP。
 * acpi_init() 时解析；ready=1 表示寄存器端口可用，可以执行 acpi_poweroff()。
 * SLP_TYP 取不到时按固件最常见的 7 处理。 */
int acpi_s5_ready(void);
uint16_t acpi_s5_port(void);
uint8_t acpi_s5_type(void);
int acpi_poweroff(void);   /* 写 SLP_EN；返回 1 表示已发出断电请求 */

#endif /* ZH_OS_ACPI_H */

#ifndef ZH_OS_SMP_H
#define ZH_OS_SMP_H

#include <stdint.h>

/* M39：SMP 第一步只做 MADT 解析与"看得见的"信息上报，不启动 AP。
 *
 * 为什么先停在这儿：拉 AP 要 16 位实模式 trampoline、INIT-SIPI-SIPI 时序、
 * 每核独立栈和 TSS，任一步写错就是三重故障重启，且真机调试成本极高。
 * 先把 MADT 里的 CPU/IOAPIC/IRQ 覆盖读出来，等于把后面启动 AP 需要的
 * 所有参数先拿在手里（下一步就直接用这些参数）。
 */

#define SMP_MAX_CPUS    32u
#define SMP_MAX_IOAPICS 8u
#define SMP_MAX_ISOS    16u

int  smp_init(void);                 /* 解析 MADT，成功返回 1 */
int  smp_present(void);              /* 有 MADT 表 */
uint32_t smp_cpu_count(void);        /* MADT 里 flags bit0=1 的处理器数 */
uint32_t smp_cpu_entries(void);      /* MADT 里出现的处理器条目总数 */
int  smp_cpu_enabled(uint32_t i);
uint8_t smp_cpu_apic_id(uint32_t i);
uint8_t smp_cpu_is_x2(uint32_t i);

uint64_t smp_lapic_base(void);
uint32_t smp_ioapic_count(void);
uint8_t  smp_ioapic_id(uint32_t i);
uint64_t smp_ioapic_addr(uint32_t i);
uint32_t smp_ioapic_gsi_base(uint32_t i);
uint32_t smp_irq_override_count(void);
int  smp_irq_override(uint32_t i, uint8_t *isa_irq, uint32_t *gsi, uint16_t *flags);

uint32_t smp_cpuid_max_lp(void);     /* CPUID.1H:EBX[23:16] */
uint64_t smp_apic_base_msr(void);    /* IA32_APIC_BASE */
uint32_t smp_this_apic_id(void);     /* 本核 LAPIC ID，读不到返回 0xFFFFFFFF */

#endif /* ZH_OS_SMP_H */

/* vmx.h - M47：Intel VT-x 能力探测（只读）与 VMXON 试运行。
 *
 * 目标（类 Docker 的虚拟机）要靠硬件虚拟化跑 Windows 来宾，所以第一步得
 * 先问清楚"这层环境到底有没有 VMX、EPT、unrestricted guest"。
 *
 * 注意：VirtualBox 这类嵌套环境可能只暴露 CPUID 的 VMX 位、却不为 VMX MSR
 * 建模（rdmsr 会 #GP）。所以所有 MSR / VMXON 都走 vmx.c 里的"故障安全桩"，
 * isr.c 认得这些指令地址并跳到修复点，失败变成返回值 0 而不是 panic。
 */

#ifndef ZH_OS_VMX_H
#define ZH_OS_VMX_H

#include <stdint.h>

typedef struct {
    int      cpuid_vmx;        /* CPUID.1:ECX[5] */
    int      locked;           /* IA32_FEATURE_CONTROL[0] */
    int      vmxon_outside;    /* IA32_FEATURE_CONTROL[2] */
    uint64_t feature_control;
    uint64_t basic;            /* IA32_VMX_BASIC */
    uint32_t rev;              /* VMCS revision id（VMX_BASIC[30:0]） */
    uint64_t cr0_fixed0;
    uint64_t cr0_fixed1;
    uint64_t cr4_fixed0;
    uint64_t cr4_fixed1;
    uint64_t ctls2;            /* IA32_VMX_PROCBASED_CTLS2 能力位 */
    int      ept;              /* ctls2 高位 bit1：允许开 EPT */
    int      unrestricted;     /* ctls2 高位 bit7：允许 unrestricted guest */
    uint64_t ept_cap;          /* IA32_VMX_EPT_VPID_CAP */
    int      vmxon_ok;         /* 1 = 试运行成功（进去后已 VMXOFF） */
    /* 每个 MSR 是否真的读得出来（0 = #GP，环境没建模） */
    int      fc_ok;
    int      basic_ok;
    int      fixed_ok;
    int      ctls2_ok;
    int      eptcap_ok;
} vmx_info_t;

/* 只读探测：CPUID + MSR，不改 CR、不执行 VMXON。返回 1 = CPUID 声称支持 VMX。 */
int vmx_query(vmx_info_t *out);

/* 在能力满足时尝试 VMXON / VMXOFF（会临时置 CR4.VMXE，结束后恢复）。
 * 返回 1 = 成功进入 VMX 根模式并干净退出；0 = 不支持 / #GP / 被固件锁掉。 */
int vmx_try_enable(void);

/* 故障安全桩：isr.c 用这些标签把 #GP/#UD 的 rip 改到 *_fixup */
extern uint8_t zh_safe_rdmsr_insn[];
extern uint8_t zh_safe_rdmsr_fixup[];
extern uint8_t zh_safe_wrmsr_insn[];
extern uint8_t zh_safe_wrmsr_fixup[];
extern uint8_t zh_safe_vmxon_insn[];
extern uint8_t zh_safe_vmxon_fixup[];

#endif /* ZH_OS_VMX_H */
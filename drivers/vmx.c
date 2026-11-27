/* vmx.c - M47：Intel VT-x 探测（故障安全版）。
 *
 * 两件事：
 *   1) vmx_query：CPUID.1:ECX[5] + VMX 相关 MSR（FEATURE_CONTROL / VMX_BASIC /
 *      CR0/CR4 固定位 / 二级控制能力位 / EPT 能力位），全部只读。
 *   2) vmx_try_enable：按 SDM 修 CR0/CR4 固定位、置 CR4.VMXE，在 4KB 对齐区域上
 *      执行 VMXON，成功立刻 VMXOFF，之后把 CR0/CR4 恢复原值。
 *
 * 关键点：VirtualBox 的嵌套 VT-x 可能"只给 CPUID 位、不给 MSR"，rdmsr / vmxon
 * 会 #GP。下面几个汇编桩带 insn/fixup 标签，isr.c 收到 #GP/#UD 时若 rip 正好
 * 落在 insn 上，就跳到 fixup 并返回 0 —— 探测不再把整机 panic 掉。
 */

#include "vmx.h"

#include <stdint.h>

#define MSR_IA32_FEATURE_CONTROL      0x3Au
#define MSR_IA32_VMX_BASIC            0x480u
#define MSR_IA32_VMX_CR0_FIXED0       0x486u
#define MSR_IA32_VMX_CR0_FIXED1       0x487u
#define MSR_IA32_VMX_CR4_FIXED0       0x488u
#define MSR_IA32_VMX_CR4_FIXED1       0x489u
#define MSR_IA32_VMX_PROCBASED_CTLS2  0x48Cu
#define MSR_IA32_VMX_EPT_VPID_CAP     0x48Du

#define CR4_VMXE  (1ull << 13)

/* ---- 故障安全桩（System V：rdi / rsi 传参，eax 返回） ---- */
__asm__(
    ".text\n"
    ".globl zh_safe_rdmsr\n"
    "zh_safe_rdmsr:\n"
    "    movl %edi, %ecx\n"
    ".globl zh_safe_rdmsr_insn\n"
    "zh_safe_rdmsr_insn:\n"
    "    rdmsr\n"
    "    shlq $32, %rdx\n"
    "    orq %rdx, %rax\n"
    "    movq %rax, (%rsi)\n"
    "    movl $1, %eax\n"
    "    ret\n"
    ".globl zh_safe_rdmsr_fixup\n"
    "zh_safe_rdmsr_fixup:\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
);

__asm__(
    ".text\n"
    ".globl zh_safe_wrmsr\n"
    "zh_safe_wrmsr:\n"
    "    movl %edi, %ecx\n"
    "    movq %rsi, %rax\n"
    "    movq %rsi, %rdx\n"
    "    shrq $32, %rdx\n"
    ".globl zh_safe_wrmsr_insn\n"
    "zh_safe_wrmsr_insn:\n"
    "    wrmsr\n"
    "    movl $1, %eax\n"
    "    ret\n"
    ".globl zh_safe_wrmsr_fixup\n"
    "zh_safe_wrmsr_fixup:\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
);

__asm__(
    ".text\n"
    ".globl zh_safe_vmxon\n"
    "zh_safe_vmxon:\n"
    ".globl zh_safe_vmxon_insn\n"
    "zh_safe_vmxon_insn:\n"
    "    vmxon (%rdi)\n"
    "    pushfq\n"
    "    popq %rax\n"
    "    andl $0x41, %eax\n"          /* CF=1 或 ZF=1 都算失败 */
    "    jz 1f\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    "1:  movl $1, %eax\n"
    "    ret\n"
    ".globl zh_safe_vmxon_fixup\n"
    "zh_safe_vmxon_fixup:\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
);

extern int zh_safe_rdmsr(uint32_t msr, uint64_t *out);
extern int zh_safe_wrmsr(uint32_t msr, uint64_t val);
extern int zh_safe_vmxon(uint64_t *phys_holder);

static inline void cpuid1(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ __volatile__("cpuid"
                         : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                         : "a"(1u), "c"(0u));
}

static inline uint64_t read_cr0(void)
{
    uint64_t v;
    __asm__ __volatile__("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint64_t v) { __asm__ __volatile__("mov %0, %%cr0" : : "r"(v) : "memory"); }

static inline uint64_t read_cr4(void)
{
    uint64_t v;
    __asm__ __volatile__("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr4(uint64_t v) { __asm__ __volatile__("mov %0, %%cr4" : : "r"(v) : "memory"); }

/* VMXON 区域：4KB 对齐；内核低 1GB 恒等映射，符号地址即物理地址。 */
static uint8_t g_vmxon_region[4096] __attribute__((aligned(4096)));

int vmx_query(vmx_info_t *out)
{
    uint32_t a, b, c, d;
    uint64_t v;

    if (out == 0) {
        return 0;
    }

    out->cpuid_vmx = 0;
    out->locked = 0;
    out->vmxon_outside = 0;
    out->feature_control = 0ull;
    out->basic = 0ull;
    out->rev = 0u;
    out->cr0_fixed0 = 0ull;
    out->cr0_fixed1 = 0ull;
    out->cr4_fixed0 = 0ull;
    out->cr4_fixed1 = 0ull;
    out->ctls2 = 0ull;
    out->ept = 0;
    out->unrestricted = 0;
    out->ept_cap = 0ull;
    out->vmxon_ok = 0;
    out->fc_ok = 0;
    out->basic_ok = 0;
    out->fixed_ok = 0;
    out->ctls2_ok = 0;
    out->eptcap_ok = 0;

    cpuid1(&a, &b, &c, &d);
    out->cpuid_vmx = (int)((c >> 5u) & 1u);

    out->fc_ok = zh_safe_rdmsr(MSR_IA32_FEATURE_CONTROL, &out->feature_control);
    if (out->fc_ok) {
        out->locked = (int)(out->feature_control & 1ull);
        out->vmxon_outside = (int)((out->feature_control >> 2u) & 1ull);
    }

    out->basic_ok = zh_safe_rdmsr(MSR_IA32_VMX_BASIC, &out->basic);
    if (out->basic_ok) {
        out->rev = (uint32_t)(out->basic & 0x7FFFFFFFull);
    }

    if (zh_safe_rdmsr(MSR_IA32_VMX_CR0_FIXED0, &out->cr0_fixed0) &&
        zh_safe_rdmsr(MSR_IA32_VMX_CR0_FIXED1, &out->cr0_fixed1) &&
        zh_safe_rdmsr(MSR_IA32_VMX_CR4_FIXED0, &out->cr4_fixed0) &&
        zh_safe_rdmsr(MSR_IA32_VMX_CR4_FIXED1, &out->cr4_fixed1)) {
        out->fixed_ok = 1;
    }

    out->ctls2_ok = zh_safe_rdmsr(MSR_IA32_VMX_PROCBASED_CTLS2, &out->ctls2);
    if (out->ctls2_ok) {
        out->ept = (int)(((out->ctls2 >> 32) >> 1u) & 1u);
        out->unrestricted = (int)(((out->ctls2 >> 32) >> 7u) & 1u);
        if (out->ept) {
            out->eptcap_ok = zh_safe_rdmsr(MSR_IA32_VMX_EPT_VPID_CAP, &out->ept_cap);
        }
    }

    (void)v;
    return out->cpuid_vmx;
}

int vmx_try_enable(void)
{
    uint64_t fc, basic, f0, f1, c0, c1;
    uint64_t cr0, cr0_orig, cr4, cr4_orig;
    uint32_t rev, *word;
    int i, ok;
    uint64_t region_phys;

    if (!zh_safe_rdmsr(MSR_IA32_FEATURE_CONTROL, &fc)) {
        return 0;   /* 环境没给这个 MSR：VMXON 不可能成立 */
    }

    if (((fc >> 2u) & 1ull) == 0ull) {
        if ((fc & 1ull) != 0ull) {
            return 0;   /* 已锁且没开 SMX 外 VMXON */
        }
        if (!zh_safe_wrmsr(MSR_IA32_FEATURE_CONTROL, fc | (1ull << 2u))) {
            return 0;
        }
        if (!zh_safe_rdmsr(MSR_IA32_FEATURE_CONTROL, &fc) ||
            ((fc >> 2u) & 1ull) == 0ull) {
            return 0;
        }
    }

    if (!zh_safe_rdmsr(MSR_IA32_VMX_BASIC, &basic) ||
        !zh_safe_rdmsr(MSR_IA32_VMX_CR0_FIXED0, &f0) ||
        !zh_safe_rdmsr(MSR_IA32_VMX_CR0_FIXED1, &f1) ||
        !zh_safe_rdmsr(MSR_IA32_VMX_CR4_FIXED0, &c0) ||
        !zh_safe_rdmsr(MSR_IA32_VMX_CR4_FIXED1, &c1)) {
        return 0;
    }

    rev = (uint32_t)(basic & 0x7FFFFFFFull);

    word = (uint32_t *)(void *)g_vmxon_region;
    word[0] = rev;
    for (i = 1; i < 1024; ++i) {
        word[i] = 0u;
    }

    cr0_orig = read_cr0();
    cr4_orig = read_cr4();

    cr0 = (cr0_orig | f0) & f1;
    cr4 = ((cr4_orig | CR4_VMXE) | c0) & c1;
    write_cr0(cr0);
    write_cr4(cr4);

    region_phys = (uint64_t)(uintptr_t)g_vmxon_region;
    ok = zh_safe_vmxon(&region_phys);

    if (ok) {
        __asm__ __volatile__(".byte 0x0f, 0x01, 0xc4" : : : "memory");   /* vmxoff */
    }

    write_cr4(cr4_orig);
    write_cr0(cr0_orig);
    return ok;
}
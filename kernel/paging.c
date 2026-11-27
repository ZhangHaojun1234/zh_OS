/* paging.c - 重建 4 级页表，2MB 大页恒等映射低 1GB，装 CR3 */

#include "paging.h"

/*
 * 4 级页表：PML4 -> PDPT -> PD -> PT。这一步只做恒等映射（虚拟地址 == 物理地址）：
 * PML4[0] -> PDPT[0] -> PD，PD 里 512 个 2MB 大页盖住 0x0 ~ 0x40000000（1GB）。
 * 0xB8000 的 VGA 显存、0x100000 起的内核映像、内核栈都在低 1GB 里。
 */

static uint64_t pml4[512] __attribute__((aligned(PAGE_SIZE)));
static uint64_t pdpt[512] __attribute__((aligned(PAGE_SIZE)));
static uint64_t pd[512] __attribute__((aligned(PAGE_SIZE)));

static void zero_table(uint64_t *table)
{
    for (unsigned int i = 0; i < 512; ++i) {
        table[i] = 0;
    }
}

static inline uint64_t read_cr3(void)
{
    uint64_t value;
    __asm__ volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

static inline void write_cr3(uint64_t value)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(value) : "memory");
}

static inline void enable_pae(void)
{
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 5); /* CR4.PAE */
    /*
     * [ADD] M11：打开 SSE 状态保存。CR4.OSFXSR(9) = 1 表示内核支持 FXSAVE/FXRSTOR 和
     * 其它 SSE 指令；CR4.OSXMMEXCPT(10) = 1 表示未屏蔽的 SIMD 异常走 #XF 而不是 #UD。
     * 这两位不置，gcc 自动向量化出来的 movq (%rip),%xmm0 和 movaps 在 ring3 里直接变
     * #UD（vector 6），这一步就是这么踩进去的。Linux 在 cr4_init_shadow() 里做同一件事。
     */
    cr4 |= (1ULL << 9) | (1ULL << 10);
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
}

/*
 * [ADD] M11：确认 CR0 的 EM(2) 和 TS(3) 是 0。EM=1 会把所有 x87 指令变成 #UD，
 * TS=1 会让首次 SIMD 访问抛 #NM。有些引导环境会留下这两个位，这里先清一遍，
 * 保证用户态能用浮点和 SIMD。
 */
static inline void enable_fpu(void)
{
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ULL << 2) | (1ULL << 3));   /* 清 EM 与 TS */
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile("fninit");            /* x87 复位到已知状态 */
}

void paging_init(void)
{
    zero_table(pml4);
    zero_table(pdpt);
    zero_table(pd);

    /* PML4[0] -> PDPT（物理地址即符号地址，恒等映射） */
    pml4[0] = (uint64_t)pdpt | PAGE_PRESENT | PAGE_WRITABLE;

    /* PDPT[0] -> PD（不设置 HUGE：PDPT 仍指向页目录） */
    pdpt[0] = (uint64_t)pd | PAGE_PRESENT | PAGE_WRITABLE;

    /* PD 内 512 个 2MB 大页：0x0 ~ 0x40000000 */
    for (unsigned int i = 0; i < 512; ++i) {
        pd[i] = (uint64_t)i * PAGE_2MB | PAGE_PRESENT | PAGE_WRITABLE | PAGE_HUGE;
    }

    enable_pae();
    enable_fpu();   /* [ADD] M11：清 CR0.EM/TS，用户态才能用 x87/SIMD */
    write_cr3((uint64_t)pml4);
}

uint64_t paging_get_cr3(void)
{
    return read_cr3();
}

/* [ADD] M25：把一段物理区间映射成内核可写的恒等映射（2MB 大页）        */
/*                                                                    */
/* 为什么要单独写这个：帧缓冲通常落在 PCI 空洞里（QEMU std VGA 的 LFB    */
/* 在 0xFD000000，接近 3.95GB），而 paging_init 只恒等映射了低 1GB。     */
/* 不改这一段，往 fb 写一个像素就会 #PF。                              */
/*                                                                    */
/* 做法和 Linux 的 ioremap() 一个思路：按 2MB 粒度建 PTE（HUGE），      */
/* 页表本身从内核 .bss 里的静态池拿（内核镜像在 1MB 处，VA==PA，所以     */
/* 直接把指针当物理地址填进页表是安全的）。                              */

#define MAP_PD_POOL 32u   /* 每张页目录覆盖 1GB；32 张 = 32GB 的映射窗口 */
#define MAP_PDPT_POOL 8u  /* 每张 PDPT 覆盖 512GB，8 张 = 4TB 地址空间 */
#define PHYS_ADDR_MASK 0x000FFFFFFFFFF000ull

static uint64_t pd_pool[MAP_PD_POOL][512] __attribute__((aligned(PAGE_SIZE)));
static uint32_t pd_pool_used = 0u;
static uint64_t pdpt_pool[MAP_PDPT_POOL][512] __attribute__((aligned(PAGE_SIZE)));
static uint32_t pdpt_pool_used = 0u;
int g_map_last_error = 0;   /* [ADD] M38 诊断：3=PD池耗尽 4=长度溢出 5=PDPT池耗尽 */   /* [ADD] M38 诊断：1=超出低512GB 2=无PML4 3=PD池耗尽 */

static void invlpg_one(uint64_t va)
{
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

int paging_map_2mb_range(uint64_t phys, uint64_t bytes)
{
    return paging_map_2mb_range_type(phys, bytes, 0);
}

/* [ADD] M34：帧缓冲专用映射，把这一段设成 write-combining（PAT 索引 4）。
 * 为什么必须：真机 2880x1800x32 一屏约 20MB，滚一次屏就要拷 20MB。按默认 UC 走，
 * 每次写都是一次慢速总线事务，实测每个字都要等，打一次 help 能卡十几秒；
 * 设成 WC 之后 CPU 把连续写合并成突发，差几十倍。
 * 做法：IA32_PAT 的 PA4 从默认 WB 改成 WC(1)，再给 2MB 大页置 PAT 位（bit 12）。
 */
#define MSR_IA32_PAT 0x277ull
#define PAGE_PAT      (1ull << 12)

static void enable_pat_wc4(void)
{
    uint32_t a, b, c, d;
    uint32_t lo, hi;

    /* 先确认 CPU 支持 PAT（CPUID.01H:EDX[16]），否则 wrmsr 0x277 会 #GP */
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
    if ((d & (1u << 16)) == 0u) {
        return;
    }
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"((uint32_t)MSR_IA32_PAT));
    /* PA4 的编码在 bit 35:32 ， 也就是 EDX 的低 4 位，不是 EAX！
     * 默认 PA4 是 0（WB），改成 1 就是 WC。 */
    hi = (hi & ~0x0000000Fu) | 0x1u;
    __asm__ volatile("wrmsr" : : "a"(lo), "d"(hi), "c"((uint32_t)MSR_IA32_PAT));
}

int paging_map_2mb_range_type(uint64_t phys, uint64_t bytes, int wc)
{
    uint64_t start = phys & ~(PAGE_2MB - 1ull);
    uint64_t end = phys + bytes - 1ull;
    uint64_t addr;

    if (bytes == 0ull) {
        return 1;
    }
    g_map_last_error = 0;
    /* 溢出保护：phys + bytes 越过 2^64 就直接拒绝 */
    if (end < start) {
        g_map_last_error = 4;
        return 0;
    }

    if (wc) {
        enable_pat_wc4();
    }

    /* [ADD] M38：不再限制在 PML4[0]（低 512GB）。真机 NVMe 的 64 位 BAR
     * 常被固件放到 4GB 以上很远的地方（QEMU/OVMF 给到 48GB，笔记本上更高），
     * 所以按 PML4 索引分配 PDPT，任何 64 位物理地址都能恒等映射。 */
    for (addr = start; ; addr += PAGE_2MB) {
        uint32_t i4 = (uint32_t)((addr >> 39) & 511ull);
        uint32_t i3 = (uint32_t)((addr >> 30) & 511ull);
        uint32_t i2 = (uint32_t)((addr >> 21) & 511ull);
        uint64_t *pdpt_ptr;
        uint64_t *pd_ptr;

        if ((pml4[i4] & PAGE_PRESENT) == 0ull) {
            if (pdpt_pool_used >= MAP_PDPT_POOL) {
                g_map_last_error = 5;
                return 0;
            }
            pdpt_ptr = pdpt_pool[pdpt_pool_used++];
            zero_table(pdpt_ptr);
            pml4[i4] = (uint64_t)(uintptr_t)pdpt_ptr | PAGE_PRESENT | PAGE_WRITABLE;
        } else {
            pdpt_ptr = (uint64_t *)(uintptr_t)(pml4[i4] & PHYS_ADDR_MASK);
        }

        if ((pdpt_ptr[i3] & PAGE_PRESENT) == 0ull) {
            if (pd_pool_used >= MAP_PD_POOL) {
                g_map_last_error = 3;
                return 0;
            }
            pd_ptr = pd_pool[pd_pool_used++];
            zero_table(pd_ptr);
            pdpt_ptr[i3] = (uint64_t)(uintptr_t)pd_ptr | PAGE_PRESENT | PAGE_WRITABLE;
        }
        pd_ptr = (uint64_t *)(uintptr_t)(pdpt_ptr[i3] & PHYS_ADDR_MASK);

        /* 已映射过的页也要允许"改内存类型"：wc=1 时补 PAT 位，wc=0 时摘掉，
         * 否则 wc off 关不掉（旧项带 PAT，新项又被 !present 挡住）。 */
        {
            uint64_t want_pat = wc ? PAGE_PAT : 0ull;
            if ((pd_ptr[i2] & PAGE_PRESENT) == 0ull ||
                (pd_ptr[i2] & PAGE_PAT) != want_pat) {
                uint64_t flags = PAGE_PRESENT | PAGE_WRITABLE | PAGE_HUGE | want_pat;
                pd_ptr[i2] = (addr & ~(PAGE_2MB - 1ull)) | flags;
            }
        }
        invlpg_one(addr);
        if (addr >= end) {
            break;
        }
        if (addr >= (0xFFFFFFFFFFFFFFFFull - PAGE_2MB)) {
            break;
        }
    }
    return 1;
}

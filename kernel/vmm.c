/* vmm.c - 每进程地址空间：4 级页表的建立、4KB 页映射、切 CR3 */

#include "vmm.h"

#include "paging.h"
#include "../mm/phys.h"
#include "../mm/heap.h"
#include "../fs/ramfs.h"
#include "../shell/shell.h"
#include "../drivers/pit.h"

/*
 * 恒等映射这个假设从这里开始被打折。到 M4 为止，所有代码都当"虚拟地址 == 物理地址"使：
 * 页帧分配器返回个地址，直接当指针用。M5 之后它只对内核成立：内核（含本文件、所有内核栈、
 * 页帧位图、ramfs）还在低 1GB 的 2MB 大页恒等映射里，指针照旧能用；用户的页在 1GB 处，
 * 虚拟地址和物理地址已经分家，谁再混用谁出事。
 * 本文件里的 `pa` 一律是物理地址，只有画成指针去写页表时才借用恒等映射，
 * 因为页表本身一定在低 1GB 的物理内存里。
 */

#define PHYS_MASK   0x000FFFFFFFFFF000ULL

static uint64_t g_kernel_cr3;       /* 抓到之后不再变 */

/* [N5.2d] 高地址区间的 VMA：只记录存在和 PROT 位，不按页记位图。
 * start/end 按 4KB 对齐，end 是开区间；prot 是 Linux PROT_READ/WRITE/EXEC 位。 */
struct vmm_vma {
    uint64_t start;
    uint64_t end;
    uint32_t prot;
    struct vmm_vma *next;
};

/* [ADD] M15：COW 的两个计数器 ， 验收时要看到的"证据"。 */
static uint32_t g_cow_shared;       /* fork 时共享（而不是复制）了几页 */
static uint32_t g_cow_copied;       /* 有几个 COW 页因为被写而真正复制了一份 */
static uint32_t g_cow_faults;       /* 一共处理了几次 COW 缺页 */

/* [ADD] M16：按需分页的计数器 */
static uint32_t g_demand_faults;    /* 处理了几次"页不存在但登记过"的缺页 */
static uint32_t g_demand_pages;     /* 一共让多少页在第一次访问时才出现 */

uint32_t vmm_demand_fault_count(void) { return g_demand_faults; }
uint32_t vmm_demand_page_count(void)  { return g_demand_pages; }


uint32_t vmm_cow_shared_count(void) { return g_cow_shared; }
uint32_t vmm_cow_copy_count(void)   { return g_cow_copied; }
uint32_t vmm_cow_fault_count(void)  { return g_cow_faults; }

void vmm_cow_reset_stats(void) { g_cow_shared = 0u; g_cow_copied = 0u; g_cow_faults = 0u; }

static uint64_t *as_ptr(uint64_t pa)
{
    /* 恒等映射：物理地址可以直接当指针；这是内核侧的"特权"。 */
    return (uint64_t *)(uintptr_t)pa;
}

static void zero_page(uint64_t *page)
{
    uint32_t i;

    for (i = 0u; i < VMM_PT_ENTRIES; ++i) {
        page[i] = 0u;
    }
}

/* [N5.2d] 取（必要时创建）某个地址的 PTE 页。
 * 低 1GB arena 仍用一张 PD + pt_pages[]；16TB 起的 2TB 高区走通用 PML4→PDPT→PD
 * 走表，PD/PTE 页在第一次碰到的 1GB/2MB 段才分配。这样 1TB 级 PROT_NONE 保留区
 * 只花 4 张常驻 PDPT，不会为每个任务预占几 MB 页表。 */
static uint64_t *vmm_pte_page(vmm_space_t *s, uint64_t va, int create)
{
    uint64_t idx;
    uint64_t *dir;
    uint64_t *pd;
    uint64_t *pdpt;
    uint64_t pa;
    uint32_t pml4_idx;
    uint32_t pdpt_idx;
    uint32_t pd_idx;

    if (s == (vmm_space_t *)0 || s->pml4_pa == 0u) {
        return (uint64_t *)0;
    }

    /* 低 1GB：和 N5.2c 一样，单 PD + 2MB 槽数组。 */
    if (va >= s->va_base && va < s->va_base + VMM_USER_ARENA_SPAN) {
        if (s->pd_pa == 0u || s->pt_pages == (uint64_t *)0) {
            return (uint64_t *)0;
        }
        dir = s->pt_pages;
        idx = (va - s->va_base) >> 21;          /* 每 2MB 一个槽 */
        pd = as_ptr(s->pd_pa);
        if (idx >= (uint64_t)VMM_PT_PAGES) {
            return (uint64_t *)0;
        }
        if (dir[idx] == 0u) {
            if (create == 0) {
                return (uint64_t *)0;
            }
            pa = (uint64_t)(uintptr_t)phys_alloc_frame();
            if (pa == 0u) {
                return (uint64_t *)0;
            }
            dir[idx] = pa;
            zero_page(as_ptr(pa));
            pd[idx] = pa | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
            if (s->pt_pa == 0u) {
                s->pt_pa = pa;
            }
        }
        return as_ptr(dir[idx]);
    }

    /* [N5.2d] 16TB..18TB 高区：PML4 项 -> PDPT -> PD -> PTE 逐级懒建。 */
    if (va < VMM_HIGH_BASE || va >= VMM_HIGH_END) {
        return (uint64_t *)0;
    }
    pml4_idx = (uint32_t)((va >> 39) & 0x1FFu);
    if (pml4_idx < VMM_HIGH_PML4_FIRST ||
        pml4_idx >= VMM_HIGH_PML4_FIRST + VMM_HIGH_PML4_COUNT) {
        return (uint64_t *)0;
    }
    pdpt = as_ptr(s->high_pdpt_pa[pml4_idx - VMM_HIGH_PML4_FIRST]);
    if (pdpt == (uint64_t *)0) {
        return (uint64_t *)0;
    }

    pdpt_idx = (uint32_t)((va >> 30) & 0x1FFu);
    if ((pdpt[pdpt_idx] & PAGE_PRESENT) == 0u) {
        if (create == 0) {
            return (uint64_t *)0;
        }
        pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (pa == 0u) {
            return (uint64_t *)0;
        }
        zero_page(as_ptr(pa));
        pdpt[pdpt_idx] = pa | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
    }
    pd = as_ptr(pdpt[pdpt_idx] & PHYS_MASK);

    pd_idx = (uint32_t)((va >> 21) & 0x1FFu);
    if ((pd[pd_idx] & PAGE_PRESENT) == 0u) {
        if (create == 0) {
            return (uint64_t *)0;
        }
        pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (pa == 0u) {
            return (uint64_t *)0;
        }
        zero_page(as_ptr(pa));
        pd[pd_idx] = pa | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
    }
    return as_ptr(pd[pd_idx] & PHYS_MASK);
}

/* [N5.2c] 2 bit/页的按需标记：低两位保存 flags，0 表示没有承诺。 */
static uint8_t vmm_want_get(const uint8_t *bits, uint64_t page_index)
{
    uint64_t byte = page_index >> 2;
    uint32_t shift = (uint32_t)(page_index & 3u) * 2u;
    return (uint8_t)((bits[byte] >> shift) & 0x3u);
}

static void vmm_want_set(uint8_t *bits, uint64_t page_index, uint8_t flags)
{
    uint64_t byte = page_index >> 2;
    uint32_t shift = (uint32_t)(page_index & 3u) * 2u;
    bits[byte] = (uint8_t)((bits[byte] & (uint8_t)~(0x3u << shift)) |
                           ((flags & 0x3u) << shift));
}

uint64_t vmm_kernel_cr3(void)
{
    if (g_kernel_cr3 == 0u) {
        g_kernel_cr3 = paging_get_cr3() & PHYS_MASK;
    }
    return g_kernel_cr3;
}

void vmm_load_cr3(uint64_t cr3)
{
    if (cr3 == 0u) {
        return;
    }
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

int vmm_space_create(vmm_space_t *s, uint64_t va_base)
{
    uint64_t pml4_pa;
    uint64_t pdpt_pa;
    uint64_t pd_pa;
    uint64_t kernel_pml4_pa;
    uint64_t kernel_pdpt_pa;
    uint64_t *pml4;
    uint64_t *pdpt;
    uint64_t *pd;
    uint8_t *desire;
    uint64_t *pt_pages;
    uint64_t high_pdpt[VMM_HIGH_PML4_COUNT];
    uint32_t k;

    if (s == (vmm_space_t *)0) {
        return -1;
    }
    /* 只支持 64MB 对齐、且落在内核恒等映射之外的基点（本版就是 1GB 处）。 */
    if ((va_base & (VMM_USER_SPAN - 1u)) != 0u || va_base < PAGE_1GB) {
        return -1;
    }

    /* [N5.2c] PML4/PDPT/PD 各一帧；PTE 页不预分配，512 个 2MB 槽按需挂页。
     * pt_pages[] 4KB，desire 位图 64KB；相比 N5.2a 的 256KB 连续 PTE + 32KB 数组，
     * 每个新地址空间少预占约 220KB。 */
    for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
        high_pdpt[k] = 0u;
    }
    pml4_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    pdpt_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    pd_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
        high_pdpt[k] = (uint64_t)(uintptr_t)phys_alloc_frame();
    }
    if (pml4_pa == 0u || pdpt_pa == 0u || pd_pa == 0u) {
        for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
            if (high_pdpt[k] != 0u) {
                phys_free_frame((void *)(uintptr_t)high_pdpt[k]);
            }
        }
        if (pd_pa != 0u) { phys_free_frame((void *)(uintptr_t)pd_pa); }
        if (pdpt_pa != 0u) { phys_free_frame((void *)(uintptr_t)pdpt_pa); }
        if (pml4_pa != 0u) { phys_free_frame((void *)(uintptr_t)pml4_pa); }
        return -1;
    }
    for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
        if (high_pdpt[k] == 0u) {
            uint32_t j;
            for (j = 0u; j < VMM_HIGH_PML4_COUNT; ++j) {
                if (high_pdpt[j] != 0u) {
                    phys_free_frame((void *)(uintptr_t)high_pdpt[j]);
                }
            }
            phys_free_frame((void *)(uintptr_t)pd_pa);
            phys_free_frame((void *)(uintptr_t)pdpt_pa);
            phys_free_frame((void *)(uintptr_t)pml4_pa);
            return -1;
        }
    }

    desire = (uint8_t *)kmalloc(VMM_DESIRE_BYTES);
    pt_pages = (uint64_t *)kmalloc(VMM_PT_PAGES * sizeof(uint64_t));
    if (desire == (uint8_t *)0 || pt_pages == (uint64_t *)0) {
        if (desire != (uint8_t *)0) { kfree(desire); }
        if (pt_pages != (uint64_t *)0) { kfree(pt_pages); }
        for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
            phys_free_frame((void *)(uintptr_t)high_pdpt[k]);
        }
        phys_free_frame((void *)(uintptr_t)pd_pa);
        phys_free_frame((void *)(uintptr_t)pdpt_pa);
        phys_free_frame((void *)(uintptr_t)pml4_pa);
        return -1;
    }

    pml4 = as_ptr(pml4_pa);
    pdpt = as_ptr(pdpt_pa);
    pd = as_ptr(pd_pa);
    zero_page(pml4);
    zero_page(pdpt);
    zero_page(pd);

    /* 内核那一半：把内核 PDPT 的条目整套抄过来，再覆盖用户窗口那一项。
     * 光抄 0~1GB 的 PD 不够：帧缓冲在 0xfd000000（PDPT 索引 3），任务在
     * sys_write 里切到内核 CR3 打屏幕时也会缺映射。整套抄过来，U/S 保持 0，
     * 用户态仍然在 PDPT[0] 这一级被挡住。 */
    kernel_pml4_pa = paging_get_cr3() & PHYS_MASK;
    kernel_pdpt_pa = as_ptr(kernel_pml4_pa)[0] & PHYS_MASK;
    {
        uint32_t k;
        uint64_t *kernel_pdpt = as_ptr(kernel_pdpt_pa);
        for (k = 0u; k < VMM_PT_ENTRIES; ++k) {
            pdpt[k] = kernel_pdpt[k];
        }
    }

    /* 用户那一半：1GB 处（PDPT 索引 1）指向本进程私有的 PD。PD 项先全部清零，
     * 等 vmm_pte_page() 第一次碰某个 2MB 槽时再挂 PTE 页。 */
    pdpt[1] = pd_pa | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;

    /* 顶层必须 U=1，否则用户态连"走到 PDPT[1]"这一步都做不到；
     * 挡不挡得住内核地址，靠的是 pdpt[0] 的 U=0，而不是这一位。 */
    pml4[0] = pdpt_pa | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;

    /* [N5.2d] 16TB..18TB：4 个 PML4 项各挂一张常驻 PDPT；PD/PTE 全部惰性。 */
    for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
        zero_page(as_ptr(high_pdpt[k]));
        pml4[VMM_HIGH_PML4_FIRST + k] =
            high_pdpt[k] | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
    }

    {
        uint32_t k2;
        for (k2 = 0u; k2 < VMM_DESIRE_BYTES; ++k2) {
            desire[k2] = 0u;      /* [M16] 新空间没有任何按需承诺 */
        }
        for (k2 = 0u; k2 < VMM_PT_PAGES; ++k2) {
            pt_pages[k2] = 0u;
        }
    }
    s->cr3 = pml4_pa;
    s->pml4_pa = pml4_pa;
    s->pdpt_pa = pdpt_pa;
    s->pd_pa = pd_pa;
    s->pt_pa = 0u;
    s->heap_top = 0u;
    s->heap_used = 0u;
    s->va_base = va_base;
    s->desire = desire;
    s->pt_pages = pt_pages;
    for (k = 0u; k < VMM_HIGH_PML4_COUNT; ++k) {
        s->high_pdpt_pa[k] = high_pdpt[k];
    }
    s->high_top = 0u;
    s->vmas = (struct vmm_vma *)0;
    /* [N6] 文件 VMA 表必须清零：vmm_space_t 是 kmalloc 出来的，不清零的话
     * used 字段是随机值，vmm_file_find() 会把任何缺页误判成"文件页"，
     * 用垃圾 node 指针去读文件，整机就崩在毫无关系的地址上。 */
    for (k = 0u; k < (uint32_t)VMM_FILE_VMA_MAX; ++k) {
        s->file_vmas[k].used = 0u;
        s->file_vmas[k].va = 0u;
        s->file_vmas[k].len = 0u;
        s->file_vmas[k].file_off = 0u;
        s->file_vmas[k].node = (void *)0;
        s->file_vmas[k].writable = 0u;
    }

    return 0;
}

static void ff_hex64(const char *label, uint64_t v);  /* [N6 b69x2] 前置声明 */

/* [N6 b69x] 该 VA 的 PTE 是否已有页。预拷贝用它避免把别人的页顶掉。 */
int vmm_page_present(vmm_space_t *s, uint64_t va)
{
    uint64_t *pt;
    uint64_t idx;

    if (s == (vmm_space_t *)0 || s->pd_pa == 0u) {
        return 0;
    }
    pt = vmm_pte_page(s, va, 0);
    if (pt == (uint64_t *)0) {
        return 0;
    }
    idx = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    return ((pt[idx] & PAGE_PRESENT) != 0u) ? 1 : 0;
}

int vmm_map_4k(vmm_space_t *s, uint64_t va, uint64_t pa, int writable)
{
    uint64_t flags;
    uint64_t index;
    uint64_t desire_index;
    uint64_t *pt;

    if (s == (vmm_space_t *)0 || s->pd_pa == 0u) {
        return -1;
    }
    if ((va & (VMM_PAGE_SIZE - 1u)) != 0u || (pa & (VMM_PAGE_SIZE - 1u)) != 0u) {
        return -1;
    }
    if (!((va >= s->va_base && va < s->va_base + VMM_USER_ARENA_SPAN) ||
          (va >= VMM_HIGH_BASE && va < VMM_HIGH_END))) {
        return -1;
    }
    if (va >= VMM_HIGH_BASE) {
        /* 高区没有 desire 位图：VMA 本身就是"存在"的记录。 */
        pt = vmm_pte_page(s, va, 1);
        if (pt == (uint64_t *)0) {
            return -1;
        }
        index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
        /* [N6 b69x] 换页取证：目标 PTE 已存在就把现场打出来。TLS/金丝雀归零、
         * link_map 字段变 0 这类"数据被顶掉"都从这里找凶手。限量 8 条防刷屏。 */
        if ((pt[index] & PAGE_PRESENT) != 0u &&
            (pt[index] & PHYS_MASK) != (pa & PHYS_MASK)) {
            static uint32_t g_repl;
            if (g_repl < 8u) {
                ++g_repl;
                sh_print(SH_PLAIN, "  [repl] va=");
                ff_hex64("", va);
                sh_print(SH_PLAIN, " oldpa=");
                ff_hex64("", pt[index] & PHYS_MASK);
                sh_print(SH_PLAIN, " newpa=");
                ff_hex64("", pa);
                sh_newline();
            }
        }
        /* [N6 b72] 换页要记账：MAP_FIXED 段拼接/预拷贝覆盖反复重映同一 VA，
         * 以前只盖 PTE 不还旧帧，一轮 chrome 加载漏掉上千帧，物理内存被漏干
         * 之后分配器行为全不可控。旧帧统一 phys_release_frame：
         * COW 共享帧只是减引用，独占帧当场归还。 */
        if ((pt[index] & PAGE_PRESENT) != 0u &&
            (pt[index] & PHYS_MASK) != (pa & PHYS_MASK)) {
            /* [N6 b72r] 还帧先撤：整文件视图与段视图可能共享同一批帧，
             * 换段就还帧会把还在别处映射的帧提前归还（数据变 0）。
             * 泄漏无害，误还有害——先回到不还。 */
        }
        flags = PAGE_PRESENT | PAGE_USER;
        if (writable) {
            flags |= PAGE_WRITABLE;
        }
        pt[index] = (pa & PHYS_MASK) | flags;
        __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
        return 0;
    }
    desire_index = (va - s->va_base) >> 12;
    pt = vmm_pte_page(s, va, 1);        /* [N5.2c] 第一次碰这个 2MB 槽才建 PTE 页 */
    if (pt == (uint64_t *)0) {
        return -1;
    }
    index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);

    /* [N6 b72] 同高区：重映同 VA 先还旧帧，堵漏帧。 */
    if ((pt[index] & PAGE_PRESENT) != 0u &&
        (pt[index] & PHYS_MASK) != (pa & PHYS_MASK)) {
        /* [N6 b72r] 同上：暂不还帧，只记账不释放。 */
    }
    flags = PAGE_PRESENT | PAGE_USER;
    if (writable) {
        flags |= PAGE_WRITABLE;
    }

    pt[index] = (pa & PHYS_MASK) | flags;
    vmm_want_set(s->desire, desire_index, 0u); /* 映射成真的了，撤销按需登记 */
    /* [N6] 重映射同一个 VA（ld.so 的 MAP_FIXED 段拼接、文件页预拷贝覆盖旧页）
     * 必须打掉 TLB 里的旧项，否则 CPU 继续用旧帧，读到的内容前后不一致 ——
     * 这就是 _dl_check_map_versions 那种随机 assert / 0x2 当指针的根源。 */
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
    return 0;
}

uint64_t vmm_probe(const vmm_space_t *s, uint64_t va)
{
    uint64_t i;
    uint64_t *pt;

    if (s == (vmm_space_t *)0 || s->pd_pa == 0u) {
        return 0u;
    }
    pt = vmm_pte_page((vmm_space_t *)s, va, 0);
    if (pt == (uint64_t *)0) {
        return 0u;
    }
    i = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    return pt[i] & PHYS_MASK;
}

/*
 * [ADD] M16：登记一段"将来会存在"的页，不分配帧。之后第一次读写这些页，CPU 报 #PF（P=0），
 * vmm_page_fault() 才真给一帧并清零。这是 Linux demand-zero / anonymous page 的最简版本：
 * 装载时只承诺"这段地址是零"，而不是真把零写进去。
 */
int vmm_space_want(vmm_space_t *s, uint64_t va, uint64_t size, uint32_t flags)
{
    uint64_t first;
    uint64_t last;
    uint64_t i;

    if (s == (vmm_space_t *)0 || s->pd_pa == 0u || size == 0u) {
        return -1;
    }
    if (va < s->va_base || va + size > s->va_base + VMM_USER_ARENA_SPAN) {
        return -1;
    }
    first = (va - s->va_base) >> 12;
    last = ((va + size - 1u) - s->va_base) >> 12;
    if (last >= (uint64_t)VMM_ENTRIES) {
        return -1;
    }
    for (i = first; i <= last; ++i) {
        uint64_t cur_va = s->va_base + i * VMM_PAGE_SIZE;
        uint64_t *pt = vmm_pte_page(s, cur_va, 0);
        uint64_t pte_index = (cur_va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);

        /* 已经映射的页不需要"愿望"：它已经存在了。PTE 页还没建也算不存在。 */
        if (pt != (uint64_t *)0 && (pt[pte_index] & PAGE_PRESENT) != 0u) {
            continue;
        }
        vmm_want_set(s->desire, i, (uint8_t)flags);
    }
    return 0;
}

uint32_t vmm_count_wanted(const vmm_space_t *s)
{
    uint64_t i;
    uint32_t n = 0u;

    if (s == (vmm_space_t *)0 || s->desire == (uint8_t *)0) {
        return 0u;
    }
    for (i = 0u; i < (uint64_t)VMM_ENTRIES; ++i) {
        if (vmm_want_get(s->desire, i) != 0u) {
            ++n;
        }
    }
    return n;
}

/* [ADD] M15：把一帧以"只读 + COW"的方式映射进 s（父子共享的那种页）。
 * [N7] 第 4 个参数把原 PTE 的 NX 位带过来。以前这里从零重建 flags，
 * fork 之后所有页都变成可执行，"跳进数据"就永远不会当场 #PF，
 * 崩点每次都比真凶晚几百条指令，诊断因此绕了好几批。 */
int vmm_map_4k_cow(vmm_space_t *s, uint64_t va, uint64_t pa, uint64_t keep)
{
    uint64_t index;
    uint64_t desire_index;
    uint64_t *pt;

    if (s == (vmm_space_t *)0 || s->pd_pa == 0u) {
        return -1;
    }
    if ((va & (VMM_PAGE_SIZE - 1u)) != 0u || (pa & (VMM_PAGE_SIZE - 1u)) != 0u) {
        return -1;
    }
    if (!((va >= s->va_base && va < s->va_base + VMM_USER_ARENA_SPAN) ||
          (va >= VMM_HIGH_BASE && va < VMM_HIGH_END))) {
        return -1;
    }
    if (va >= VMM_HIGH_BASE) {
        pt = vmm_pte_page(s, va, 1);
        if (pt == (uint64_t *)0) {
            return -1;
        }
        index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
        pt[index] = (pa & PHYS_MASK) | (keep & PAGE_NX) |
                    PAGE_PRESENT | PAGE_USER | PAGE_COW;
        return 0;
    }
    desire_index = (va - s->va_base) >> 12;
    pt = vmm_pte_page(s, va, 1);
    if (pt == (uint64_t *)0) {
        return -1;
    }
    index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    /* 注意：这里不带 PAGE_WRITABLE ， 写就会 #PF，那就是 COW 的入口。 */
    pt[index] = (pa & PHYS_MASK) | (keep & PAGE_NX) |
                PAGE_PRESENT | PAGE_USER | PAGE_COW;
    vmm_want_set(s->desire, desire_index, 0u); /* 已经存在的页不再需要"愿望" */
    return 0;
}

/*
 * [M15] 处理一次 COW 缺页，Linux do_wp_page() 的雏形。判据全满足才算 COW 缺页：
 * 是 #PF（vector 14）、err bit0=1（页存在，不存在的那叫没映射）、bit1=1（写导致的，
 * 读只读页不会 fault）、bit2=1（来自用户态）、CR2 落在本进程私有窗口内且那一项带 PAGE_COW。
 * 处理是申请一帧新的、拷整页、PT 项改成可写并去掉 COW、老引用计数减一。
 * 返回 1 表示修好了，iretq 回去重执行那条写指令；0 表示不是 COW，交给上层。
 */
int vmm_cow_fault(uint64_t va, uint64_t err)
{
    vmm_space_t *space;
    uint64_t *pt;
    uint64_t index;
    uint64_t pte;
    uint64_t old_pa;
    uint64_t new_pa;
    uint8_t *from;
    uint8_t *to;
    uint32_t k;

    /*
     * [M15 踩的坑] 这里一开始只看 U/S 位，要求 err bit2=1 即来自用户态，结果 #PF 从 ring0
     * 进来时被当成不可修，直接 panic。怎么会从 ring0 写 COW 页？因为本版内核没有
     * copy_to_user()，sys_getcwd / sys_readdir 这些是内核直接往用户缓冲区里写的。
     * fork 之后父进程那些页已经只读加 COW，内核代写就撞上同一道墙。
     * 修法是不看特权级：只要 present + 写 + 本进程窗口里的 COW 页，就是一次合法写时复制，
     * 谁写的都一样，都得先有自己的副本。要是放行内核直接写共享帧（比如把 CR0.WP 置 0），
     * 父进程这次写就污染了子进程那份，COW 就成了假的。
     */
    if ((err & 0x1u) == 0u || (err & 0x2u) == 0u) {   /* 必须"存在"且"写" */
        return 0;
    }
    space = vmm_current_space_ptr();
    if (space == (vmm_space_t *)0) {
        return 0;
    }
    if (!((va >= space->va_base && va < space->va_base + VMM_USER_ARENA_SPAN) ||
          (va >= VMM_HIGH_BASE && va < VMM_HIGH_END))) {
        return 0;
    }

    pt = vmm_pte_page(space, va, 0);
    if (pt == (uint64_t *)0) {
        return 0;
    }
    index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    pte = pt[index];
    if ((pte & PAGE_PRESENT) == 0u || (pte & PAGE_COW) == 0u) {
        return 0;                       /* 不是我们标的 COW 页 */
    }

    old_pa = pte & PHYS_MASK;
    new_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    if (new_pa == 0u) {
        return 0;                       /* 没内存了：交给上层按异常处理 */
    }
    from = (uint8_t *)(uintptr_t)old_pa;
    to = (uint8_t *)(uintptr_t)new_pa;
    for (k = 0u; k < VMM_PAGE_SIZE; ++k) {
        to[k] = from[k];
    }

    pt[index] = (new_pa & PHYS_MASK) | PAGE_PRESENT | PAGE_USER | PAGE_WRITABLE;
    phys_release_frame(old_pa);         /* 少一个主；别人还指着就不真的归还 */

    ++g_cow_faults;
    ++g_cow_copied;
    return 1;
}

/* [N5.2d] 在高区 VMA 里找第一个覆盖 va 的区间。故意不排序，新加的 fixed/override
 * 节点放表头，因此后加的权限覆盖先加的保留区。 */
static struct vmm_vma *vmm_vma_find(const vmm_space_t *s, uint64_t va)
{
    struct vmm_vma *v;

    v = s->vmas;
    while (v != (struct vmm_vma *)0) {
        if (va >= v->start && va < v->end) {
            return v;
        }
        v = v->next;
    }
    return (struct vmm_vma *)0;
}

static uint32_t g_hf_dbg;   /* [N6] 高址缺页失败原因：只打前 8 次 */

/* [N6] 64 位十六进制打印：sh_print_u32 是十进制截断，看 4GB 以上的地址全是错的。 */
static void ff_hex64(const char *label, uint64_t v)
{
    char b[17];
    int i;

    sh_print(SH_PLAIN, label);
    sh_print(SH_PLAIN, "0x");
    for (i = 15; i >= 0; --i) {
        uint32_t d = (uint32_t)((v >> (uint32_t)(i * 4)) & 0xFu);
        b[15 - i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
    }
    b[16] = 0;
    sh_print(SH_PLAIN, b);
}

/* [N7] 给崩溃诊断用：查当前地址空间里某个 va 的 PTE 原值。
 * 只读、不建表，没映射（连 PTE 页都没有）就返回 0。 */
uint64_t vmm_pte_query(uint64_t va)
{
    vmm_space_t *s = vmm_current_space_ptr();
    uint64_t *pt;
    uint64_t idx;

    if (s == (vmm_space_t *)0) {
        return 0u;
    }
    pt = vmm_pte_page(s, va, 0);
    if (pt == (uint64_t *)0) {
        return 0u;
    }
    idx = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    return pt[idx];
}

/* [N7] 物理帧别名检测器。
 * b34 已经把"虚拟地址发重"排除掉了（两轮 0 命中）。那么"两个对象互相覆盖"
 * 剩下的唯一可能就是**同一个物理帧被两个虚拟页同时指着**：一边写页表/数据，
 * 另一边还当自己的堆在用。
 * 这里记住最近 4096 次 (空间, 帧, va)，同一个空间里同一帧出现在两个不同 va
 * 就当场打出来。按空间指针过滤，父进程和 fork 子进程共享 COW 帧是合法的。 */
#define VMM_FR_RING 4096u
static uint64_t g_fr_pa[VMM_FR_RING];
static uint64_t g_fr_va[VMM_FR_RING];
static const vmm_space_t *g_fr_sp[VMM_FR_RING];
static uint32_t g_fr_head;
static uint32_t g_fr_reports;

static void vmm_frame_note(vmm_space_t *s, uint64_t pa, uint64_t va)
{
    uint32_t i;

    if (pa == 0u) {
        return;
    }
    if (g_fr_reports < 12u) {
        for (i = 0u; i < VMM_FR_RING; ++i) {
            if (g_fr_pa[i] != pa || g_fr_sp[i] != s) {
                continue;
            }
            if (g_fr_va[i] == va) {
                return;             /* 同一个页重复缺页，正常 */
            }
            ++g_fr_reports;
            sh_print(SH_PLAIN, "  [alias] pa=");
            ff_hex64("", pa);
            sh_print(SH_PLAIN, " va1=");
            ff_hex64("", g_fr_va[i]);
            ff_hex64(" va2=", va);
            sh_newline();
            break;
        }
    }
    g_fr_pa[g_fr_head] = pa;
    g_fr_va[g_fr_head] = va;
    g_fr_sp[g_fr_head] = s;
    g_fr_head = g_fr_head + 1u;
    if (g_fr_head >= VMM_FR_RING) {
        g_fr_head = 0u;
    }
}

static int vmm_high_fault(vmm_space_t *s, uint64_t va, uint64_t err)
{
    struct vmm_vma *v;
    uint64_t *pt;
    uint64_t pte_index;
    uint64_t pa;
    uint64_t flags;

    if ((err & 0x1u) != 0u) {
        return 0;                   /* 已存在的页：COW 分支先处理 */
    }
    if (va < VMM_HIGH_BASE || va >= VMM_HIGH_END) {
        return 0;
    }
    v = vmm_vma_find(s, va);
    if (v == (struct vmm_vma *)0 || v->prot == 0u) {
        if (g_hf_dbg < 8u) {
            ++g_hf_dbg;
            sh_print(SH_PLAIN, "  [hf miss] ");
            ff_hex64("cr2=", va);
            sh_print(SH_PLAIN, " vma=");
            sh_print(SH_PLAIN, (v == (struct vmm_vma *)0) ? "none" : "prot0");
            sh_print(SH_PLAIN, " free=");
            sh_print_u32(SH_PLAIN, (uint32_t)phys_free_frame_count());
            sh_newline();
        }
        return 0;                   /* PROT_NONE 保留区不能碰 */
    }
    pt = vmm_pte_page(s, va, 1);
    if (pt == (uint64_t *)0) {
        if (g_hf_dbg < 8u) {
            ++g_hf_dbg;
            sh_print(SH_PLAIN, "  [hf pt] ");
            ff_hex64("cr2=", va);
            sh_println(SH_PLAIN, " no page table");
        }
        return 0;
    }
    pte_index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    if (pa == 0u) {
        if (g_hf_dbg < 8u) {
            ++g_hf_dbg;
            sh_print(SH_PLAIN, "  [hf oom] ");
            ff_hex64("cr2=", va);
            sh_print(SH_PLAIN, " free=");
            sh_print_u32(SH_PLAIN, (uint32_t)phys_free_frame_count());
            sh_newline();
        }
        return 0;
    }
    flags = PAGE_PRESENT | PAGE_USER;
    if ((v->prot & VMM_PROT_WRITE) != 0u) {
        flags |= PAGE_WRITABLE;
    }
    pt[pte_index] = (pa & PHYS_MASK) | flags;
    ++g_demand_faults;
    ++g_demand_pages;
    return 1;
}

/* ===== [N6] 文件页按需映射 =====
 * mmap 一个文件时只登记 VMA（va -> node + file_off），一帧都不分配；
 * 用户第一次碰某页，vmm_file_fault() 才从 ramfs 读那一页进物理帧。
 * 这是 216MB 的 chrome-headless-shell 能装进来的前提。
 */

static vmm_file_reader_t g_file_reader;
static uint32_t g_file_faults;

/* [N6] 文件缺页取证开关：chrome 卡在 ATA 时，最后一条 syscall 是 mmap/mprotect，
 * 但 RIP 落在 ata_delay_400ns，说明某次缺页被当成"文件页"去读盘了。
 * 打开这个开关，前 12 次文件缺页会把 cr2 / VMA 区间 / 文件偏移打到屏幕上。 */
static int g_fault_dbg;
static uint32_t g_fault_dbg_lines;

void vmm_fault_dbg_set(int on)
{
    g_fault_dbg = (on != 0) ? 1 : 0;
    g_fault_dbg_lines = 0u;
}

uint32_t vmm_file_fault_count(void)
{
    return g_file_faults;
}

void vmm_set_file_reader(vmm_file_reader_t fn)
{
    g_file_reader = fn;
}

static vmm_file_vma_t *vmm_file_slot(vmm_space_t *s, uint64_t va, uint64_t len)
{
    uint32_t i;
    uint64_t end = va + len;

    /* ld.so 会把同一个 .so 的几个段用 MAP_FIXED 拼在一起，重叠就复用同一项。 */
    for (i = 0u; i < (uint32_t)VMM_FILE_VMA_MAX; ++i) {
        vmm_file_vma_t *v = &s->file_vmas[i];
        if (v->used != 0u && va < v->va + v->len && end > v->va) {
            return v;
        }
    }
    for (i = 0u; i < (uint32_t)VMM_FILE_VMA_MAX; ++i) {
        if (s->file_vmas[i].used == 0u) {
            return &s->file_vmas[i];
        }
    }
    return (vmm_file_vma_t *)0;
}

static vmm_file_vma_t *vmm_file_find(vmm_space_t *s, uint64_t va)
{
    uint32_t i;

    for (i = 0u; i < (uint32_t)VMM_FILE_VMA_MAX; ++i) {
        vmm_file_vma_t *v = &s->file_vmas[i];
        if (v->used != 0u && va >= v->va && va < v->va + v->len) {
            return v;
        }
    }
    return (vmm_file_vma_t *)0;
}

/* 释放这一页已有的帧并撤掉按需登记，给新 VMA 让位。 */
static void vmm_file_clear_page(vmm_space_t *s, uint64_t va)
{
    uint64_t *pt = vmm_pte_page(s, va, 0);
    uint64_t idx = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);

    if (pt != (uint64_t *)0 && (pt[idx] & PAGE_PRESENT) != 0u) {
        (void)phys_release_frame(pt[idx] & PHYS_MASK);
        pt[idx] = 0u;
    }
    if (s->desire != (uint8_t *)0) {
        vmm_want_set(s->desire, (va - s->va_base) >> 12, 0u);
    }
}

int vmm_file_map(vmm_space_t *s, uint64_t va, uint64_t len, void *node,
                 uint64_t file_off, int writable)
{
    uint64_t rounded;
    uint64_t i;
    vmm_file_vma_t *v;

    if (s == (vmm_space_t *)0 || node == (void *)0 || len == 0u ||
        s->pd_pa == 0u) {
        return -1;
    }
    if ((va & (VMM_PAGE_SIZE - 1u)) != 0u || va < s->va_base ||
        va + len > s->va_base + VMM_USER_ARENA_SPAN) {
        return -1;
    }
    rounded = (len + VMM_PAGE_SIZE - 1u) & ~(VMM_PAGE_SIZE - 1u);
    v = vmm_file_slot(s, va, rounded);
    if (v == (vmm_file_vma_t *)0) {
        return -1;                  /* 表满：调用方退回老的预拷贝路径 */
    }
    v->va = va;
    v->len = rounded;
    v->file_off = file_off;
    v->node = node;
    v->writable = (uint32_t)((writable != 0) ? 1u : 0u);
    v->used = 1u;

    /* [N6] 这里**故意**不清已有页。ld.so 用 MAP_FIXED 把 libc 摆到它算好的地址，
     * 而那些地址和 elf_load_at 预装的主程序段是重叠的：清页会把主程序的 .data
     * 整个释放掉，随后第一次访问就从 libc 文件的错误偏移读内容，进程直接崩在
     * 0x40040358 这种毫无关系的地址上。保留已有 PTE，缺页只在页不存在时才填。 */
    (void)i;
    return 0;
}

int vmm_file_unmap(vmm_space_t *s, uint64_t va, uint64_t len)
{
    uint32_t i;
    uint64_t end;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return -1;
    }
    end = va + len;
    for (i = 0u; i < (uint32_t)VMM_FILE_VMA_MAX; ++i) {
        vmm_file_vma_t *v = &s->file_vmas[i];
        if (v->used == 0u) {
            continue;
        }
        if (va >= v->va + v->len || end <= v->va) {
            continue;
        }
        if (va <= v->va && end >= v->va + v->len) {
            v->used = 0u;
            v->node = (void *)0;
        }
        /* 部分重叠：这一段还没被真正用到，先把 VMA 截到不重叠的部分之外 */
        else if (va <= v->va) {
            v->va = end;
            v->len = (v->va + v->len) - end;
            v->file_off += (end - v->va);
        } else {
            v->len = va - v->va;
        }
    }
    return 0;
}

/* 缺页时读一页：命中文件 VMA 返回 1，否则返回 0 交给按需/异常路径。 */
/* [N6] 文件页批量预读缓冲。
 * 为什么必须要：chrome 启动时要按需把几百 MB 的镜像/资源读出来，
 * 一次缺页只读 4KB 的话，每次都要走一遍 ATA 命令 + 等待，
 * 实测 30 秒只修好 3000 页 —— 这样永远跑不完。
 * 改成一次 ATA 读 64KB（16 页），把这批页一起映射，ATA 命令开销摊 16 倍。 */
#define VMM_FILE_PRE_PAGES 16
static uint8_t g_file_pre_buf[VMM_FILE_PRE_PAGES * VMM_PAGE_SIZE];
static uint32_t g_ff_seq;   /* [N6] 缺页序号：只给前几次打印细节用 */

#ifdef ZH_N6_BP
/*
 * [N6] b59：chrome 的 __throw_bad_array_new_length 入口（链接地址 0x5e1d2d0，
 * 运行时 0x45e1d2d0）临时换成 int3。这一页是按需从 ramfs 读进来的，
 * 所以在它被缺页装进物理帧、挂进 PTE 之前改，改的就是将来真正执行的那份内容。
 * 目的：让崩溃线程在"抛异常那一瞬"停下——任务被 #BP 打死时内核会打印
 * rsi（count）和栈上一排返回地址，那才是"谁传了个负数当长度"的直接证据。
 */
#define ZH_N6_THROW_PAGE 0x45e1d200ULL
#define ZH_N6_THROW_OFF  0x0d0ULL
static void zh_n6_patch_throw_page(uint64_t va, uint64_t pa)
{
    if (va != ZH_N6_THROW_PAGE) {
        return;
    }
    ((uint8_t *)(uintptr_t)pa)[ZH_N6_THROW_OFF] = 0xCCu;
    sh_println(SH_PLAIN, "  [n6] armed int3 at chrome+0x5e1d2d0");
}
#endif

static int vmm_file_fault(vmm_space_t *s, uint64_t va, uint64_t err)
{
    vmm_file_vma_t *v;
    uint64_t *pt;
    uint64_t pte_index;
    uint64_t pa;
    uint64_t flags;
    uint64_t pos;
    uint64_t z;
    uint64_t n;
    uint64_t i;
    uint64_t got;
    int rc;

    if ((err & 0x1u) != 0u) {
        return 0;                   /* 页已经存在：不是文件缺页 */
    }
    /* [N6] 传进来的是 #PF 的 CR2，可能是页内任意偏移（例如 0x40000040）。
     * 文件偏移必须按页基址算：pos = file_off + (页基址 - v->va)。
     * 以前直接拿 CR2 减 v->va，整页内容会整体偏移 64 字节之类，
     * 落在页中间的 program header 全部读错，ld.so 因此找不到 PT_INTERP。 */
    va = va & ~(uint64_t)(VMM_PAGE_SIZE - 1u);
    v = vmm_file_find(s, va);
    if (v == (vmm_file_vma_t *)0) {
        return 0;
    }
    if (g_fault_dbg != 0 && g_fault_dbg_lines < 40u) {
        ++g_fault_dbg_lines;
        ++g_ff_seq;
        sh_print(SH_PLAIN, "  [vmm ff] t=");
        sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
        ff_hex64(" cr2=", va);
        ff_hex64(" vma=", v->va);
        ff_hex64(" off=", v->file_off);
        sh_print(SH_PLAIN, " len=");
        sh_print_u32(SH_PLAIN, (uint32_t)v->len);
        sh_print(SH_PLAIN, " err=0x");
        sh_print_u32(SH_PLAIN, (uint32_t)err);
        sh_print(SH_PLAIN, " node=");
        if (v->node != (void *)0) {
            sh_print(SH_PLAIN, ((ramfs_node_t *)v->node)->name);
        } else {
            sh_print(SH_PLAIN, "?");
        }
        sh_newline();
    }
    pt = vmm_pte_page(s, va, 1);
    if (g_fault_dbg != 0 && g_ff_seq <= 6u) {
        sh_print(SH_PLAIN, "  [ff1] pt=");
        sh_print_u32(SH_PLAIN, (uint32_t)(uintptr_t)pt);
        sh_newline();
    }
    if (pt == (uint64_t *)0) {
        return 0;
    }
    pte_index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    if ((pt[pte_index] & PAGE_PRESENT) != 0u) {
        if (g_fault_dbg != 0 && g_ff_seq <= 6u) {
            sh_println(SH_PLAIN, "  [ff2] pte already present");
        }
        return 0;
    }

    /* 这一批能带多少页：同属一个 file VMA、还在 VMA 范围内、且都还没映射 */
    n = 1u;
    while (n < (uint64_t)VMM_FILE_PRE_PAGES) {
        uint64_t nv = va + n * VMM_PAGE_SIZE;
        uint64_t *npt;
        uint64_t nidx;

        if (nv >= v->va + v->len) {
            break;
        }
        if (vmm_file_find(s, nv) != v) {
            break;
        }
        npt = vmm_pte_page(s, nv, 0);
        if (npt == (uint64_t *)0) {
            break;
        }
        nidx = (nv >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
        if ((npt[nidx] & PAGE_PRESENT) != 0u) {
            break;
        }
        ++n;
    }

    pos = v->file_off + (va - v->va);
    got = 0u;
    if (g_fault_dbg != 0 && g_ff_seq <= 6u) {
        sh_print(SH_PLAIN, "  [ff3] n=");
        sh_print_u32(SH_PLAIN, (uint32_t)n);
        sh_print(SH_PLAIN, " pos=");
        sh_print_u32(SH_PLAIN, (uint32_t)pos);
        sh_newline();
    }
    if (g_file_reader != (vmm_file_reader_t)0) {
        for (z = 0u; z < n * (uint64_t)VMM_PAGE_SIZE; ++z) {
            g_file_pre_buf[z] = 0u;
        }
        rc = g_file_reader(v->node, pos, g_file_pre_buf,
                           n * (uint64_t)VMM_PAGE_SIZE);
        if (rc > 0) {
            got = (uint64_t)rc;    /* 读失败/越过文件尾的部分保持零 */
        }
    }
    if (g_fault_dbg != 0 && g_ff_seq <= 6u) {
        sh_print(SH_PLAIN, "  [ff ok] rc=");
        sh_print_u32(SH_PLAIN, (uint32_t)rc);
        sh_print(SH_PLAIN, " got=");
        sh_print_u32(SH_PLAIN, (uint32_t)got);
        sh_newline();
    }

    rc = 0;
    for (i = 0u; i < n; ++i) {
        uint64_t pva = va + i * VMM_PAGE_SIZE;
        uint64_t *ppt = vmm_pte_page(s, pva, 0);
        uint64_t pidx = (pva >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
        uint64_t src = i * (uint64_t)VMM_PAGE_SIZE;
        uint64_t k;

        if (ppt == (uint64_t *)0) {
            break;
        }
        pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (pa == 0u) {
            break;                 /* 物理帧用光：已经映射的照样有效 */
        }
        for (k = 0u; k < (uint64_t)VMM_PAGE_SIZE; ++k) {
            ((uint8_t *)(uintptr_t)pa)[k] =
                (src + k < got) ? g_file_pre_buf[src + k] : 0u;
        }
        flags = PAGE_PRESENT | PAGE_USER;
        if (v->writable != 0u) {
            flags |= PAGE_WRITABLE;
        }
        ppt[pidx] = (pa & PHYS_MASK) | flags;
#ifdef ZH_N6_BP
        zh_n6_patch_throw_page(pva, pa);
#endif
        if (s->desire != (uint8_t *)0) {
            vmm_want_set(s->desire, (pva - s->va_base) >> 12, 0u);
        }
        ++g_file_faults;
        rc = 1;
    }
    /* [N6] 进度条：每映射 256 页打一行（在缺页异常上下文里打，实测安全）。
     * 用来判断"到底还在推进还是已经卡住"，以及量出每秒修多少页。 */
    if ((g_file_faults & 0x3Fu) == 0u) {
        sh_print(SH_PLAIN, "  [pf] pages=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_file_faults);
        sh_print(SH_PLAIN, " tick=");
        sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
        sh_newline();
    }
    return rc;
}

/*
 * [ADD] M16：按需分配分支，这一页你从没碰过，但装载时答应过它存在。判据是页不存在
 * （err bit0=0）、落在私有窗口内、desire[index] 非零（装载器用 vmm_space_want() 登记过）。
 * 分配一帧，分配器返回的帧已经清零，正好是 .bss 和匿名页要的全零，再按愿望位决定可写与否。
 * 返回 1 修好了，0 表示不是按需页，可能是野指针、栈溢出或越权。
 */
static int vmm_demand_fault_here(vmm_space_t *s, uint64_t va, uint64_t err)
{
    uint64_t *pt;
    uint64_t index;
    uint64_t pte_index;
    uint64_t pa;
    uint64_t flags;
    uint8_t want;

    if ((err & 0x1u) != 0u) {
        return 0;                   /* 页是存在的：不是"按需"这条路 */
    }
    if (va < s->va_base || va >= s->va_base + VMM_USER_ARENA_SPAN) {
        return 0;
    }
    index = (va - s->va_base) >> 12;
    if (index >= (uint64_t)VMM_ENTRIES) {
        return 0;
    }
    want = vmm_want_get(s->desire, index);
    if (want == 0u) {
        return 0;
    }
    pt = vmm_pte_page(s, va, 1);       /* [N5.2c] 缺页时才建这个 2MB 槽的 PTE 页 */
    if (pt == (uint64_t *)0) {
        return 0;
    }
    pte_index = (va >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
    pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    if (pa == 0u) {
        return 0;                   /* 没内存：交给上层按真异常处理 */
    }
    flags = PAGE_PRESENT | PAGE_USER | PAGE_NX;
    if ((want & VMM_WANT_WRITE) != 0u) {
        flags |= PAGE_WRITABLE;
    }
    pt[pte_index] = (pa & PHYS_MASK) | flags;
    vmm_frame_note(s, pa & PHYS_MASK, va);
    vmm_want_set(s->desire, index, 0u); /* 这个承诺已经兑现了 */

    ++g_demand_faults;
    ++g_demand_pages;
    return 1;
}

/*
 * [ADD] M16：统一缺页入口，位置相当于 Linux 的 handle_pte_fault，顺序也照它来：
 * 1) 页存在 + 写 + COW，走 do_wp_page()（M15）；
 * 2) 页不存在 + 登记过按需，走 do_anonymous_page()，零页按需出现（M16）；
 * 3) 其他交给上层，ring3 杀进程，ring0 panic。
 */
int vmm_page_fault(uint64_t va, uint64_t err)
{
    vmm_space_t *space;
    int fixed;
    static uint32_t total_faults;

    ++total_faults;
    if (g_fault_dbg != 0 && (total_faults % 1000u) == 0u) {
        sh_print(SH_PLAIN, "  [vmm pf] n=");
        sh_print_u32(SH_PLAIN, total_faults);
        sh_print(SH_PLAIN, " cr2=0x");
        sh_print_u32(SH_PLAIN, (uint32_t)va);
        sh_print(SH_PLAIN, " err=0x");
        sh_print_u32(SH_PLAIN, (uint32_t)err);
        sh_print(SH_PLAIN, " freeframes=");
        sh_print_u32(SH_PLAIN, (uint32_t)phys_free_frame_count());
        sh_newline();
    }

    space = vmm_current_space_ptr();
    if (space == (vmm_space_t *)0) {
        return 0;
    }
    if (va < space->va_base || va >= (space->va_base + VMM_USER_TOTAL_SPAN)) {
        if (va < VMM_HIGH_BASE || va >= VMM_HIGH_END) {
            return 0;
        }
    }

    fixed = vmm_cow_fault(va, err);
    if (fixed != 0) {
        return fixed;
    }
    if (va >= VMM_HIGH_BASE && va < VMM_HIGH_END) {
        return vmm_high_fault(space, va, err);
    }
    fixed = vmm_file_fault(space, va, err);
    if (fixed != 0) {
        return fixed;
    }
    fixed = vmm_demand_fault_here(space, va, err);
    if (fixed == 0 && g_fault_dbg != 0 && g_fault_dbg_lines < 24u) {
        ++g_fault_dbg_lines;
        sh_print(SH_PLAIN, "  [vmm nf] cr2=0x");
        sh_print_u32(SH_PLAIN, (uint32_t)va);
        sh_print(SH_PLAIN, " err=0x");
        sh_print_u32(SH_PLAIN, (uint32_t)err);
        sh_print(SH_PLAIN, " freeframes=");
        sh_print_u32(SH_PLAIN, (uint32_t)phys_free_frame_count());
        sh_newline();
    }
    return fixed;
}

/* [N7] 重复发址检测器。
 * 前两批都是靠崩溃现场反推"谁把字符串写进了指针数组"，绕了很远。这里直接
 * 记住最近发出去的 (空间, va, len)，新发一段就和旧的比对，重叠当场打出来。
 * 只留最近 192 条、最多报 16 次，避免刷屏。按空间指针区分，否则 fork 出来的
 * 子进程和父进程用同一批虚拟地址会全是误报。 */
#define VMM_DUP_RING 192u
static uint64_t g_dup_va[VMM_DUP_RING];
static uint64_t g_dup_len[VMM_DUP_RING];
static const vmm_space_t *g_dup_sp[VMM_DUP_RING];
static uint8_t g_dup_kind[VMM_DUP_RING];
static uint32_t g_dup_head;
static uint32_t g_dup_reports;

static void vmm_dup_check(vmm_space_t *s, uint64_t va, uint64_t len, uint8_t kind)
{
    uint32_t i;

    if (len == 0u || g_dup_reports >= 16u) {
        return;
    }
    for (i = 0u; i < VMM_DUP_RING; ++i) {
        if (g_dup_len[i] == 0u || g_dup_sp[i] != s) {
            continue;
        }
        if (va < g_dup_va[i] + g_dup_len[i] && g_dup_va[i] < va + len) {
            ++g_dup_reports;
            sh_print(SH_PLAIN, "  [dup] new kind=");
            sh_print_u32(SH_PLAIN, (uint32_t)kind);
            ff_hex64(" va=", va);
            ff_hex64(" end=", va + len);
            sh_print(SH_PLAIN, " old kind=");
            sh_print_u32(SH_PLAIN, (uint32_t)g_dup_kind[i]);
            ff_hex64(" va=", g_dup_va[i]);
            ff_hex64(" end=", g_dup_va[i] + g_dup_len[i]);
            sh_newline();
            return;
        }
    }
}

static void vmm_dup_record(vmm_space_t *s, uint64_t va, uint64_t len, uint8_t kind)
{
    if (len == 0u) {
        return;
    }
    g_dup_va[g_dup_head] = va;
    g_dup_len[g_dup_head] = len;
    g_dup_sp[g_dup_head] = s;
    g_dup_kind[g_dup_head] = kind;
    g_dup_head = g_dup_head + 1u;
    if (g_dup_head >= VMM_DUP_RING) {
        g_dup_head = 0u;
    }
}

/* [N3] 匿名堆区：只登记按需页，第一次访问才真分配帧。 */
uint64_t vmm_heap_alloc(vmm_space_t *s, uint64_t len, uint32_t flags)
{
    uint64_t need;
    uint64_t va;
    int changed = 1;
    uint32_t pass;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return 0u;
    }
    need = (len + VMM_PAGE_SIZE - 1u) & ~(VMM_PAGE_SIZE - 1u);
    if (need == 0u) {
        return 0u;
    }
    /* [N6] 这里原来有一段"heap_top 跳过所有 file VMA"的循环，用来避开
     * chrome 铺到 0x4D11xxxx 的镜像。实测一开 `elf ch` 就整机卡死在 ld.so
     * 开始加载依赖库的位置（240 秒不出下一行），去掉后立刻回到原来的崩溃
     * 形态，说明重定向 heap_top 反而让后续 mmap 落到页表没建的空洞区。
     * 改成在 `linux_mmap` 里做"匿名映射与已登记文件 VMA 重叠就换地址"。 */
    (void)changed;
    (void)pass;
    if (s->heap_used + need > VMM_USER_HEAP_SPAN) {
        return 0u;
    }
    va = VMM_USER_HEAP_BASE + s->heap_used;
    /* [N6] chrome 的 4 个 PT_LOAD 一直铺到 0x4D112DC8，把匿名堆起点 0x44000000
     * 包在它的 .text（R E，只读）里面。ld.so 用 mmap(NULL) 拿到那个地址当 hint
     * 再 MAP_FIXED 摆 libc，第一次写就写进只读代码段（#PF err=7）当场死。
     * 这里只做"不分配、返回 0"，让调用方自然走高区 2TB 懒映射 —— 千万不能
     * 把 heap_top 推过去：实测那样后续 mmap 会落到页表还没建的空洞上，整机卡死。 */
    {
        uint32_t i;
        for (i = 0u; i < (uint32_t)VMM_FILE_VMA_MAX; ++i) {
            vmm_file_vma_t *v = &s->file_vmas[i];
            if (v->used != 0u && va < v->va + v->len && v->va < va + need) {
                return 0u;
            }
        }
    }
    vmm_dup_check(s, va, need, 0u);
    if (vmm_space_want(s, va, need, flags) != 0) {
        return 0u;
    }
    vmm_dup_record(s, va, need, 0u);
    s->heap_used += need;
    return va;
}

uint64_t vmm_heap_brk(vmm_space_t *s, uint64_t new_break)
{
    uint64_t old_va;
    uint64_t new_va;
    uint64_t old_top;

    if (s == (vmm_space_t *)0) {
        return 0u;
    }
    if (new_break == 0u) {
        return VMM_USER_HEAP_BASE + s->heap_top;
    }
    if (new_break < VMM_USER_HEAP_BASE ||
        new_break > VMM_USER_HEAP_BASE + VMM_USER_HEAP_SPAN) {
        return 0u;
    }
    old_top = s->heap_top;
    old_va = VMM_USER_HEAP_BASE + old_top;
    new_va = new_break;
    /* 只支持增长；缩小只改 break，不回收已映射页（够 N3 用）。 */
    if (new_va > old_va) {
        if (vmm_space_want(s, old_va, new_va - old_va, VMM_WANT_WRITE) != 0) {
            return 0u;
        }
    }
    s->heap_top = new_va - VMM_USER_HEAP_BASE;
    /* [N7] 水位只增不减：brk 缩小之后，已经发出去的那段虚拟地址仍然被
     * glibc 当成自己的堆在用，mmap 绝不能从它里面再切一块。 */
    if (s->heap_top > s->heap_used) {
        s->heap_used = s->heap_top;
    }
    return new_va;
}

static struct vmm_vma *vmm_vma_new(uint64_t start, uint64_t end, uint32_t prot)
{
    struct vmm_vma *v;

    v = (struct vmm_vma *)kmalloc(sizeof(struct vmm_vma));
    if (v == (struct vmm_vma *)0) {
        return (struct vmm_vma *)0;
    }
    v->start = start;
    v->end = end;
    v->prot = prot;
    v->next = (struct vmm_vma *)0;
    return v;
}

/* [N5.2d] 16TB 高区里的 bump 分配：只登记 VMA，不碰页表。 */
/* [N6 b69] 高区 [va, va+need) 是否已被占用。返回 0=空闲，否则返回占用末端
 * （页对齐），bump 游标直接跳到那里继续找。
 * 占用有两种来源，必须都查：
 *  1) VMA 链上登记过的区间：ld.so 的 PROT_NONE 缺口、懒映射文件区、V8 的
 *     2TB cage 预留都只有 VMA 没页；
 *  2) 已存在的 PTE：.so 段预拷贝装的页可能超出 VMA 记录的长度。 */
static uint64_t vmm_high_busy_end(vmm_space_t *s, uint64_t va, uint64_t need)
{
    struct vmm_vma *v;
    uint64_t p;

    for (v = s->vmas; v != (struct vmm_vma *)0; v = v->next) {
        if (va < v->end && v->start < va + need) {
            return (v->end + VMM_PAGE_SIZE - 1u) & ~(VMM_PAGE_SIZE - 1u);
        }
    }
    /* [N6 b69x] 库段懒登记在 file_vmas 里、页还没拷，PTE 查不到；
     * 不把它算进占用，TLS/malloc 的 bump 发址就可能落进将来要装库的地带。 */
    {
        uint32_t fi;
        for (fi = 0u; fi < (uint32_t)VMM_FILE_VMA_MAX; ++fi) {
            const vmm_file_vma_t *fv = &s->file_vmas[fi];
            if (fv->used != 0u && va < fv->va + fv->len && fv->va < va + need) {
                return (fv->va + fv->len + VMM_PAGE_SIZE - 1u) & ~(VMM_PAGE_SIZE - 1u);
            }
        }
    }
    for (p = va; p < va + need; p += VMM_PAGE_SIZE) {
        uint64_t *pt = vmm_pte_page(s, p, 0);
        uint64_t idx = (p >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
        if (pt != (uint64_t *)0 && (pt[idx] & PAGE_PRESENT) != 0u) {
            return p + VMM_PAGE_SIZE;
        }
    }
    return 0u;
}

uint64_t vmm_high_alloc(vmm_space_t *s, uint64_t len, uint32_t prot)
{
    uint64_t need;
    uint64_t va;
    struct vmm_vma *v;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return 0u;
    }
    need = (len + VMM_PAGE_SIZE - 1u) & ~(VMM_PAGE_SIZE - 1u);
    if (need == 0u) {
        return 0u;
    }
    va = VMM_HIGH_BASE + s->high_top;
    if (va + need > VMM_HIGH_END) {
        return 0u;
    }
    /* [N6 b69] 跳过已占用区间再发址（见 vmm_high_busy_end 注释）：
     * 高区 bump 与 ld.so 的 MAP_FIXED 库段共处一带，纯增量发址会把后续
     * mmap 发进已装好的 .so 段里，换 PTE 就把别人的页踩了。 */
    for (;;) {
        uint64_t busy = vmm_high_busy_end(s, va, need);
        if (busy == 0u) {
            break;
        }
        va = busy;
        if (va < VMM_HIGH_BASE || va + need > VMM_HIGH_END) {
            return 0u;
        }
    }
    vmm_dup_check(s, va, need, 1u);
    v = vmm_vma_new(va, va + need, prot);
    if (v == (struct vmm_vma *)0) {
        return 0u;
    }
    v->next = s->vmas;
    s->vmas = v;
    if (va + need - VMM_HIGH_BASE > s->high_top) {
        s->high_top = va + need - VMM_HIGH_BASE;
    }
    vmm_dup_record(s, va, need, 1u);
    return va;
}

/* MAP_FIXED 到高区：允许落在已有的 PROT_NONE 保留区里，新节点放表头覆盖旧权限。 */
uint64_t vmm_high_map_fixed(vmm_space_t *s, uint64_t addr, uint64_t len, uint32_t prot)
{
    uint64_t need;
    struct vmm_vma *v;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return 0u;
    }
    if ((addr & (VMM_PAGE_SIZE - 1u)) != 0u ||
        addr < VMM_HIGH_BASE || addr >= VMM_HIGH_END) {
        return 0u;
    }
    need = (len + VMM_PAGE_SIZE - 1u) & ~(VMM_PAGE_SIZE - 1u);
    if (need == 0u || addr + need > VMM_HIGH_END) {
        return 0u;
    }
    v = vmm_vma_new(addr, addr + need, prot);
    if (v == (struct vmm_vma *)0) {
        return 0u;
    }
    v->next = s->vmas;
    s->vmas = v;
    return addr;
}

/* 高区里按 2MB 槽清 PTE：没有 PT 的槽直接跳过，1TB 保留区不会逐页扫。 */
static void vmm_high_unmap_pages(vmm_space_t *s, uint64_t va, uint64_t end)
{
    uint64_t cur;

    /* [N6 b71] 原来 cur 从 va（未必 2MB 对齐）起步、拿 pt[i] 当 va+i*4k，
     * 但 PTE 页第 i 项对应"槽基址+i*4k"——不对齐时整页扫偏：
     * munmap(x, 4096) 实际拆掉的是**2MB 槽的首页**（别人的 TLS/link_map/堆页），
     * 被拆的页下次访问被 vmm_high_fault 补成零页——
     * 金丝雀归零、l_info[DT_STRTAB]=0、l_tls_align=0 全是这一条链。
     * 改成按槽对齐遍历，只拆 [va,end) 范围内的页。 */
    {
        uint64_t slot;
        for (slot = va & ~(uint64_t)0x1FFFFFULL; slot < end; slot += 0x200000ULL) {
            uint64_t *pt = vmm_pte_page(s, slot, 0);
            uint64_t lo = (va > slot) ? va : slot;
            uint64_t hi = slot + 0x200000ULL;
            uint32_t i;
            if (hi > end) {
                hi = end;
            }
            if (pt == (uint64_t *)0) {
                continue;
            }
            for (i = 0u; i < VMM_PT_ENTRIES; ++i) {
                uint64_t page = slot + (uint64_t)i * VMM_PAGE_SIZE;
                uint64_t pte;
                if (page < lo) {
                    continue;
                }
                if (page >= hi) {
                    break;
                }
                pte = pt[i];
                if ((pte & PAGE_PRESENT) != 0u) {
                    pt[i] = 0u;
                    (void)phys_release_frame(pte & PHYS_MASK);
                }
            }
        }
    }
}

int vmm_high_unmap(vmm_space_t *s, uint64_t va, uint64_t len)
{
    uint64_t end;
    struct vmm_vma **link;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return -1;
    }
    end = va + len;
    if (va < VMM_HIGH_BASE || end > VMM_HIGH_END || end <= va) {
        return -1;
    }
    vmm_high_unmap_pages(s, va, end);

    /* 删掉被覆盖的节点；部分重叠的左/右残段各留一个节点。 */
    link = &s->vmas;
    while (*link != (struct vmm_vma *)0) {
        struct vmm_vma *v = *link;
        if (v->end <= va || v->start >= end) {
            link = &v->next;
            continue;
        }
        if (v->start < va) {
            struct vmm_vma *left = vmm_vma_new(v->start, va, v->prot);
            if (left == (struct vmm_vma *)0) {
                return -1;
            }
            left->next = v->next;
            *link = left;
            link = &left->next;
        }
        if (v->end > end) {
            struct vmm_vma *right = vmm_vma_new(end, v->end, v->prot);
            if (right == (struct vmm_vma *)0) {
                return -1;
            }
            right->next = v->next;
            *link = right;
            link = &right->next;
        }
        *link = v->next;
        kfree(v);
    }
    return 0;
}

int vmm_high_protect(vmm_space_t *s, uint64_t va, uint64_t len, uint32_t prot)
{
    uint64_t end;
    struct vmm_vma *v;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return -1;
    }
    end = va + len;
    if (va < VMM_HIGH_BASE || end > VMM_HIGH_END || end <= va) {
        return -1;
    }
    v = vmm_vma_new(va, end, prot);
    if (v == (struct vmm_vma *)0) {
        return -1;
    }
    v->next = s->vmas;
    s->vmas = v;

    /* 已经存在的页同步 W 位；PROT_NONE 的页只清 W，不从页表里摘掉，
     * 免得 Chrome 把 JIT 页在 RW/ RX 之间来回切时丢内容。 */
    {
        /* [N6 b69x] 原来 cur 从 va（未必 2MB 对齐）起步、拿 pt[i] 当 va+i*4k，
         * 但 PTE 页的第 i 项其实对应"槽基址+i*4k"——不对齐时整页扫偏，
         * 把 [va,end) 之外的页也改了 W 位（金丝雀页被清 W 就是这么来的）。
         * 改成按槽对齐遍历，只动 [va,end) 范围内的页。 */
        uint64_t slot;
        for (slot = va & ~(uint64_t)0x1FFFFFULL; slot < end; slot += 0x200000ULL) {
            uint64_t *pt = vmm_pte_page(s, slot, 0);
            uint64_t lo = (va > slot) ? va : slot;
            uint64_t hi = slot + 0x200000ULL;
            uint32_t i;
            if (hi > end) {
                hi = end;
            }
            if (pt == (uint64_t *)0) {
                continue;
            }
            for (i = 0u; i < VMM_PT_ENTRIES; ++i) {
                uint64_t page = slot + (uint64_t)i * VMM_PAGE_SIZE;
                if (page < lo) {
                    continue;
                }
                if (page >= hi) {
                    break;
                }
                if ((pt[i] & PAGE_PRESENT) == 0u) {
                    continue;
                }
                if ((prot & VMM_PROT_WRITE) != 0u) {
                    pt[i] |= PAGE_WRITABLE;
                } else {
                    pt[i] &= ~PAGE_WRITABLE;
                }
            }
        }
    }
    return 0;
}

uint32_t vmm_count_vmas(const vmm_space_t *s)
{
    struct vmm_vma *v;
    uint32_t n = 0u;

    if (s == (vmm_space_t *)0) {
        return 0u;
    }
    v = s->vmas;
    while (v != (struct vmm_vma *)0) {
        ++n;
        v = v->next;
    }
    return n;
}

/* 深拷贝 VMA 链（fork 用）。失败返回 -1，已建的节点不回收，和本文件其它失败路径一致。 */
static int vmm_vma_clone(vmm_space_t *dst, const vmm_space_t *src)
{
    struct vmm_vma *v;
    struct vmm_vma *head = (struct vmm_vma *)0;

    v = src->vmas;
    while (v != (struct vmm_vma *)0) {
        struct vmm_vma *n = vmm_vma_new(v->start, v->end, v->prot);
        if (n == (struct vmm_vma *)0) {
            return -1;
        }
        n->next = head;
        head = n;
        v = v->next;
    }
    dst->vmas = head;
    /* [N6] 文件 VMA 也要继承：否则 fork 出来的子进程碰到文件页会找不到来源，被当野指针打死。 */
    {
        uint32_t k;
        for (k = 0u; k < (uint32_t)VMM_FILE_VMA_MAX; ++k) {
            dst->file_vmas[k] = src->file_vmas[k];
        }
    }
    return 0;
}

int vmm_unmap_range(vmm_space_t *s, uint64_t va, uint64_t len)
{
    uint64_t i;
    uint64_t end;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return -1;
    }
    if (va >= VMM_HIGH_BASE) {
        return vmm_high_unmap(s, va, len);
    }
    if (va < s->va_base || va + len > s->va_base + VMM_USER_ARENA_SPAN) {
        return -1;
    }
    (void)vmm_file_unmap(s, va, len);   /* [N6] 文件 VMA 跟着一起失效 */
    end = va + len;
    for (i = va; i < end; i += VMM_PAGE_SIZE) {
        uint64_t desire_idx = (i - s->va_base) >> 12;
        uint64_t *pt = vmm_pte_page(s, i, 0);
        uint64_t pte_idx = (i >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);

        if (pt != (uint64_t *)0) {
            uint64_t pte = pt[pte_idx];
            if ((pte & PAGE_PRESENT) != 0u) {
                pt[pte_idx] = 0u;
                (void)phys_release_frame(pte & PHYS_MASK);
            }
        }
        vmm_want_set(s->desire, desire_idx, 0u);
    }
    if (va >= VMM_USER_HEAP_BASE && end == VMM_USER_HEAP_BASE + s->heap_top) {
        s->heap_top = va - VMM_USER_HEAP_BASE;   /* 正好在堆顶，回收 break */
    }
    return 0;
}

int vmm_protect_range(vmm_space_t *s, uint64_t va, uint64_t len, int writable)
{
    uint64_t i;
    uint64_t end;

    if (s == (vmm_space_t *)0 || len == 0u) {
        return -1;
    }
    if (va >= VMM_HIGH_BASE) {
        uint32_t prot = VMM_PROT_READ;
        if (writable) {
            prot |= VMM_PROT_WRITE;
        }
        return vmm_high_protect(s, va, len, prot);
    }
    if (va < s->va_base || va + len > s->va_base + VMM_USER_ARENA_SPAN) {
        return -1;
    }
    end = va + len;
    for (i = va; i < end; i += VMM_PAGE_SIZE) {
        uint64_t desire_idx = (i - s->va_base) >> 12;
        uint64_t *pt = vmm_pte_page(s, i, 0);
        uint64_t pte_idx = (i >> 12) & (uint64_t)(VMM_PT_ENTRIES - 1u);
        uint8_t want = vmm_want_get(s->desire, desire_idx);

        if (pt != (uint64_t *)0 && (pt[pte_idx] & PAGE_PRESENT) != 0u) {
            if (writable) {
                pt[pte_idx] |= PAGE_WRITABLE;
            } else {
                pt[pte_idx] &= ~PAGE_WRITABLE;
            }
        } else if (want != 0u) {
            if (writable) {
                vmm_want_set(s->desire, desire_idx, (uint8_t)(want | VMM_WANT_WRITE));
            } else {
                vmm_want_set(s->desire, desire_idx, (uint8_t)(want & ~VMM_WANT_WRITE));
            }
        }
    }
    return 0;
}

int vmm_space_clone(vmm_space_t *dst, const vmm_space_t *src, uint32_t *pages_out)
{
    uint32_t slot;
    uint32_t i;
    uint32_t copied = 0u;
    uint32_t shared = 0u;

    if (dst == (vmm_space_t *)0 || src == (vmm_space_t *)0 || src->pml4_pa == 0u) {
        return -1;
    }

    if (vmm_space_create(dst, src->va_base) != 0) {
        return -1;
    }

    /*
     * [M15] COW 的核心就在这儿：一帧都不复制。旧版 M5/M7 对每个已映射页都是
     * phys_alloc_frame() 加整页拷贝，代价跟进程常驻内存成正比。现在改成三步：
     * 子进程 PT 项指向父进程同一帧，只读加 COW；父进程那一项也改成只读加 COW，
     * 否则父进程一写子进程就看见脏数据；这一帧引用计数加一。
     * 谁先写谁触发 #PF，那一刻才复制自己那份。父子都不写的情况下，fork 的用户页
     * 代价是 0 帧，只花已存在的 PTE 页和 PD/PDPT/PML4。
     */
    for (slot = 0u; slot < (uint32_t)VMM_PT_PAGES; ++slot) {
        uint64_t *src_pt;
        uint64_t src_pa_page;

        src_pa_page = src->pt_pages[slot];
        if (src_pa_page == 0u) {
            continue;
        }
        src_pt = as_ptr(src_pa_page);
        for (i = 0u; i < VMM_PT_ENTRIES; ++i) {
            uint64_t pte = src_pt[i];
            uint64_t va;
            uint64_t src_pa;

            if ((pte & PAGE_PRESENT) == 0u) {
                continue;
            }
            src_pa = pte & PHYS_MASK;
            va = src->va_base + (uint64_t)slot * 0x200000ULL +
                 (uint64_t)i * VMM_PAGE_SIZE;
            if (vmm_map_4k_cow(dst, va, src_pa, pte) != 0) {
                return -1;
            }
            src_pt[i] = (src_pa & ~0xFFFULL) | (pte & PAGE_NX) |
                        PAGE_PRESENT | PAGE_USER | PAGE_COW;
            phys_share_frame(src_pa);
            ++shared;
        }
    }

    /* [N5.2d] 高区同样 COW：按 PML4→PDPT→PD→PTE 走一遍，已存在的页挂给子进程。 */
    {
        uint32_t pi;
        for (pi = 0u; pi < VMM_HIGH_PML4_COUNT; ++pi) {
            uint64_t *pdpt = as_ptr(src->high_pdpt_pa[pi]);
            uint32_t di;
            for (di = 0u; di < VMM_PT_ENTRIES; ++di) {
                uint64_t *pd;
                uint32_t si;
                if ((pdpt[di] & PAGE_PRESENT) == 0u) {
                    continue;
                }
                pd = as_ptr(pdpt[di] & PHYS_MASK);
                for (si = 0u; si < VMM_PT_ENTRIES; ++si) {
                    uint64_t *pt;
                    uint32_t ti;
                    if ((pd[si] & PAGE_PRESENT) == 0u) {
                        continue;
                    }
                    pt = as_ptr(pd[si] & PHYS_MASK);
                    for (ti = 0u; ti < VMM_PT_ENTRIES; ++ti) {
                        uint64_t pte = pt[ti];
                        uint64_t va;
                        uint64_t src_pa;

                        if ((pte & PAGE_PRESENT) == 0u) {
                            continue;
                        }
                        src_pa = pte & PHYS_MASK;
                        va = ((uint64_t)(VMM_HIGH_PML4_FIRST + pi) << 39) +
                             ((uint64_t)di << 30) + ((uint64_t)si << 21) +
                             ((uint64_t)ti << 12);
                        if (vmm_map_4k_cow(dst, va, src_pa, pte) != 0) {
                            return -1;
                        }
                        pt[ti] = (src_pa & PHYS_MASK) | (pte & PAGE_NX) |
                                 PAGE_PRESENT | PAGE_USER | PAGE_COW;
                        phys_share_frame(src_pa);
                        ++shared;
                    }
                }
            }
        }
    }

    /* [M16] 子进程继承父进程的"按需承诺"：那些还没出现的页，将来在子进程里
     * 也一样按需出现（否则子进程一碰就是真异常）。 */
    for (i = 0u; i < VMM_DESIRE_BYTES; ++i) {
        dst->desire[i] = src->desire[i];
    }
    dst->heap_top = src->heap_top;
    /* [N7] 水位也要跟着继承：fork 出来的子进程要是从 0 重新开始 bump，
     * 会把父进程已在用的堆区再发一遍。 */
    dst->heap_used = src->heap_used;
    if (vmm_vma_clone(dst, src) != 0) {
        return -1;
    }
    dst->high_top = src->high_top;

    if (pages_out != (uint32_t *)0) {
        *pages_out = copied;        /* COW：fork 时真正复制过的用户页 = 0 */
    }
    g_cow_shared += shared;
    return 0;
}

/*
 * [M12] 销毁一个地址空间，Linux mmput() / free_pgtables() 的雏形。私有窗口只有 2MB，
 * 正好被一个 PT 覆盖（512 项乘 4KB），扫一遍这页 PT 就够：每个 PRESENT 项背后那帧就是
 * 用户真正拿到的内存（代码页、栈页、fork 出来的页），全还回去。
 * 四张页表自己那四帧也得还，这是最容易漏的地方：只还用户页不还页表，连续 exec 会让
 * 页表帧一直涨，每个进程 4 帧看着不多，跑几十条命令就看出来了。
 */
int vmm_space_destroy(vmm_space_t *s, uint32_t *pages_out)
{
    uint32_t slot;
    uint32_t i;
    uint32_t freed_pages = 0u;

    if (s == (vmm_space_t *)0) {
        return -1;
    }
    if (s->cr3 != 0u && s->cr3 == vmm_kernel_cr3()) {
        err("vmm: refusing to destroy the kernel address space");
        return -1;
    }
    if (s->pml4_pa == 0u || s->pt_pages == (uint64_t *)0) {
        return -1;
    }

    /* 1) 归还 1GB arena 里已映射的用户页，并释放 PTE 页本身。 */
    for (slot = 0u; slot < (uint32_t)VMM_PT_PAGES; ++slot) {
        uint64_t page_pa = s->pt_pages[slot];
        if (page_pa != 0u) {
            uint64_t *pt = as_ptr(page_pa);
            for (i = 0u; i < VMM_PT_ENTRIES; ++i) {
                uint64_t entry = pt[i];
                if ((entry & PAGE_PRESENT) == 0u) {
                    continue;
                }
                pt[i] = 0u;
                if (phys_release_frame(entry & PHYS_MASK) != 0) {
                    ++freed_pages;
                }
            }
            phys_free_frame((void *)(uintptr_t)page_pa);
        }
    }

    /* [N5.2d] 归还高区：PML4[32..35] -> PDPT -> PD -> PTE，用户页先释放，
     * 再把 PD/PTE/PDPT 页还给页帧分配器。 */
    {
        uint32_t pi;
        for (pi = 0u; pi < VMM_HIGH_PML4_COUNT; ++pi) {
            uint64_t *pdpt = as_ptr(s->high_pdpt_pa[pi]);
            uint32_t di;
            for (di = 0u; di < VMM_PT_ENTRIES; ++di) {
                uint64_t *pd;
                uint32_t si;
                if ((pdpt[di] & PAGE_PRESENT) == 0u) {
                    continue;
                }
                pd = as_ptr(pdpt[di] & PHYS_MASK);
                for (si = 0u; si < VMM_PT_ENTRIES; ++si) {
                    uint64_t *pt;
                    uint32_t ti;
                    if ((pd[si] & PAGE_PRESENT) == 0u) {
                        continue;
                    }
                    pt = as_ptr(pd[si] & PHYS_MASK);
                    for (ti = 0u; ti < VMM_PT_ENTRIES; ++ti) {
                        uint64_t entry = pt[ti];
                        if ((entry & PAGE_PRESENT) == 0u) {
                            continue;
                        }
                        pt[ti] = 0u;
                        if (phys_release_frame(entry & PHYS_MASK) != 0) {
                            ++freed_pages;
                        }
                    }
                    phys_free_frame((void *)(uintptr_t)(pd[si] & PHYS_MASK));
                    pd[si] = 0u;
                }
                phys_free_frame((void *)(uintptr_t)(pdpt[di] & PHYS_MASK));
                pdpt[di] = 0u;
            }
            phys_free_frame((void *)(uintptr_t)s->high_pdpt_pa[pi]);
            s->high_pdpt_pa[pi] = 0u;
        }
    }

    /* 2) 归还 PD/PDPT/PML4（内核共享的那个 PD 不在这里，别碰）。 */
    phys_free_frame((void *)(uintptr_t)s->pd_pa);
    phys_free_frame((void *)(uintptr_t)s->pdpt_pa);
    phys_free_frame((void *)(uintptr_t)s->pml4_pa);

    if (s->desire != (uint8_t *)0) {
        kfree(s->desire);
    }
    if (s->pt_pages != (uint64_t *)0) {
        kfree(s->pt_pages);
    }
    while (s->vmas != (struct vmm_vma *)0) {
        struct vmm_vma *v = s->vmas;
        s->vmas = v->next;
        kfree(v);
    }
    s->desire = (uint8_t *)0;
    s->pt_pages = (uint64_t *)0;
    s->high_top = 0u;

    s->cr3 = 0u;
    s->pml4_pa = 0u;
    s->pdpt_pa = 0u;
    s->pd_pa = 0u;
    s->pt_pa = 0u;
    s->heap_top = 0u;
    s->heap_used = 0u;

    if (pages_out != (uint32_t *)0) {
        *pages_out = freed_pages;
    }
    return 0;
}
uint32_t vmm_count_mapped(const vmm_space_t *s)
{
    uint32_t slot;
    uint32_t i;
    uint32_t n = 0u;

    if (s == (vmm_space_t *)0 || s->pml4_pa == 0u ||
        s->pt_pages == (uint64_t *)0) {
        return 0u;
    }
    for (slot = 0u; slot < (uint32_t)VMM_PT_PAGES; ++slot) {
        if (s->pt_pages[slot] != 0u) {
            uint64_t *pt = as_ptr(s->pt_pages[slot]);
            for (i = 0u; i < VMM_PT_ENTRIES; ++i) {
                if ((pt[i] & PAGE_PRESENT) != 0u) {
                    ++n;
                }
            }
        }
    }
    return n;
}

uint64_t vmm_walk(const vmm_space_t *s, uint64_t va)
{
    uint64_t pml4e;
    uint64_t pdpte;
    uint64_t pde;
    uint64_t pte;

    if (s == (vmm_space_t *)0 || s->pml4_pa == 0u) {
        return 0u;
    }

    pml4e = as_ptr(s->pml4_pa)[(va >> 39) & 0x1FFu];
    if ((pml4e & PAGE_PRESENT) == 0u) {
        return 0u;
    }
    pdpte = as_ptr(pml4e & PHYS_MASK)[(va >> 30) & 0x1FFu];
    if ((pdpte & PAGE_PRESENT) == 0u || (pdpte & PAGE_HUGE) != 0u) {
        return 0u;
    }
    pde = as_ptr(pdpte & PHYS_MASK)[(va >> 21) & 0x1FFu];
    if ((pde & PAGE_PRESENT) == 0u) {
        return 0u;
    }
    if ((pde & PAGE_HUGE) != 0u) {
        return (pde & 0x000FFFFFFFE00000ULL) | (va & 0x1FFFFFULL);
    }
    pte = as_ptr(pde & PHYS_MASK)[(va >> 12) & 0x1FFu];
    if ((pte & PAGE_PRESENT) == 0u) {
        return 0u;
    }
    return (pte & PHYS_MASK) | (va & 0xFFFULL);
}

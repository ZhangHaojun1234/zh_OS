/* vmm.h - 每进程一张 PML4、4KB 页映射、独立 CR3 的接口 */

#ifndef ZH_OS_VMM_H
#define ZH_OS_VMM_H

#include <stdint.h>

/*
 * M5 要解决什么问题。M4 有进程了，但所有任务共用内核那张页表：两个任务只是被塞进两块
 * 不同的 2MB 大页，靠 U/S 位"看不见对方"，那是假的，U/S 只能挡住"用户访问内核"，
 * 挡不住"用户 A 访问用户 B"，两块大页对 ring3 都是 U=1。
 * Linux 的做法是每个进程一张自己的页表（独立 CR3），进程能看见的地址空间由这张表决定，
 * 跟别的进程无关。本文件就是这一层的雏形。
 * 这版的地址空间布局：
 *   0x0000000000000000 - 0x000000003FFFFFFF  内核恒等映射，2MB 大页，U=0，所有进程共享
 *   0x0000000040000000 - 0x000000007FFFFFFF  本进程用户 arena，1GB，262144 个 4KB 页，U=1
 *     0x40000000 - 0x43FFFFFF  低 64MB：ELF 代码/数据、主线程栈
 *     0x44000000 - 0x7FFFFFFF  960MB：匿名 mmap / brk 堆区
 * 私有窗口放 1GB 处，是因为内核恒等映射正好占了 0~1GB（PD 的 512 个 2MB 大页），
 * 1GB 之后的 PDPT 槽位是空的，天然适合给用户空间。又因为 PML4 索引是 va >> 39，
 * 0x40000000 的 PML4 索引是 0，所以每个进程的 PML4 只有 [0] 有用：指向自己的 PDPT，
 * PDPT[0] 抄内核的恒等映射、PDPT[1] 指向自己的 PD。所谓"内核映射共享、用户空间私有"就这样。
 */

#define VMM_USER_BASE       0x0000000040000000ULL   /* 用户窗口起点：1GB 处，64MB 对齐 */
#define VMM_USER_SPAN       0x0000000004000000ULL   /* 低 64MB：ELF 代码/数据/主线程栈 */
#define VMM_USER_LOW_SPAN   VMM_USER_SPAN
#define VMM_USER_ARENA_SPAN 0x0000000040000000ULL   /* [N5.2c] 整个用户 arena：1GB */
#define VMM_USER_HEAP_BASE  0x0000000060000000ULL   /* [N6] 匿名 mmap / brk 起点挪到 1.5GB：
                                                     * 原来 0x44000000 正好落在 chrome 4 个
                                                     * PT_LOAD 的 .text 里（镜像铺到 0x4D112DC8，
                                                     * 只读可执行），ld.so 拿它当 hint 摆 libc
                                                     * 一写就 #PF err=7。放到 1.5GB 后与任何
                                                     * 已装载大镜像都不重叠，堆指针也不用动。 */
#define VMM_USER_HEAP_SPAN  (VMM_USER_ARENA_SPAN - 0x20000000ULL) /* 512MB（1.5GB 到 arena 顶） */
#define VMM_USER_TOTAL_SPAN VMM_USER_ARENA_SPAN     /* 低窗口 + 堆窗口 = 1GB */
#define VMM_PAGE_SIZE       4096ULL
#define VMM_PT_ENTRIES      512u                    /* 一张 PTE 页能装 512 项 */
#define VMM_ENTRIES         (VMM_USER_ARENA_SPAN / VMM_PAGE_SIZE) /* 262144 个 4KB 页 */
#define VMM_PT_PAGES        (VMM_USER_ARENA_SPAN / 0x200000ULL)   /* 512 个 2MB 槽 */
#define VMM_DESIRE_BYTES    (VMM_ENTRIES / 4u)      /* 2 bit/页，1GB 只占 64KB */

/*
 * [N5.2d] 大地址空间：Chrome/V8 的 64 位进程会先 mmap 一大片 PROT_NONE 保留区
 * （V8 sandbox 的 cage 就是 1TB 级），1GB 的堆区根本接不住。
 * 这里在 16TB 处再开 2TB 的懒映射区：不占每页位图，只有 VMA 链表 + PTE 页，
 * 页表按 1GB 段惰性建立。它和低 1GB 的 brk/ELF 区互不打扰。
 */
#define VMM_HIGH_BASE       0x0000100000000000ULL   /* 16TB，512GB 对齐 */
#define VMM_HIGH_SPAN       0x0000020000000000ULL   /* 2TB */
#define VMM_HIGH_PML4_FIRST 32u                     /* 16TB / 512GB = 32 */
#define VMM_HIGH_PML4_COUNT 4u                      /* 2TB / 512GB = 4 个 PML4 项 */
#define VMM_HIGH_END        (VMM_HIGH_BASE + VMM_HIGH_SPAN)

struct vmm_vma;   /* [N5.2d] 高地址区间的权限/存在记录，定义在 vmm.c */

/*
 * [N6] 文件映射 VMA：只记"这段虚拟区间对应哪个文件的哪一段"，
 * 真正的读盘推迟到缺页。这是 chrome 那种 216MB 单体的前提：
 * mmap 时不能把 216MB 一次性拷进物理内存。
 */
#define VMM_FILE_VMA_MAX 24

typedef struct {
    uint64_t va;        /* 起始虚拟地址（页对齐） */
    uint64_t len;       /* 长度（页对齐后的字节数） */
    uint64_t file_off;  /* 在文件里的起始偏移 */
    void    *node;      /* ramfs_node_t *，由 syscall 层给 */
    uint32_t used;
    uint32_t writable;
} vmm_file_vma_t;

/* 读一页文件内容的回调：vmm 不认识 ramfs，由 syscall64.c 注册。 */
typedef int (*vmm_file_reader_t)(void *node, uint64_t off, uint8_t *buf,
                                 uint64_t len);

/* 一个进程的地址空间。四个 *_pa 只是把页表的物理地址留着，方便 `vmspace` 打印。 */
typedef struct {
    uint64_t cr3;        /* PML4 的物理地址，换进程时 mov cr3 */
    uint64_t pml4_pa;
    uint64_t pdpt_pa;
    uint64_t pd_pa;
    uint64_t pt_pa;
    uint64_t va_base;    /* 私有 arena 的虚拟地址基点（本版固定 VMM_USER_BASE） */
    /* [N5.2c] 1GB arena 的惰性页表：512 个 2MB 槽，每个槽一张 PTE 页，
     * 只有真映射/缺页时才分配。数组本身 4KB，不再预占 2MB 页表。 */
    uint64_t *pt_pages;
    uint64_t heap_top;   /* 堆区已提交到的字节偏移（相对 VMM_USER_HEAP_BASE） */
    /* [N7] 分配水位。brk 可以被 glibc 缩小（malloc 的 systrim 会 sbrk(-x) 把
     * 顶部还回去），而我们还不能真的回收已映射的页。如果 mmap 的 bump 指针
     * 跟着 heap_top 一起退回去，同一个虚拟地址就会被发两次：一次是 glibc
     * 仍当作自己堆在用的老区域，一次是新 mmap 的返回值。实测后果就是
     * ld.so 的 l_initfini 数组里出现字符串内容（rsi=0x6e696c657362696c
     * 即 "libselin"），把字符串当 link_map 指针解引用 → #GP。
     * heap_used 只增不减，mmap 从它起分配；brk 只改 heap_top（逻辑 break）。 */
    uint64_t heap_used;
    /* [N5.2c] 按需页标记改成 2 bit/页的位图：1GB arena 只占 64KB。
     * 0 = 没映射也没登记；VMM_WANT_* 位 = 登记为按需页。 */
    uint8_t *desire;
    /* [N5.2d] 16TB 起的 2TB 懒映射区：4 张 PDPT 页常驻，PD/PTE 页按 1GB/2MB
     * 段惰性分配；high_top 是 bump 分配偏移；vmas 记录每段 PROT_* 权限。 */
    uint64_t high_pdpt_pa[VMM_HIGH_PML4_COUNT];
    uint64_t high_top;
    struct vmm_vma *vmas;
    /* [N6] 文件映射表：每项一段"va 对应 node 的某段"，缺页时按页读。 */
    vmm_file_vma_t file_vmas[VMM_FILE_VMA_MAX];
} vmm_space_t;

/* [M16] 按需页的"愿望位"：告诉 #PF 处理函数这一页该不该可写。 */
#define VMM_WANT_WRITE  0x01u   /* 出现时应为可写（.bss / 栈 / 匿名数据） */

/*
 * 新建一个地址空间：PML4/PDPT/PD 各分配一帧，PTE 页按 2MB 槽惰性分配；
 * 把内核恒等映射接进来，再挂上 1GB 用户 arena。成功 0，帧不够 -1。
 */
int vmm_space_create(vmm_space_t *s, uint64_t va_base);

/*
 * 在用户 arena 里映射一个 4KB 页，va 到 pa，都得 4KB 对齐，va 必须落在 arena 内。
 * PTE 页按 2MB 槽首次使用时分配；没调用过的页就是洞里没有页，用户一碰 #PF（err 的 P=0）。
 * 成功 0，失败 -1。
 */
int vmm_map_4k(vmm_space_t *s, uint64_t va, uint64_t pa, int writable);
/* [N6 b69x] 该 VA 的 PTE 是否已有页 */
int vmm_page_present(vmm_space_t *s, uint64_t va);

/*
 * [M7] 克隆地址空间：新建 PML4/PDPT/PD 和 1GB arena 的描述符，PTE 页按需建；把 src
 * 已映射的每一页都分配一帧、整页拷贝、映射进 dst，可写位照抄。这就是 fork 要的地址
 * 空间复制，没有 COW，父子从这一刻起各有一份独立物理页。pages_out 回填复制了多少页，
 * 可以为 0。成功 0，失败 -1；失败时已分配的帧不回收，和本内核其它失败路径一致。
 */
int vmm_space_clone(vmm_space_t *dst, const vmm_space_t *src,
                    uint32_t *pages_out);

/* 查 va 在本空间里的物理地址；没映射返回 0（本内核不用物理地址 0，够用）。 */
/* [ADD] M15：copy-on-write fork 的几件套。 */
int vmm_map_4k_cow(vmm_space_t *s, uint64_t va, uint64_t pa, uint64_t keep);
int vmm_cow_fault(uint64_t va, uint64_t err);
uint32_t vmm_cow_shared_count(void);
uint32_t vmm_cow_copy_count(void);
uint32_t vmm_cow_fault_count(void);
void vmm_cow_reset_stats(void);

/* [ADD] M16：按需分页。vmm_space_want() 只登记"这页将来要存在、可写"，不分配帧；
 * 用户第一次碰它 #PF（P=0），vmm_page_fault() 才分配一帧并清零。装载时纯 .bss 的页
 * 走这条路：镜像里没有内容，只有"这一段是零"这件事。 */
int vmm_space_want(vmm_space_t *s, uint64_t va, uint64_t size, uint32_t flags);
uint32_t vmm_count_wanted(const vmm_space_t *s);   /* 登记了但还没出现的页数 */
uint32_t vmm_demand_fault_count(void);
uint32_t vmm_demand_page_count(void);

/* [N3] 堆区：从 VMM_USER_HEAP_BASE 起按 4KB 切一块匿名区，只登记按需页，
 * 第一次访问时才分配物理帧。返回起始虚拟地址；失败返回 0。 */
uint64_t vmm_heap_alloc(vmm_space_t *s, uint64_t len, uint32_t flags);
uint64_t vmm_heap_brk(vmm_space_t *s, uint64_t new_break);
int vmm_unmap_range(vmm_space_t *s, uint64_t va, uint64_t len);
int vmm_protect_range(vmm_space_t *s, uint64_t va, uint64_t len, int writable);

/* [N5.2d] 16TB 起的 2TB 懒映射区：PROT_NONE 只登记 VMA，不分配物理页；
 * 第一次读写才在 VMA 里补零页。fixed 版本允许 addr 落在高区内（MAP_FIXED）。 */
#define VMM_PROT_READ   0x1u
#define VMM_PROT_WRITE  0x2u
#define VMM_PROT_EXEC   0x4u
uint64_t vmm_high_alloc(vmm_space_t *s, uint64_t len, uint32_t prot);
uint64_t vmm_high_map_fixed(vmm_space_t *s, uint64_t addr, uint64_t len,
                            uint32_t prot);
int vmm_high_unmap(vmm_space_t *s, uint64_t va, uint64_t len);
int vmm_high_protect(vmm_space_t *s, uint64_t va, uint64_t len, uint32_t prot);
uint32_t vmm_count_vmas(const vmm_space_t *s);

/* [N3] 当前任务的地址空间指针（不是副本；mmap/brk 要改 heap_top，必须用指针）。 */
vmm_space_t *vmm_current_space_ptr(void);

/* [N7] 崩溃诊断：读当前空间里某个 va 的 PTE 原值（不建表，没映射返回 0）。 */
uint64_t vmm_pte_query(uint64_t va);

/* 当前任务的地址空间（由 kernel/task.c 实现，避免 vmm 反向依赖 task） */
int vmm_current_space(vmm_space_t *out);

/* [M16] 统一的缺页入口：M15 的 COW 分支 + 新的"按需分配"分支都在这里。 */
int vmm_page_fault(uint64_t va, uint64_t err);

/* [N6] 文件页按需映射：登记一段 va -> node/file_off 的区间，不分配帧；
 * 第一次读写某页时由 vmm_page_fault 走 vmm_file_fault，读那一页进物理帧。
 * 返回 0 成功，-1 失败（表满 / 区间非法）。 */
void vmm_set_file_reader(vmm_file_reader_t fn);
int vmm_file_map(vmm_space_t *s, uint64_t va, uint64_t len, void *node,
                 uint64_t file_off, int writable);
int vmm_file_unmap(vmm_space_t *s, uint64_t va, uint64_t len);
uint32_t vmm_file_fault_count(void);
void vmm_fault_dbg_set(int on);   /* [N6] 打印前 12 次文件缺页的 VMA 信息 */

uint64_t vmm_probe(const vmm_space_t *s, uint64_t va);

/*
 * [M12] 销毁地址空间：把私有窗口里已映射的每一页还给页帧分配器，再把 PT/PD/PDPT/PML4
 * 这四帧也还回去，内核共享的那个 PD 不动。pages_out 回填还了多少个用户页，可以给 NULL。
 * 调用前提很重要：CR3 里装的不能是这张表，否则刚释放的页表下一秒就被 CPU 当当前页表用，
 * 现象是下一行指令 #PF、CR2 等于你刚释放的地址。所以顺序永远是先 mov cr3 换到新空间，再销毁旧的。
 */
int vmm_space_destroy(vmm_space_t *s, uint32_t *pages_out);

/* 私有窗口里已经映射了多少个 4KB 页。 */
uint32_t vmm_count_mapped(const vmm_space_t *s);

/*
 * 软件走页表：内核里手工按 PML4、PDPT、PD、PT 走一遍，返回 va 对应的物理地址，
 * 任何一级不存在都返回 0。用来在切 CR3 之前自检这张表到底对不对。
 */
uint64_t vmm_walk(const vmm_space_t *s, uint64_t va);

/* 换 CR3。mov cr3 顺带把非全局 TLB 项全刷掉，所以不用额外 invlpg。 */
void vmm_load_cr3(uint64_t cr3);

/* 内核自己的 CR3（第一次调用时抓一次，之后一直用它回去）。 */
uint64_t vmm_kernel_cr3(void);

#endif /* ZH_OS_VMM_H */

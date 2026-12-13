/* task.c - 进程与调度：TCB 表、引导帧、时钟抢占、环形轮转、异常杀任务 */

#include "task.h"

#include "elf.h"   /* [ADD] M6 ELF 装载器：task_create_elf 用它把程序装进进程 */
#include "isr.h"
#include "paging.h"
#include "syscall.h"
#include "syscall64.h"  // [ADD] N1.1：切换任务时同步 syscall 入口内核栈
#include "tss.h"
#include "vga.h"
#include "../mm/phys.h"
#include "../fs/ramfs.h"
#include "../shell/shell.h"

/* [M7] fork 出来的子进程记父进程；内核直接造出来的任务用这个"没有父进程"标记。 */
#define TASK_NO_PARENT 0xFFFFFFFFu

/*
 * 到 M4，前面几块该拼起来了：M1 证明能降权进 ring3，M2 证明能陷回内核，M3 知道有多少内存。
 * 这里同时跑多个用户任务，各有各的内核栈，靠时钟强制换人。
 *
 * 切换到底切了什么，这是最容易想错的地方。不用像 Linux 的 switch_to 那样保存 callee-saved：
 * 从 ring3 陷进来时 CPU 已经按 TSS.RSP0 换到该任务的内核栈，isr_common 又把 15 个通用寄存器
 * 加 5 个 CPU 帧字段压成 struct regs。也就是说任务的全部现场此刻就躺在它自己的栈上，
 * 只要记住"这帧在哪个地址"（cur->frame），任务就冻住了；恢复是反过程：rsp 指回那帧、
 * pop 15 个寄存器、跳过 vector/error、iretq。
 * 所以本文件的保存动作只有一行 cur->frame = r，恢复动作是 zh_resume_frame(next->frame)
 * （在 task_switch.asm 里）。
 *
 * 三个坑记着：
 * 换人之前一定要写 TSS.RSP0 = 下一个任务的内核栈顶。忘了的话，下一个任务从 ring3 再陷进来
 * 会用上一个任务的栈，两个任务的帧叠在同一块栈上，跑几十个 tick 必然三重故障，
 * 现象是随机重启，从现象反推原因基本没戏。
 * 任务栈顶要 16 字节对齐（TASK_KSTACK_BYTES 是 8K，天然对齐），否则第一次 call 进 C 就 #GP，
 * movaps 这类指令要求对齐。
 * 帧地址必须是最后一次被换出时的那个 r，不能自己算。任务在 ring0 里被抢占（比如正在
 * sys_sleep 的 hlt 循环里）时，帧压在该任务栈的当前位置，跟"栈顶 - sizeof(struct regs)"并不总相等。
 */

#define VGA_MARKER_ADDR (0xB8000u + (24u * 80u + 26u) * 2u)  /* 第 24 行第 26 列 */
#define TASK_PROG_CAP   4096u                                /* 用户程序上限 */

/* 帧布局必须与 isr_common 的压栈顺序、struct regs 的字段顺序三方一致。 */
typedef char task_frame_size_check[(sizeof(struct regs) == 22u * 8u) ? 1 : -1];

static task_t g_tasks[TASK_MAX];

/* [N7] 前向声明：内核栈封底在任务创建路径（文件前半段）就要用，
 * 实现放在 sched_tick 附近，所以这里先声明。 */
static void kstack_seal(task_t *t);
static void kstack_check(void);
static uint8_t *g_user_windows[TASK_MAX];   /* N1.2：按需分配的 2MB 用户窗口 */
static int g_current = -1;        /* 正在跑的任务下标；-1 = 内核（Shell）在跑 */

/* N1.2：syscall64_entry 里的全局现场；切换任务时和 TCB 字段互相同步。 */
extern uint64_t syscall_user_rsp;
extern uint64_t syscall_user_rip;
extern uint64_t syscall_user_rflags;
static int g_inited;
static int g_active;              /* 调度器是否在接管 CPU */
static uint64_t g_quantum_left;
static uint64_t g_switches;
static uint32_t g_created;
static uint32_t g_thread_count; /* [N2.1] */
static uint32_t g_last_wait_pid; /* [N5.3] Linux wait4 返回的子进程 pid */

/* [N6] 每个任务最近 16 次"用户态被时钟打断"的 RIP：只为崩溃时看清它是怎么
 * 一路跳进 int3 填充区的（0x2d48518 这种地址本身是块间填充，正常执行到不了）。 */
static uint64_t g_rip_ring[TASK_MAX][16];
static uint32_t g_rip_pos[TASK_MAX];

static uint64_t read_fs_base(void);
static void write_fs_base(uint64_t base);
static int user_word_ok(uint64_t addr);

/* 小工具                                                             */

static void show_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buf[19];

    buf[0] = '0';
    buf[1] = 'x';
    for (uint32_t i = 0u; i < 16u; ++i) {
        buf[2u + i] = digits[(value >> (60u - 4u * i)) & 0xFu];
    }
    buf[18] = '\0';
    sh_print(SH_PLAIN, buf);
}

static void show_field(const char *s, uint32_t width)
{
    uint32_t n = 0u;

    while (s[n] != '\0') {
        ++n;
    }
    sh_print(SH_PLAIN, s);
    while (n < width) {
        sh_print(SH_PLAIN, " ");
        ++n;
    }
}

static const char *state_name(uint32_t state)
{
    switch (state) {
    case TASK_READY:   return "READY";
    case TASK_RUNNING: return "RUNNING";
    case TASK_DEAD:    return "DEAD";
    case TASK_WAIT:    return "WAIT";      /* [M7] 阻塞在 wait() */
    case TASK_FREE:
    default:           return "FREE";
    }
}

/* 引导帧：给一个"还没跑过"的任务造出它第一次被 iretq 时的现场        */

/*
 * 帧放在该任务内核栈的最顶端（栈顶减 176）。任务第一次被恢复时 rsp 正好落在栈顶下方
 * 176 字节，跟它在 ring3 被时钟打断时的栈状态完全一样，后面每个 tick 的现场自然接着
 * 往下长，不用加特殊分支。
 */
static uint64_t make_boot_frame(const task_t *t, uint64_t entry, uint64_t user_sp)
{
    struct regs *f = (struct regs *)(uintptr_t)(t->kstack_top - (uint64_t)sizeof(struct regs));
    uint64_t *raw = (uint64_t *)(void *)f;
    uint32_t i;

    for (i = 0u; i < (uint32_t)(sizeof(struct regs) / 8u); ++i) {
        raw[i] = 0u;
    }

    /* 15 个通用寄存器全 0：用户程序不依赖任何初始寄存器值 */
    f->vector = 0u;                       /* 占位：真正的向量号只在真实中断里有意义 */
    f->error_code = 0u;                    /* 占位 */
    f->rip = entry;                        /* 用户代码入口 */
    f->cs = GDT_USER_CODE_RPL3;            /* 0x1b ， 关键：RPL=3 才会降权 */
    f->rflags = 0x202u;                    /* IF=1：用户态也能被时钟打断，否则永远不会被抢占 */
    f->rsp = user_sp;                      /* 用户栈顶 */
    f->ss = GDT_USER_DATA_RPL3;            /* 0x23 */

    return (uint64_t)(uintptr_t)f;
}

/* 页表：把任务窗口所在的 2MB 大页对 ring3 开放                       */

void task_allow_user_window(uint8_t *win)
{
    const uint64_t phys_mask = 0x000FFFFFFFFFF000ULL;
    const uint64_t cr3 = paging_get_cr3() & phys_mask;
    const uint64_t va = (uint64_t)(uintptr_t)win;

    uint64_t *pml4 = (uint64_t *)(uintptr_t)cr3;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4[0] & phys_mask);
    uint64_t *pd = (uint64_t *)(uintptr_t)(pdpt[0] & phys_mask);
    uint64_t *leaf = &pd[(va >> 21) & 0x1FFu];

    /* 四级都要 U=1：任何一级 U=0，ring3 取指就 #PF（M1 踩过的老坑）。 */
    pml4[0] |= PAGE_USER;
    pdpt[0] |= PAGE_USER;
    *leaf |= PAGE_USER | PAGE_WRITABLE;

    /* 改完页表重载 CR3 刷 TLB，否则旧缓存让改动"看起来没生效"。 */
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

/* 初始化 / 复位 / 建任务                                             */

int task_init(void)
{
    uint32_t i;

    if (g_inited) {
        return 0;
    }

    for (i = 0u; i < TASK_MAX; ++i) {
        uint64_t *sp = (uint64_t *)(void *)&g_tasks[i].space;
        uint32_t k;

        g_tasks[i].pid = 0u;
        g_tasks[i].state = TASK_FREE;
        g_tasks[i].name = "";
        g_tasks[i].kstack_base = 0u;
        g_tasks[i].kstack_top = 0u;
        g_tasks[i].frame = 0u;
        g_tasks[i].user_base = 0u;
        g_tasks[i].user_sp = 0u;
        g_tasks[i].entry = 0u;
        g_tasks[i].ticks = 0u;
        g_tasks[i].switches = 0u;
        g_tasks[i].exit_code = 0;
        g_tasks[i].fault_vector = 0;
        g_tasks[i].fault_addr = 0u;
        g_tasks[i].fault_rip = 0u;
        g_tasks[i].fault_error = 0u;
        /* [M5] 独立地址空间相关字段 */
        g_tasks[i].cr3 = 0u;
        g_tasks[i].code_pa = 0u;
        g_tasks[i].stack_pa = 0u;
        g_tasks[i].space_ready = 0u;
        /* [N2.4] 每任务先绑定自己的 fd / signal 后备表；clone 时再把指针换成共享表。 */
        g_tasks[i].fds = g_tasks[i].fd_storage;
        g_tasks[i].sig_handler = g_tasks[i].sig_handler_storage;
        /* [N1.2] syscall 指令入口现场 */
        g_tasks[i].syscall_rsp = 0u;
        g_tasks[i].syscall_rip = 0u;
        g_tasks[i].syscall_rflags = 0u;
        for (k = 0u; k < (uint32_t)(sizeof(vmm_space_t) / 8u); ++k) {
            sp[k] = 0u;
        }
    }

    /* 记住内核自己的 CR3：所有任务结束后要靠它回到 Shell 的地址空间。 */
    (void)vmm_kernel_cr3();

    g_inited = 1;
    return 0;
}

/*
 * [M12] 回收一套地址空间并记账。只能在 CR3 已经不在它上面的时候调用，
 * 前置条件见 vmm_space_destroy。
 */
/* [ADD] M12：地址空间回收统计 ， 回收了几套 mm、几个用户页 */
static uint32_t g_reclaim_spaces;
static int g_exec_verbose = 1;  /* [ADD] M12：exec 日志开关 */
static uint32_t g_reclaim_pages;

static void reclaim_space(vmm_space_t *s)
{
    uint32_t pages = 0u;

    if (s == (vmm_space_t *)0 || s->cr3 == 0u) {
        return;
    }
    if (vmm_space_destroy(s, &pages) != 0) {
        return;
    }
    ++g_reclaim_spaces;
    g_reclaim_pages += pages;
}

void task_reset(void)
{
    uint32_t i;

    /*
     * [M12] 先把上一轮留下的地址空间全部还给页帧分配器。此刻 CR3 一定是内核自己的
     * （task_run_all 返回时已经换回来了），所以销毁谁的都是安全的。
     * 命令与命令之间不再漏页表：以前连跑 20 次 elf exec，页帧要少掉上百。
     */
    for (i = 0u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state != TASK_FREE) {
            reclaim_space(&g_tasks[i].space);
            g_tasks[i].cr3 = 0u;
            g_tasks[i].space_ready = 0u;
        }
    }

    /* 只复位"运行态"，保留已分配的用户窗口与内核栈：重复 taskrun 不会漏内存。 */
    for (i = 0u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state != TASK_FREE) {
            g_tasks[i].state = TASK_FREE;
        }
        g_tasks[i].ticks = 0u;
        g_tasks[i].switches = 0u;
        g_tasks[i].exit_code = 0;
        g_tasks[i].fault_vector = 0;
        g_tasks[i].fault_addr = 0u;
        g_tasks[i].fault_rip = 0u;
        g_tasks[i].syscall_rsp = 0u;
        g_tasks[i].syscall_rip = 0u;
        g_tasks[i].syscall_rflags = 0u;
        g_tasks[i].tgid = 0u;
        g_tasks[i].is_thread = 0u;
        g_tasks[i].fs_base = 0u;
        g_tasks[i].clear_child_tid = 0u;
        g_tasks[i].futex_addr = 0u;
        g_tasks[i].futex_waiting = 0u;
        g_tasks[i].dbg_nr = 0u;
        g_tasks[i].dbg_rip = 0u;
        g_rip_pos[i] = 0u;
        g_tasks[i].linux_wait_status = 0u;
        g_tasks[i].linux_wait_pid = 0u;
        g_tasks[i].linux_wait_active = 0u;
    }
    g_current = -1;
    g_active = 0;
    g_quantum_left = 0u;
    g_switches = 0u;
    g_created = 0u;
    g_thread_count = 0u;
}

uint8_t *task_user_window(uint32_t pid)
{
    if (pid >= TASK_MAX) {
        return (uint8_t *)0;
    }
    if (g_user_windows[pid] == (uint8_t *)0) {
        g_user_windows[pid] = (uint8_t *)phys_alloc_frames(
            TASK_USER_WINDOW / PHYS_PAGE_SIZE, TASK_USER_WINDOW);
    }
    return g_user_windows[pid];
}

int task_create(const char *name, uint64_t entry, uint64_t user_sp)
{
    uint32_t i;
    task_t *t;
    uint8_t *ks;
    uint8_t *win;

    if (!g_inited && task_init() != 0) {
        return -1;
    }

    for (i = 1u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE) {
            break;
        }
    }
    if (i == TASK_MAX) {
        err("task: no free TCB slot");
        return -1;
    }

    win = task_user_window(i);
    if (win == (uint8_t *)0) {
        err("task: no frames left for a 2MB user window");
        return -1;
    }

    t = &g_tasks[i];

    /* 内核栈：每个任务一块自己的 8KB 栈，换人时写进 TSS.RSP0 */
    if (t->kstack_base == 0u) {
        ks = (uint8_t *)phys_alloc_frames(TASK_KSTACK_BYTES / PHYS_PAGE_SIZE, 16u);
        if (ks == (uint8_t *)0) {
            err("task: no frames left for a kernel stack");
            return -1;
        }
        t->kstack_base = (uint64_t)(uintptr_t)ks;
        t->kstack_top = t->kstack_base + TASK_KSTACK_BYTES;
        kstack_seal(t);
    }

    t->pid = i;
    t->parent_pid = TASK_NO_PARENT;   /* [M7] 内核造出来的任务没有父进程 */
    t->has_wait_code = 0u;
    t->fds = t->fd_storage;                 /* [N2.4] 新进程用私有 fd 表 */
    t->sig_handler = t->sig_handler_storage;
    file_table_init(t->fds, ZH_MAX_FDS);   /* [M9] 新进程没有任何打开的文件 */
    t->name = name;
    t->state = TASK_READY;
    t->user_base = (uint64_t)(uintptr_t)win;
    t->user_sp = user_sp;
    t->entry = entry;
    t->ticks = 0u;
    t->switches = 0u;
    t->exit_code = 0;
    t->fault_vector = 0;
    t->fault_addr = 0u;
    t->fault_rip = 0u;
    t->frame = make_boot_frame(t, entry, user_sp);

    ++g_created;
    return (int)t->pid;   /* 不能 return i：上面的 sig_handler 循环已经把 i 跑成了 32 */
}

/* [M5] 带独立地址空间的任务                                          */

/*
 * 跟老的 task_create 只差一处：用户的代码页、栈页不再来自整块 2MB 窗口，
 * 而是各自一帧 4KB，映射到自己那张页表里的固定虚拟地址 VMM_USER_BASE。
 * 于是两个进程的虚拟地址完全一样（都是 0x40000000），物理页却各不相同，
 * 这就是进程隔离：一个进程看到的地址跟另一个无关。
 */
int task_create_va(const char *name)
{
    uint32_t i;
    task_t *t;
    uint8_t *ks;
    uint64_t code_pa;
    uint64_t stack_pa;

    if (!g_inited && task_init() != 0) {
        return -1;
    }

    for (i = 1u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE) {
            break;
        }
    }
    if (i == TASK_MAX) {
        err("task: no free TCB slot");
        return -1;
    }

    t = &g_tasks[i];

    /* 内核栈：每个任务一块自己的 8KB 栈，换人时写进 TSS.RSP0 */
    if (t->kstack_base == 0u) {
        ks = (uint8_t *)phys_alloc_frames(TASK_KSTACK_BYTES / PHYS_PAGE_SIZE, 16u);
        if (ks == (uint8_t *)0) {
            err("task: no frames left for a kernel stack");
            return -1;
        }
        t->kstack_base = (uint64_t)(uintptr_t)ks;
        t->kstack_top = t->kstack_base + TASK_KSTACK_BYTES;
        kstack_seal(t);
    }

    /* 地址空间：PML4 + PDPT + PD + PT 各一帧，再加代码页、栈页 = 6 帧 */
    if (!t->space_ready) {
        if (vmm_space_create(&t->space, VMM_USER_BASE) != 0) {
            err("task: no frames left for a 4-level page table");
            return -1;
        }

        code_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        stack_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (code_pa == 0u || stack_pa == 0u) {
            err("task: no frames left for the user code/stack pages");
            return -1;
        }

        /* 只映射两页：代码页（窗口第一个 4KB）、栈页（窗口最后一页）。
         * 中间 510 页故意留空，用户碰一下就 #PF（error 的 P 位为 0）。 */
        if (vmm_map_4k(&t->space, VMM_USER_BASE, code_pa, 1) != 0 ||
            vmm_map_4k(&t->space,
                       VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE,
                       stack_pa, 1) != 0) {
            err("task: mapping the user pages failed");
            return -1;
        }

        t->code_pa = code_pa;
        t->stack_pa = stack_pa;
        t->space_ready = 1u;
    }

    t->pid = i;
    t->parent_pid = TASK_NO_PARENT;   /* [M7] 内核造出来的任务没有父进程 */
    t->has_wait_code = 0u;
    t->fds = t->fd_storage;                 /* [N2.4] 新进程用私有 fd 表 */
    t->sig_handler = t->sig_handler_storage;
    file_table_init(t->fds, ZH_MAX_FDS);   /* [M9] 新进程没有任何打开的文件 */
    t->name = name;
    t->state = TASK_READY;
    t->cr3 = t->space.cr3;
    t->user_base = VMM_USER_BASE;
    /* [M11] 栈顶往下留 8 字节，让 _start 入口处 rsp ≡ 8 (mod 16)。gcc 认为函数是被
     * call 进来的（入口 rsp+8 对齐），iretq 不会替我们压返回地址；对不上，
     * movaps %xmm0,(%rsp) 就成 #GP（vector 13）。 */
    t->user_sp = VMM_USER_BASE + VMM_USER_SPAN - 8u;
    t->entry = VMM_USER_BASE;
    t->ticks = 0u;
    t->switches = 0u;
    t->exit_code = 0;
    t->fault_vector = 0;
    t->fault_addr = 0u;
    t->fault_rip = 0u;
    t->fault_error = 0u;
    t->sig_pending = 0u;   /* [ADD] M17 */
    t->term_sig = 0u;      /* [ADD] M17 */
    t->sig_mask = 0u;      /* [ADD] M17 */
    t->foreground = 0u;    /* [ADD] M17 */
    t->sig_in_handler = 0u;                /* [ADD] M18 */
    t->sig_linux_frame = 0u;               /* [N5.4d] */
    t->sig_handling = 0u;                  /* [ADD] M18 */
    t->tramp_pa = 0u;                      /* [ADD] M18：蹦床页延迟到第一次送达时才建 */
    t->sigalt_sp = 0u;                     /* [N5.4d] 没设备用栈 */
    t->sigalt_size = 0u;
    t->sigalt_flags = 0u;
    for (i = 0u; i < ZH_SIG_MAX; ++i) {     /* [ADD] M18：新进程没有任何 handler */
        t->sig_handler[i] = 0u;
        t->sig_flags[i] = 0u;
        t->sig_restorer[i] = 0u;
    }
    t->frame = make_boot_frame(t, t->entry, t->user_sp);

    ++g_created;
    return (int)t->pid;   /* 不能 return i：上面的 sig_handler 循环已经把 i 跑成了 32 */
}

/*
 * [N4.2a] 按 Linux 进程初始栈布局铺一页：argc, argv, envp, auxv, argv[0] 字符串。
 * rsp 指向页首，16 字节对齐；AT_PHDR/AT_PHENT/AT_PHNUM/AT_PAGESZ/AT_ENTRY/AT_BASE
 * 都是真实值。glibc 的 _start 和 ld.so 都从这个布局取参数；本版先让自检程序读它。
 */
static uint64_t stk_str_len(const char *s, uint64_t cap)
{
    uint64_t n = 0u;

    while (s != (const char *)0 && s[n] != '\0' && n < cap) {
        ++n;
    }
    return n;
}

static void build_linux_stack_at(task_t *t, const char *argv0,
                                 const char *const *extra_argv, int extra_n,
                                 const elf_image_t *img,
                                 uint64_t stack_top_va, uint64_t stack_page_pa)
{
    uint8_t *mem = (uint8_t *)(uintptr_t)stack_page_pa;
    const uint64_t page_va = stack_top_va - VMM_PAGE_SIZE;
    uint64_t argc_v = 1u + (uint64_t)((extra_n > 0) ? extra_n : 0);
    uint64_t strings_bytes = 16u;      /* AT_RANDOM 的 16 字节随机数打头 */
    uint64_t blob_off;
    uint64_t arrays_bytes;
    uint64_t sp_off;
    uint64_t off;
    uint64_t *sp;
    uint64_t *aux;
    uint64_t i;
    uint64_t a;
    static const char env_lib[] = "LD_LIBRARY_PATH=/chrome:/lib";
    static const char env_home[] = "HOME=/";

    /*
     * [N6] 布局必须和 Linux 一致：字符串放在**栈顶**（高地址），指针数组在它下面，
     * rsp 指向 argc。以前字符串放在页内 0x200、rsp 在 0xC00，等于把参数串埋在
     * 栈往下的生长区里——chrome 一用掉 2.5KB 栈就把 argv/env 全踩成 0，
     * 表现就是 argc=1 而 argv[0] 是空串，随后 headless_shell 报
     * "Multiple targets are not supported"，或者 readlink("/proc/self/exe") 拿到空路径。
     *
     * 新布局（页内偏移，从高到低）：
     *   0x1000 .. blob_off : AT_RANDOM(16B) + argv0 + 参数 + env 字符串
     *   sp_off  .. blob_off: argc/argv/envp/auxv 指针数组
     *   往下都是栈空间，随便长。
     */
    strings_bytes += stk_str_len(argv0, 96u) + 1u;
    for (a = 0u; a < (uint64_t)extra_n; ++a) {
        strings_bytes += stk_str_len(extra_argv[a], 160u) + 1u;
    }
    strings_bytes += (uint64_t)sizeof(env_lib);   /* 含结尾 0 */
    strings_bytes += (uint64_t)sizeof(env_home);

    blob_off = VMM_PAGE_SIZE - strings_bytes;
    arrays_bytes = 8u * (argc_v + 23u);           /* argc + argv(+NULL) + envp(2+NULL) + auxv(18) */
    if (blob_off < arrays_bytes + 0x20u) {        /* 放不下就退化成"只有指针数组" */
        blob_off = VMM_PAGE_SIZE;
        strings_bytes = 0u;
    }
    sp_off = (blob_off - arrays_bytes) & ~(uint64_t)0xFu;
    sp = (uint64_t *)(void *)(mem + sp_off);
    off = blob_off;

    /* AT_RANDOM：16 个非零字节，glibc 的 stack guard 来源。 */
    for (i = 0u; i < 16u; ++i) {
        mem[off + i] = (uint8_t)(0xA5u ^ (uint8_t)(i * 17u));
    }
    off += 16u;

    sp[0] = argc_v;
    {
        uint64_t len = stk_str_len(argv0, 96u);
        for (i = 0u; i < len; ++i) {
            mem[off + i] = (uint8_t)argv0[i];
        }
        mem[off + len] = '\0';
        sp[1] = page_va + off;
        off += len + 1u;
    }
    for (a = 0u; a < (uint64_t)extra_n; ++a) {
        const char *s = extra_argv[a];
        uint64_t len = stk_str_len(s, 160u);
        for (i = 0u; i < len; ++i) {
            mem[off + i] = (uint8_t)s[i];
        }
        mem[off + len] = '\0';
        sp[2u + a] = page_va + off;
        off += len + 1u;
    }
    sp[1u + argc_v] = 0u;                 /* argv[argc] == NULL */

    /* envp */
    {
        uint64_t e0 = off;
        for (i = 0u; env_lib[i] != '\0'; ++i) {
            mem[off + i] = (uint8_t)env_lib[i];
        }
        mem[off + i] = '\0';
        off += i + 1u;
        sp[2u + argc_v] = page_va + e0;
        {
            uint64_t e1 = off;
            for (i = 0u; env_home[i] != '\0'; ++i) {
                mem[off + i] = (uint8_t)env_home[i];
            }
            mem[off + i] = '\0';
            off += i + 1u;
            sp[3u + argc_v] = page_va + e1;
        }
        sp[4u + argc_v] = 0u;             /* envp[2] == NULL */
    }

    aux = &sp[5u + argc_v];
    aux[0] = 6u;  aux[1] = VMM_PAGE_SIZE;        /* AT_PAGESZ */
    aux[2] = 3u;  aux[3] = img->phdr;            /* AT_PHDR */
    aux[4] = 4u;  aux[5] = img->phent;           /* AT_PHENT */
    aux[6] = 5u;  aux[7] = img->phnum;           /* AT_PHNUM */
    aux[8] = 9u;  aux[9] = (img->main_entry != 0u) ? img->main_entry : img->entry; /* AT_ENTRY */
    aux[10] = 7u; aux[11] = img->interp_base;    /* AT_BASE: 0 表示没有 interpreter */
    aux[12] = 31u; aux[13] = sp[1];              /* AT_EXECFN（= argv[0] 的字符串） */
    aux[14] = 25u; aux[15] = page_va + blob_off; /* AT_RANDOM */
    aux[16] = 0u;  aux[17] = 0u;                  /* AT_NULL */

    t->user_sp = page_va + sp_off;
}

/* 老路径：栈位固定在 64MB 窗口末尾、只有一页。 */
static void build_linux_stack(task_t *t, const char *argv0, const elf_image_t *img)
{
    build_linux_stack_at(t, argv0, (const char *const *)0, 0, img,
                         VMM_USER_BASE + VMM_USER_SPAN, t->stack_pa);
}

/*
 * [ADD] M6：按 ELF 文件建进程。跟 task_create_va 只差一处，但这一处最要紧：代码页不再由内核
 * 往里铺机器码，交给 elf_load_into() 按程序头逐段装进来。页数、内容、入口地址全来自那个外部
 * 编译出来的文件，内核从造程序变成装程序。
 */
static int task_create_elf_common(const char *name, const uint8_t *blob, uint64_t size,
                                  const uint8_t *interp_blob, uint64_t interp_size,
                                  elf_image_t *img)
{
    uint32_t i;
    task_t *t;
    uint8_t *ks;
    uint64_t stack_pa;

    if (!g_inited && task_init() != 0) {
        return -1;
    }

    for (i = 1u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE) {
            break;
        }
    }
    if (i == TASK_MAX) {
        err("task: no free TCB slot");
        return -1;
    }

    t = &g_tasks[i];

    if (t->kstack_base == 0u) {
        ks = (uint8_t *)phys_alloc_frames(TASK_KSTACK_BYTES / PHYS_PAGE_SIZE, 16u);
        if (ks == (uint8_t *)0) {
            err("task: no frames left for a kernel stack");
            return -1;
        }
        t->kstack_base = (uint64_t)(uintptr_t)ks;
        t->kstack_top = t->kstack_base + TASK_KSTACK_BYTES;
        kstack_seal(t);
    }

    if (!t->space_ready) {
        if (vmm_space_create(&t->space, VMM_USER_BASE) != 0) {
            err("task: no frames left for a 4-level page table");
            return -1;
        }

        /* 只先给用户栈一页；代码页由 ELF 装载器按需分配（这正是按段按页装载）。 */
        stack_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (stack_pa == 0u) {
            err("task: no frames left for the user stack page");
            return -1;
        }
        if (vmm_map_4k(&t->space,
                       VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE,
                       stack_pa, 1) != 0) {
            err("task: mapping the user stack page failed");
            return -1;
        }

        /* [N4.2b2a] 静态 glibc 的启动栈比裸 _start 用得多：给它 64KB。
         * [N6] 判定改成"动态链接就给"：原来按程序名前缀白名单，新程序忘了登记
         * 就只分一页栈——n6sys 正是栽在这，4KB 连 glibc 的 printf 都跑不完。
         * 静态 glibcdemo 没有 PT_INTERP，单独保留原来的名字分支。 */
        if ((interp_blob != (const uint8_t *)0 && interp_size != 0u) ||
            (name != (const char *)0 &&
             ((name[0] == 'g' && name[1] == 'l') ||
              (name[0] == 'd' && name[1] == 'y') ||
              (name[0] == 'p' && name[1] == 't') ||
              (name[0] == 'e' && name[1] == 'x') ||   /* [N5.3] execdyn */
              (name[0] == 'n' && name[1] == 'e') ||   /* [N5.4a] nettest */
              (name[0] == 'd' && name[1] == 'n') ||   /* [N5.4b] dnstest */
              (name[0] == 'e' && name[1] == 'v') ||   /* [N5.4c] eventtest */
              (name[0] == 't' && name[1] == 'i') ||   /* [N5.4d] timerfdtest */
              (name[0] == 's' && name[1] == 'i') ||   /* [N5.4d] sigtest */
              (name[0] == 'm' && name[1] == 'i') ||   /* [N5.5] minitest */
              (name[0] == 'm' && name[1] == 'm')))) {  /* [N5.2d] mmapbig */
            uint64_t k;
            for (k = 1u; k <= 15u; ++k) {
                uint64_t extra = (uint64_t)(uintptr_t)phys_alloc_frame();
                if (extra == 0u) {
                    err("task: no frames left for the glibc stack");
                    return -1;
                }
                if (vmm_map_4k(&t->space,
                               VMM_USER_BASE + VMM_USER_SPAN - (k + 1u) * VMM_PAGE_SIZE,
                               extra, 1) != 0) {
                    err("task: mapping the extended user stack failed");
                    return -1;
                }
            }
        }

        t->stack_pa = stack_pa;
        t->space_ready = 1u;
    }

    /* 真正的装载：段 -> 页 -> 帧 -> 拷贝 -> 清 .bss */
    if (elf_load_into(&t->space, blob, size, img) != 0) {
        err("task: ELF load failed");
        plain(elf_last_error());
        t->state = TASK_FREE;
        return -1;
    }

    /* [N4.2b] 有 PT_INTERP 时，再把 interpreter 装进同一个地址空间。
     * 本版先验证交棒：main 停在 e_entry，boot 到 interp，auxv 里
     * AT_ENTRY 指 main、AT_BASE 指 interp。真正 ld.so 的共享库装载留给下一步。 */
    if (img->has_interp != 0u) {
        elf_image_t interp_img;
        if (interp_blob == (const uint8_t *)0 || interp_size == 0u) {
            err("task: PT_INTERP found, but no interpreter blob was supplied");
            t->state = TASK_FREE;
            return -1;
        }
        if (elf_load_at(&t->space, interp_blob, interp_size,
                        VMM_USER_BASE + 0x300000u, 1, &interp_img) != 0) {
            err("task: interpreter load failed");
            plain(elf_last_error());
            t->state = TASK_FREE;
            return -1;
        }
        img->main_entry = img->entry;
        img->interp_entry = interp_img.entry;
        img->interp_base = interp_img.load_base;
        img->entry = interp_img.entry;   /* 第一次进 ring3 从 interpreter 开始 */
    }

    t->pid = i;
    t->parent_pid = TASK_NO_PARENT;   /* [M7] 内核造出来的任务没有父进程 */
    t->has_wait_code = 0u;
    t->fds = t->fd_storage;                 /* [N2.4] 新进程用私有 fd 表 */
    t->sig_handler = t->sig_handler_storage;
    file_table_init(t->fds, ZH_MAX_FDS);   /* [M9] 新进程没有任何打开的文件 */
    t->name = name;
    t->state = TASK_READY;
    t->cr3 = t->space.cr3;
    t->user_base = VMM_USER_BASE;
    t->entry = img->entry;
    t->code_pa = vmm_probe(&t->space, img->entry & ~0xFFFULL);
    build_linux_stack(t, name, img);   /* [N4.2a] 铺 Linux 初始栈，rsp/argv/auxv */
    t->ticks = 0u;
    t->switches = 0u;
    t->exit_code = 0;
    t->fault_vector = 0;
    t->fault_addr = 0u;
    t->fault_rip = 0u;
    t->fault_error = 0u;
    t->sig_pending = 0u;   /* [ADD] M17 */
    t->term_sig = 0u;      /* [ADD] M17 */
    t->sig_mask = 0u;      /* [ADD] M17 */
    t->foreground = 0u;    /* [ADD] M17 */
    t->sig_in_handler = 0u;                /* [ADD] M18 */
    t->sig_linux_frame = 0u;               /* [N5.4d] */
    t->sig_handling = 0u;                  /* [ADD] M18 */
    t->tramp_pa = 0u;                      /* [ADD] M18：蹦床页延迟到第一次送达时才建 */
    t->sigalt_sp = 0u;                     /* [N5.4d] 没设备用栈 */
    t->sigalt_size = 0u;
    t->sigalt_flags = 0u;
    for (i = 0u; i < ZH_SIG_MAX; ++i) {     /* [ADD] M18：新进程没有任何 handler */
        t->sig_handler[i] = 0u;
        t->sig_flags[i] = 0u;
        t->sig_restorer[i] = 0u;
    }
    t->frame = make_boot_frame(t, t->entry, t->user_sp);

    ++g_created;
    return (int)t->pid;   /* 不能 return i：上面的 sig_handler 循环已经把 i 跑成了 32 */
}

int task_create_elf(const char *name, const uint8_t *blob, uint64_t size,
                    elf_image_t *img)
{
    return task_create_elf_common(name, blob, size,
                                  (const uint8_t *)0, 0u, img);
}

int task_create_elf_dyn(const char *name, const uint8_t *blob, uint64_t size,
                        const uint8_t *interp_blob, uint64_t interp_size,
                        elf_image_t *img)
{
    return task_create_elf_common(name, blob, size,
                                  interp_blob, interp_size, img);
}

/* [N6] 从 ramfs 节点建进程：主程序走 elf_load_node（只登记文件 VMA、不预读），
 * 栈放到 1GB arena 顶部。chrome-headless-shell 的段一直到 216MB，老栈位
 * （64MB 末尾）会被第一个 PT_LOAD 段直接盖掉，所以这条路径必须换栈位。
 * interp 仍用内核里的 ld.so blob（几百 KB，预装没问题），装到 arena 高处
 * （0x3F000000），避开 chrome 的 0..216MB 区段。 */
int task_create_elf_node(const char *name, ramfs_node_t *main_node,
                         ramfs_node_t *interp_node,
                         const char *const *extra_argv, int extra_n,
                         elf_image_t *img)
{
    uint32_t i;
    task_t *t;
    uint8_t *ks;
    uint64_t stack_top_pa = 0u;
    uint64_t k;
    /* [N6] 栈和解释器都不能放在 mmap 会分配的地方：匿名/文件 mmap 从
     * VMM_USER_HEAP_BASE(0x60000000) 往上长，1GB arena 顶（0x7FFFF000）本来是
     * 栈顶，chrome 映射几百 MB 库之后正好把栈踩掉 —— 表现是随机 CHECK/野指针
     * （pid1 停在 0x449fb977 的 lock decl (%rax)）。栈改到堆区正下方，
     * 解释器改到 0x4E000000（chrome 镜像最高 0x4D112DC8，堆区 0x60000000）。 */
    const uint64_t stack_top_va = VMM_USER_HEAP_BASE;
    const uint64_t interp_base = VMM_USER_BASE + 0x0E000000u;

    if (!g_inited && task_init() != 0) {
        return -1;
    }
    if (main_node == (ramfs_node_t *)0 || img == (elf_image_t *)0) {
        err("task: bad node");
        return -1;
    }

    for (i = 1u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE) {
            break;
        }
    }
    if (i == TASK_MAX) {
        err("task: no free TCB slot");
        return -1;
    }
    t = &g_tasks[i];

    if (t->kstack_base == 0u) {
        ks = (uint8_t *)phys_alloc_frames(TASK_KSTACK_BYTES / PHYS_PAGE_SIZE, 16u);
        if (ks == (uint8_t *)0) {
            err("task: no frames left for a kernel stack");
            return -1;
        }
        t->kstack_base = (uint64_t)(uintptr_t)ks;
        t->kstack_top = t->kstack_base + TASK_KSTACK_BYTES;
        kstack_seal(t);
    }

    if (!t->space_ready) {
        if (vmm_space_create(&t->space, VMM_USER_BASE) != 0) {
            err("task: no frames left for a 4-level page table");
            return -1;
        }
        /* [N6] 1MB 栈（256 页）：原来只有 64KB，chrome 主线程的 operator new
         * 一深就踩出栈底（实测 cr2=0x5ffeff98，正好比栈底低 104 字节，#PF err=6）。 */
        for (k = 1u; k <= 256u; ++k) {
            uint64_t pa = (uint64_t)(uintptr_t)phys_alloc_frame();
            if (pa == 0u) {
                err("task: no frames left for the user stack");
                return -1;
            }
            if (vmm_map_4k(&t->space, stack_top_va - k * VMM_PAGE_SIZE, pa, 1) != 0) {
                err("task: mapping the user stack failed");
                return -1;
            }
            if (k == 1u) {
                stack_top_pa = pa;
            }
        }
        t->stack_pa = stack_top_pa;
        t->space_ready = 1u;
        /* [N6] 记下主栈窗口：初始 1MB，缺页时向下最多长到 16MB。 */
        task_stack_range_set(stack_top_va,
                             stack_top_va - 256u * VMM_PAGE_SIZE);
    }

    if (elf_load_node(&t->space, main_node, VMM_USER_BASE, img) != 0) {
        err("task: ELF load from node failed");
        plain(elf_last_error());
        t->state = TASK_FREE;
        return -1;
    }

    if (img->has_interp != 0u) {
        elf_image_t interp_img;
        const uint8_t *ib;
        uint64_t is;

        if (interp_node == (ramfs_node_t *)0 || interp_node->data == 0) {
            err("task: PT_INTERP found, but no interpreter bytes");
            t->state = TASK_FREE;
            return -1;
        }
        ib = interp_node->data;
        is = interp_node->size;
        if (elf_load_at(&t->space, ib, is, interp_base, 1, &interp_img) != 0) {
            err("task: interpreter load failed");
            plain(elf_last_error());
            t->state = TASK_FREE;
            return -1;
        }
        img->main_entry = img->entry;
        img->interp_entry = interp_img.entry;
        img->interp_base = interp_img.load_base;
        img->entry = interp_img.entry;
    }

    t->pid = i;
    t->parent_pid = TASK_NO_PARENT;
    t->has_wait_code = 0u;
    t->fds = t->fd_storage;
    t->sig_handler = t->sig_handler_storage;
    file_table_init(t->fds, ZH_MAX_FDS);
    t->name = name;
    t->state = TASK_READY;
    t->cr3 = t->space.cr3;
    t->user_base = VMM_USER_BASE;
    t->entry = img->entry;
    t->code_pa = vmm_probe(&t->space, img->entry & ~0xFFFULL);
    build_linux_stack_at(t, name, extra_argv, extra_n, img, stack_top_va, t->stack_pa);
    t->ticks = 0u;
    t->switches = 0u;
    t->exit_code = 0;
    t->fault_vector = 0;
    t->fault_addr = 0u;
    t->fault_rip = 0u;
    t->fault_error = 0u;
    t->sig_pending = 0u;
    t->term_sig = 0u;
    t->sig_mask = 0u;
    t->foreground = 0u;
    t->sig_in_handler = 0u;
    t->sig_linux_frame = 0u;
    t->sig_handling = 0u;
    t->tramp_pa = 0u;
    t->sigalt_sp = 0u;
    t->sigalt_size = 0u;
    t->sigalt_flags = 0u;
    for (i = 0u; i < ZH_SIG_MAX; ++i) {
        t->sig_handler[i] = 0u;
        t->sig_flags[i] = 0u;
        t->sig_restorer[i] = 0u;
    }
    t->frame = make_boot_frame(t, t->entry, t->user_sp);

    ++g_created;
    return (int)t->pid;
}

/* [M7] fork / wait：进程第一次能"生"出自己                          */


static void schedule_away(void) __attribute__((noreturn));   /* 定义在下面的调度器段 */

static uint32_t g_fork_count;
static uint32_t g_wait_count;
static uint32_t g_exec_count;   /* [M8] */


/* [N6 b64] 取当前任务最近第 back 条用户态 rip（0 = 最近一条）。
 * 静默 exit_group 的子进程就靠它给药：127 之前它最后停在哪个函数。 */
uint64_t task_last_user_rip(uint32_t back)
{
    uint32_t pos;

    if (g_current < 0 || g_current >= (int)TASK_MAX || back >= 16u) {
        return 0u;
    }
    pos = (g_rip_pos[g_current] + 16u - 1u - back) & 15u;
    return g_rip_ring[g_current][pos];
}

uint32_t task_current_pid(void)
{
    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return TASK_NO_PARENT;
    }
    return (uint32_t)g_current;
}

uint32_t task_fork_count(void)
{
    return g_fork_count;
}

uint32_t task_wait_count(void)
{
    return g_wait_count;
}

uint32_t task_last_wait_pid(void)
{
    return g_last_wait_pid;
}

uint32_t task_thread_count(void)
{
    return g_thread_count;
}

void task_set_exec_verbose(int on)
{
    g_exec_verbose = (on != 0) ? 1 : 0;
}

int task_exec_verbose_enabled(void)
{
    return g_exec_verbose;
}

uint32_t task_reclaim_space_count(void)
{
    return g_reclaim_spaces;
}

uint32_t task_reclaim_page_count(void)
{
    return g_reclaim_pages;
}

uint32_t task_exec_count(void)
{
    return g_exec_count;
}

zfile_t *task_current_fds(void)
{
    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return (zfile_t *)0;
    }
    return g_tasks[g_current].fds;
}

int task_fork_current(struct regs *r)
{
    task_t *parent;
    task_t *child;
    struct regs *cframe;
    uint8_t *ks;
    uint32_t i;
    uint32_t pages = 0u;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX ||
        r == (struct regs *)0) {
        err("fork: no current task");
        return -1;
    }
    parent = &g_tasks[g_current];
    if (!parent->space_ready) {
        err("fork: the parent has no private address space");
        return -1;
    }

    for (i = 1u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE) {
            break;
        }
    }
    if (i == TASK_MAX) {
        err("fork: no free TCB slot (TASK_MAX is 64)");
        return -1;
    }
    child = &g_tasks[i];

    if (child->kstack_base == 0u) {
        ks = (uint8_t *)phys_alloc_frames(TASK_KSTACK_BYTES / PHYS_PAGE_SIZE, 16u);
        if (ks == (uint8_t *)0) {
            err("fork: no frames left for a kernel stack");
            return -1;
        }
        child->kstack_base = (uint64_t)(uintptr_t)ks;
        child->kstack_top = child->kstack_base + TASK_KSTACK_BYTES;
        kstack_seal(child);
    }

    /* 1) 复制地址空间（整页拷贝，不用 COW） */
    if (vmm_space_clone(&child->space, &parent->space, &pages) != 0) {
        err("fork: could not clone the address space");
        return -1;
    }
    child->space_ready = 1u;
    child->cr3 = child->space.cr3;
    child->user_base = parent->user_base;
    child->user_sp = parent->user_sp;
    child->entry = parent->entry;
    child->code_pa = vmm_probe(&child->space, parent->entry & ~0xFFFULL);
    child->stack_pa = vmm_probe(&child->space,
                                VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE);

    /*
     * 子进程的现场直接复制父进程此刻的中断帧，只把 rax 改成 0。这是 fork 的关键：
     * 父子拿的是同一份寄存器快照，所以两边都从 int 0x80 的下一条继续，区别只有返回值
     * （父=子进程 pid，子=0）。Linux 的 copy_thread 也是复制 pt_regs 再把 ax 置 0。
     */
    cframe = (struct regs *)(uintptr_t)(child->kstack_top - sizeof(struct regs));
    *cframe = *r;
    cframe->rax = 0u;
    child->frame = (uint64_t)(uintptr_t)cframe;

    child->pid = i;
    child->name = parent->name;
    child->state = TASK_READY;
    child->ticks = 0u;
    child->switches = 0u;
    child->exit_code = 0;
    child->fault_vector = 0;
    child->fault_addr = 0u;
    child->fault_rip = 0u;
    child->fault_error = 0u;
    child->parent_pid = parent->pid;
    child->has_wait_code = 0u;
    child->linux_wait_status = 0u;
    child->linux_wait_pid = 0u;
    child->linux_wait_active = 0u;
    /* [N5.3] fork 出来的进程要继承父进程的 FS 基址：动态 glibc 的 errno/TLS
     * 全在 fs:[...]，少了这一行子进程一回用户态就会在栈/TCB 上跑飞。 */
    child->fs_base = parent->fs_base;
    child->is_thread = 0u;
    child->tgid = (uint32_t)i;
    /* [M9] 子进程继承父进程的 fd 表（Linux：fork 之后父子共享同一批打开的文件） */
    child->fds = child->fd_storage;       /* [N2.4] fork 不共享 fd 表，只复制内容 */
    child->sig_handler = child->sig_handler_storage;
    file_table_clone(child->fds, parent->fds, ZH_MAX_FDS);
    lx_sp_retain_table(child->fds, ZH_MAX_FDS);   /* [N6] socketpair 端点多一份引用 */

    /* [ADD] M18：信号相关状态。handler 表继承，Linux 的 fork 也一样，除非 handler 是
     * exec 之后装的；pending 清空，没送出去的信号是投给父进程的，不该跟着复制；
     * sig_frame / in_handler 清零，子进程此刻不在 handler 里。 */
    for (i = 0u; i < ZH_SIG_MAX; ++i) {
        child->sig_handler[i] = parent->sig_handler[i];
        child->sig_flags[i] = parent->sig_flags[i];
        child->sig_restorer[i] = parent->sig_restorer[i];
    }
    i = (uint32_t)child->pid;             /* 上面那个循环用掉了 i，这里必须还原成子进程 pid */
    child->sig_pending = 0u;
    child->sig_mask = parent->sig_mask;
    child->term_sig = 0u;
    child->foreground = 0u;
    child->sig_in_handler = 0u;
    child->sig_handling = 0u;
    child->tramp_pa = vmm_probe(&child->space,
                                VMM_USER_BASE + VMM_USER_SPAN - 2u * VMM_PAGE_SIZE);
    child->sigalt_sp = parent->sigalt_sp;       /* [N5.4d] fork 继承备用栈设置 */
    child->sigalt_size = parent->sigalt_size;
    child->sigalt_flags = 0u;
    child->sig_linux_frame = parent->sig_linux_frame;

    ++g_created;
    ++g_fork_count;

    if (g_exec_verbose) {          /* [M14] fork 的日志也走同一个开关 */
        sh_print(SH_PLAIN, "[kernel] fork: pid ");
        sh_print_u32(SH_PLAIN, parent->pid);
        sh_print(SH_PLAIN, " -> pid ");
        sh_print_u32(SH_PLAIN, i);
        sh_print(SH_PLAIN, "  copied pages=");
        sh_print_u32(SH_PLAIN, pages);
        sh_print(SH_PLAIN, "  child cr3=");
        show_hex64(child->cr3);
        sh_newline();
    }

    /* [N5.3 fix] COW 之后父进程自己的 PTE 已被改成只读+COW，但 TLB 里还留着
     * 可写的陈旧项。不刷新的话，父进程继续写栈不会触发 COW，父子就会共享
     * 同一帧——子进程 fork 后一写栈就踩了父进程的栈，父进程返回时 glibc 的
     * 栈 canary 已经变了，于是 "stack smashing detected"。重载 CR3 冲掉 TLB。 */
    vmm_load_cr3(parent->cr3);

    return (int)child->pid;   /* [ADD] M18：同理，不能用被 handler 循环/日志用过的 i */
 }

/* [N2.1] clone：共享地址空间的线程 TCB。
 * 和 fork 的关键差别：不复制页表，子线程直接继承父线程的 CR3 / user_base；
 * 只复制中断帧并把 rsp 换成调用者给的线程栈，rax 置 0。Linux 的 copy_thread()
 * 对 CLONE_VM 的线程也是这样做的。
 */
int task_clone_current(struct regs *r, uint64_t flags, uint64_t child_stack,
                       uint64_t tls, uint64_t clear_child_tid)
{
    task_t *parent;
    task_t *child;
    struct regs *cframe;
    uint8_t *ks;
    uint32_t i;

    #define CLONE_VM 0x00000100u
    #define CLONE_CHILD_SETTID 0x01000000u
    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX ||
        r == (struct regs *)0) {
        err("clone: no current task");
        return -1;
    }
    /* [N5.2d] glibc fork() 走 clone(SIGCHLD) 而不是 clone(CLONE_VM)；
     * 没有 CLONE_VM 就是进程复制，直接复用 M7 的 fork 路径（含高区 VMA/COW）。 */
    if ((flags & CLONE_VM) == 0u) {
        return task_fork_current(r);
    }
    if (child_stack == 0u) {
        err("clone: CLONE_VM thread needs a child stack");
        return -1;
    }
    parent = &g_tasks[g_current];

    for (i = 1u; i < TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE) {
            break;
        }
    }
    if (i == TASK_MAX) {
        err("clone: no free TCB slot (TASK_MAX is 64)");
        return -1;
    }
    child = &g_tasks[i];

    if (child->kstack_base == 0u) {
        ks = (uint8_t *)phys_alloc_frames(TASK_KSTACK_BYTES / PHYS_PAGE_SIZE, 16u);
        if (ks == (uint8_t *)0) {
            err("clone: no frames left for a kernel stack");
            return -1;
        }
        child->kstack_base = (uint64_t)(uintptr_t)ks;
        child->kstack_top = child->kstack_base + TASK_KSTACK_BYTES;
        kstack_seal(child);
    }

    /* 共享地址空间：不复制 space，只借用父线程的 CR3。space_ready=0 表示
     * "这个 TCB 不拥有页表"，退出时不能回收父线程的空间。 */
    child->space_ready = 0u;
    child->cr3 = parent->cr3;
    child->user_base = parent->user_base;
    child->user_sp = child_stack;
    child->entry = parent->entry;
    child->code_pa = parent->code_pa;
    child->stack_pa = parent->stack_pa;
    child->is_thread = 1u;
    child->tgid = (parent->is_thread != 0u) ? parent->tgid : parent->pid;
    child->fs_base = tls;
    child->clear_child_tid = clear_child_tid;

    cframe = (struct regs *)(uintptr_t)(child->kstack_top - sizeof(struct regs));
    *cframe = *r;
    cframe->rax = 0u;
    cframe->rsp = child_stack;
    child->frame = (uint64_t)(uintptr_t)cframe;

    child->pid = i;
    child->name = parent->name;
    child->state = TASK_READY;
    child->ticks = 0u;
    child->switches = 0u;
    child->exit_code = 0;
    child->fault_vector = 0;
    child->fault_addr = 0u;
    child->fault_rip = 0u;
    child->fault_error = 0u;
    child->parent_pid = TASK_NO_PARENT;   /* 线程不是 wait() 的子进程 */
    child->has_wait_code = 0u;
    child->linux_wait_status = 0u;
    child->linux_wait_pid = 0u;
    child->linux_wait_active = 0u;
    /* [N2.4] CLONE_FILES / CLONE_SIGHAND：线程直接共用父线程的指针，
     * 不复制表；这样 open/close 和 signal() 对所有线程立刻可见。 */
    child->fds = parent->fds;
    child->sig_handler = parent->sig_handler;
    {
        uint32_t k;                       /* [N5.4d] 线程共享 handler，但 flags/restorer 是值表 */
        for (k = 0u; k < ZH_SIG_MAX; ++k) {
            child->sig_flags[k] = parent->sig_flags[k];
            child->sig_restorer[k] = parent->sig_restorer[k];
        }
    }

    /* CLONE_CHILD_SETTID：把线程 id 写进用户给的 ctid，pthread_join 靠它判断线程
     * 有没有退出；退出时 CLONE_CHILD_CLEARTID 再清零并 futex_wake。 */
    if ((flags & CLONE_CHILD_SETTID) != 0u && clear_child_tid != 0u &&
        user_word_ok(clear_child_tid)) {
        *(uint32_t *)(uintptr_t)clear_child_tid = child->pid;
    }

    i = (uint32_t)child->pid;
    child->sig_pending = 0u;
    child->sig_mask = parent->sig_mask;
    child->term_sig = 0u;
    child->foreground = 0u;
    child->sig_in_handler = 0u;
    child->sig_handling = 0u;
    child->tramp_pa = parent->tramp_pa;
    child->sigalt_sp = parent->sigalt_sp;
    child->sigalt_size = parent->sigalt_size;
    child->sigalt_flags = 0u;
    child->sig_linux_frame = parent->sig_linux_frame;

    ++g_created;
    ++g_thread_count;

    if (g_exec_verbose) {
        sh_print(SH_PLAIN, "[kernel] clone: pid ");
        sh_print_u32(SH_PLAIN, parent->pid);
        sh_print(SH_PLAIN, " -> tid ");
        sh_print_u32(SH_PLAIN, i);
        sh_print(SH_PLAIN, "  shared cr3=");
        show_hex64(child->cr3);
        sh_newline();
    }

    return (int)child->pid;
}

/* [N2.2] futex 的最小实现：只做 FUTEX_WAIT / FUTEX_WAKE。
 * 单 CPU 上没有真正的原子性竞争，先检查用户字的值，再挂起；唤醒者把
 * 阻塞线程的帧从 TASK_FUTEX 拉回 READY，并把 rax 写 0（Linux 的 0 = 被唤醒）。
 */
static int user_word_ok(uint64_t addr)
{
    uint64_t heap_end = VMM_USER_HEAP_BASE + VMM_USER_HEAP_SPAN;

    (void)heap_end;
    /* libc 的 futex 常落在匿名堆窗口，不只看主窗口。 */
    if (addr >= VMM_USER_BASE && addr + 4u <= VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
        return 1;
    }
    if (addr >= VMM_USER_HEAP_BASE && addr + 4u <= heap_end) {
        return 1;
    }
    /* [N5.2d] glibc 的 futex/TLS 也可能落在大 mmap 高区。 */
    if (addr >= VMM_HIGH_BASE && addr + 4u <= VMM_HIGH_END) {
        return 1;
    }
    /* N1/N2 的旧自检仍用 identity 映射的 2MB 物理窗口（user_base 不是
     * VMM_USER_BASE）。arch_prctl GET_FS 和旧 futex 测试都落在这里。 */
    if (g_active && g_current >= 0 && g_current < (int)TASK_MAX) {
        uint64_t ubase = g_tasks[g_current].user_base;
        if (ubase != 0u && addr >= ubase &&
            addr + 4u <= ubase + TASK_USER_WINDOW) {
            return 1;
        }
    }
    return 0;
}

/* [N6] futex 带超时的等待：Chrome 里 base::ConditionVariable / TimedWait 普遍
 * 靠 FUTEX_WAIT 的 timeout 兜底。老实现把 timeout 整个忽略，任何"等 1ms 之后
 * 继续"的路径都会变成永久阻塞——这正是 headless 卡在 futex 上再也不动的
 * 直接原因之一。这里把 timespec 换算成 100Hz 的全局 tick（1 tick = 10ms），
 * 由 sched_tick 扫一遍到点的线程并以 ETIMEDOUT(-110) 唤醒。
 * absolute=1（FUTEX_WAIT_BITSET）时 timespec 是 CLOCK_MONOTONIC 绝对时间，
 * 与 g_watch_total（自启动起的 tick）同一原点。 */
static unsigned long g_watch_total;      /* 真正的定义在文件末尾附近，先声明 */

static uint64_t futex_deadline_from(uint64_t tp, uint32_t absolute)
{
    uint64_t sec;
    uint64_t nsec;
    uint64_t ticks;

    if (tp == 0u) {
        return 0u;                       /* NULL = 无限等待 */
    }
    sec = *(volatile uint64_t *)(uintptr_t)tp;
    nsec = *(volatile uint64_t *)(uintptr_t)(tp + 8u);
    if (nsec > 999999999ull) {
        nsec = 999999999ull;
    }
    ticks = sec * 100ull + nsec / 10000000ull;
    if (ticks == 0u) {
        ticks = 1u;                      /* 0 已被"无限"占用，最少等 1 tick */
    }
    if (absolute != 0u) {
        return ticks;                    /* 已经是绝对 tick 值 */
    }
    return (uint64_t)g_watch_total + ticks;
}

int task_futex_wait_current(struct regs *r, uint64_t uaddr, uint64_t val,
                            uint64_t timeout, uint32_t absolute, uint32_t bits)
{    task_t *cur;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX ||
        r == (struct regs *)0) {
        return -1;
    }
    if (!user_word_ok(uaddr)) {
        return -1;
    }
    if (*(volatile uint32_t *)(uintptr_t)uaddr != (uint32_t)val) {
        return -11;                    /* Linux 的 -EAGAIN：值已经变了 */
    }

    cur = &g_tasks[g_current];
    cur->frame = (uint64_t)(uintptr_t)r;
    cur->futex_addr = uaddr;
    cur->futex_waiting = 1u;
    cur->futex_deadline = futex_deadline_from(timeout, absolute);
    cur->futex_bits = (bits == 0u) ? 0xFFFFFFFFu : bits;
    /* 绝对时间已经过点的，Linux 直接返回 ETIMEDOUT，不会挂一次再醒。 */
    if (absolute != 0u && cur->futex_deadline != 0u &&
        cur->futex_deadline <= (uint64_t)g_watch_total) {
        cur->futex_waiting = 0u;
        cur->futex_addr = 0u;
        cur->futex_deadline = 0u;
        cur->futex_bits = 0u;
        return -110;
    }
    cur->state = TASK_FUTEX;
    /* [N7] 原子性补丁。Linux 的 FUTEX_WAIT 把"比对用户字 + 挂到桶队列"放在同一把
     * 桶锁里完成；我们是先比对、再改 state，中间留了一个窗口：如果唤醒方恰好在这个
     * 窗口里完成 store(新值) + wake，唤醒循环扫不到任何人（我们还没挂上），
     * 之后用户字虽然变了，但已经没有任何人会再来叫我们 —— 永久睡死。
     *
     * 615 秒那轮就是死在这里：chrome 主线程在 SimpleThread::Start() 里等
     * start_event_，sandbox_ipc_thread 已经跑进 Run() 并 wake 过一次，
     * 主线程却停在 WaitableEvent::Wait 上，整个进程只剩 2 个任务。
     *
     * 解法是入队之后再比一次。唤醒方的顺序一定是"先写用户字，再 wake"，于是：
     *   - 写值在入队之前 → 这次复查看得见，回 EAGAIN，用户态自己重新判断；
     *   - 写值在入队之后 → 紧接着的 wake 一定能扫到我们。
     * 两种情况都不会丢。 */
    if (cur->futex_waiting == 0u) {
        return 0;                      /* 已经被 waker 叫醒，rax 已经是 0 */
    }
    if (*(volatile uint32_t *)(uintptr_t)uaddr != (uint32_t)val) {
        cur->state = TASK_RUNNING;
        cur->futex_waiting = 0u;
        cur->futex_addr = 0u;
        cur->futex_deadline = 0u;
        cur->futex_bits = 0u;
        return -11;
    }
    r->rax = 0u;                       /* 被唤醒时看到 0 */
    schedule_away();                   /* 不返回 */
    return 0;                          /* 不可达 */
}

/* [N6] FUTEX_WAIT_BITSET / WAKE_BITSET 的掩码语义：只有当等待者的掩码与
 * 唤醒者的掩码相交时才允许叫醒。以前一律唤醒，Chrome 的 ThreadPool
 * JobTaskSource 会把这种"多余的醒"当成状态变化，走到它的 NOTREACHED 分支
 * （崩在 0x2d48518 那个 int3 上）。 */
static uint32_t futex_wake_mask(uint64_t uaddr, uint32_t count, uint32_t bits)
{
    uint32_t i;
    uint32_t woken = 0u;

    for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
        task_t *t = &g_tasks[i];
        if (t->state != TASK_FUTEX || t->futex_addr != uaddr ||
            t->futex_waiting == 0u) {
            continue;
        }
        if ((t->futex_bits & bits) == 0u) {
            continue;
        }
        t->futex_waiting = 0u;
        t->futex_addr = 0u;
        t->futex_deadline = 0u;
        t->futex_bits = 0u;
        t->state = TASK_READY;
        if (t->frame != 0u) {
            ((struct regs *)(uintptr_t)t->frame)->rax = 0u;
        }
        ++woken;
        if (count != 0u && woken >= count) {
            break;
        }
    }
    return woken;
}

uint32_t task_futex_wake(uint64_t uaddr, uint32_t count)
{
    return futex_wake_mask(uaddr, count, 0xFFFFFFFFu);
}

/* [N6] FUTEX_REQUEUE / FUTEX_CMP_REQUEUE：glibc 的 pthread_cond_broadcast 在
 * 把等待者从一个代（G1）整体交给下一段时会 requeue，把等待者搬到另一个
 * futex 字上。老实现把未知 op 一律当成功返回 0，函数"看起来"成功但没有任何
 * 线程被搬走或唤醒 —— broadcast 之后的等待线程就永远睡死。
 * 语义：先唤醒最多 nr_wake 个 wait(uaddr) 的线程，再把最多 nr_requeue 个
 * 剩下的一起挪到 uaddr2 继续睡，返回"唤醒+搬走"的总数。 */
uint32_t task_futex_requeue(uint64_t uaddr, uint32_t nr_wake, uint64_t uaddr2,
                            uint32_t nr_requeue)
{
    uint32_t i;
    uint32_t woken = 0u;
    uint32_t moved = 0u;

    for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
        task_t *t = &g_tasks[i];
        if (t->state != TASK_FUTEX || t->futex_addr != uaddr ||
            t->futex_waiting == 0u) {
            continue;
        }
        if ((t->futex_bits & 0xFFFFFFFFu) == 0u) {
            continue;
        }
        if (nr_wake != 0u && woken < nr_wake) {
            t->futex_waiting = 0u;
            t->futex_addr = 0u;
            t->futex_deadline = 0u;
            t->futex_bits = 0u;
            t->state = TASK_READY;
            if (t->frame != 0u) {
                ((struct regs *)(uintptr_t)t->frame)->rax = 0u;
            }
            ++woken;
            continue;
        }
        if (nr_requeue != 0u && moved < nr_requeue) {
            t->futex_addr = uaddr2;      /* 只换等待地址，状态还是 TASK_FUTEX */
            ++moved;
            continue;
        }
        break;
    }
    return woken + moved;
}

uint32_t task_futex_wake_bits(uint64_t uaddr, uint32_t count, uint32_t bits)
{
    return futex_wake_mask(uaddr, count, (bits == 0u) ? 0xFFFFFFFFu : bits);
}

/* [N6] 超时快照：中断上下文里打印会打断 IRQ0，先只存字段，等 task_run_all
 * 返回后在 shell 上下文里补打。 */
/* [N6] 每个线程最近 8 次 syscall 的（号, a, b）参数环：卡死时只看得到号
 * 是没用的，要看它最后想打开哪个路径、futex 在哪个地址上、write 写哪个 fd。 */
#define DBG_CALL_RING 8u
static uint64_t g_call_ring[TASK_MAX][DBG_CALL_RING][3];
static uint32_t g_call_pos[TASK_MAX];
static uint64_t g_dbg_calls[TASK_MAX][DBG_CALL_RING][3];

void task_dbg_set_call(uint64_t nr, uint64_t a, uint64_t b)
{
    uint32_t cur;
    uint32_t pos;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return;
    }
    cur = (uint32_t)g_current;
    pos = g_call_pos[cur] & (DBG_CALL_RING - 1u);
    g_call_ring[cur][pos][0] = nr;
    g_call_ring[cur][pos][1] = a;
    g_call_ring[cur][pos][2] = b;
    g_call_pos[cur] = (pos + 1u) & (DBG_CALL_RING - 1u);
}

static uint64_t g_dbg_snap[TASK_MAX][19];  /* pid,tgid,state,nr,futex,switches,user_rip,
                                            * rsp_ret, rbp_ret, user_rsp, 然后 8 层 rbp 链 */
/* [N6] 卡死时的活动轨迹：把每线程最近 12 次用户态 RIP 采样一起抄出来，
 * 静止线程会给出同一个地址/同一小段，空转线程会给出一个循环的地址集合。 */
static uint64_t g_dbg_rips[TASK_MAX][12];
static int g_dbg_snap_n;
static int g_dbg_snap_ready;

/* [N6] 在中断上下文（CR3 还是 chrome 的）里安全读一个用户态 8 字节：
 * 先用 vmm_probe 确认页在，再解引用。拿来从 rsp/rbp 里捞返回地址。 */
static uint64_t dbg_peek64(uint64_t va)
{
    vmm_space_t *sp;

    if (va < 0x1000ull || va >= 0x800000000000ull) {
        return 0u;
    }
    sp = vmm_current_space_ptr();
    if (sp == (vmm_space_t *)0) {
        return 0u;
    }
    if (vmm_probe(sp, va) == 0u || vmm_probe(sp, va + 7u) == 0u) {
        return 0u;
    }
    return *(volatile uint64_t *)(uintptr_t)va;
}

/* [N6] 阻塞在系统调用里的时候，用户栈上还留着调用链。把栈里落在 chrome
 * .text 窗口（0x4202c000–0x4c7cc3fc）的值捞出来当"穷人的 backtrace"，
 * 打印在 pwait 探针后面，用来定位到底卡在哪个模块。 */
void task_dbg_user_stack(int want)
{
    task_t *cur;
    struct regs *fr;
    uint64_t sp;
    int i;
    int shown = 0;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return;
    }
    cur = &g_tasks[g_current];
    fr = (struct regs *)(uintptr_t)cur->frame;
    if (fr == (struct regs *)0 || (fr->cs & 3u) != 3u) {
        return;
    }
    sp = fr->rsp;
    sh_print(SH_PLAIN, "  [ustk] rip=");
    show_hex64(fr->rip);
    sh_print(SH_PLAIN, " rsp=");
    show_hex64(sp);
    sh_print(SH_PLAIN, " chain:");
    for (i = 0; i < 768 && shown < want; ++i) {
        uint64_t v = dbg_peek64(sp + (uint64_t)i * 8u);
        if ((v >= 0x4202c000ull && v <= 0x4c7cc3fcu) ||
            (v >= 0x60000000ull && v <= 0x70000000ull) ||
            (v >= 0x04000000ull && v <= 0x10000000ull)) {
            sh_print(SH_PLAIN, " ");
            show_hex64(v);
            ++shown;
        }
    }
    sh_newline();
}

void task_dbg_set_nr(uint64_t nr){
    if (g_active && g_current >= 0 && g_current < (int)TASK_MAX) {
        g_tasks[g_current].dbg_nr = nr;
    }
}

/* [N6] 每次 syscall 入口把当前 regs 指针记下来：这样阻塞在 poll/futex 里
 * 也能拿到用户态 rsp/rip，去做"穷人的 backtrace"。 */
void task_dbg_set_frame(uint64_t frame)
{
    if (g_active && g_current >= 0 && g_current < (int)TASK_MAX) {
        g_tasks[g_current].frame = frame;
    }
}

void task_dbg_take_snapshot(void)
{
    int i;
    int n = 0;

    for (i = 0; i < (int)TASK_MAX && n < (int)TASK_MAX; ++i) {
        if (g_tasks[i].state == TASK_FREE || g_tasks[i].state == TASK_DEAD) {
            continue;
        }
        g_dbg_snap[n][0] = (uint64_t)g_tasks[i].pid;
        g_dbg_snap[n][1] = (uint64_t)g_tasks[i].tgid;
        g_dbg_snap[n][2] = (uint64_t)g_tasks[i].state;
        g_dbg_snap[n][3] = g_tasks[i].dbg_nr;
        g_dbg_snap[n][4] = (g_tasks[i].state == TASK_FUTEX)
                               ? g_tasks[i].futex_addr : 0u;
        g_dbg_snap[n][5] = (uint64_t)g_tasks[i].switches;
        g_dbg_snap[n][6] = g_tasks[i].dbg_rip;
        {
            uint32_t k;
            for (k = 0u; k < 12u; ++k) {
                uint32_t pos = (g_rip_pos[i] + 16u - 12u + k) & 15u;
                g_dbg_rips[n][k] = g_rip_ring[i][pos];
            }
        }
        {
            struct regs *fr = (struct regs *)(uintptr_t)g_tasks[i].frame;
            if (fr != (struct regs *)0 && (fr->cs & 3u) == 3u) {
                uint64_t bp = fr->rbp;
                int k;
                g_dbg_snap[n][7] = dbg_peek64(fr->rsp);      /* syscall 后的返回地址 */
                g_dbg_snap[n][8] = dbg_peek64(fr->rbp + 8u);  /* 当前函数的调用者 */
                g_dbg_snap[n][9] = fr->rsp;
                g_dbg_snap[n][18] = (g_tasks[i].state == TASK_FUTEX)
                                       ? dbg_peek64((g_tasks[i].futex_addr & ~7ull)) : 0u;
                /* rbp 链：往上 8 层，每层取 [rbp+8] 当返回地址。栈必须向高地址
                 * 走，出现不回走/越界就停。chrome 的调用栈混着 libc，只有这几层
                 * 才能看到 0x4xxxxxxx 段里的真正业务函数。 */
                for (k = 0; k < 8; ++k) {
                    uint64_t nbp;
                    if (bp < 0x1000ull || bp >= 0x800000000000ull) {
                        break;
                    }
                    g_dbg_snap[n][10 + k] = dbg_peek64(bp + 8u);
                    nbp = dbg_peek64(bp);
                    if (nbp <= bp || nbp >= 0x800000000000ull) {
                        break;
                    }
                    bp = nbp;
                }
            }
        }
        {
            uint32_t rp = g_call_pos[i] & (DBG_CALL_RING - 1u);
            uint32_t k;
            for (k = 0u; k < DBG_CALL_RING; ++k) {
                uint32_t src_i = (rp + k) & (DBG_CALL_RING - 1u);
                g_dbg_calls[n][k][0] = g_call_ring[i][src_i][0];
                g_dbg_calls[n][k][1] = g_call_ring[i][src_i][1];
                g_dbg_calls[n][k][2] = g_call_ring[i][src_i][2];
            }
        }
        ++n;
    }
    g_dbg_snap_n = n;
    g_dbg_snap_ready = 1;
}

void task_dbg_dump(void)
{
    int i;

    if (g_dbg_snap_ready == 0) {
        return;
    }
    g_dbg_snap_ready = 0;
    err("cr: stuck snapshot (pid tgid state nr futex)");
    for (i = 0; i < g_dbg_snap_n; ++i) {
        sh_print(SH_PLAIN, "  [stuck] pid=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_dbg_snap[i][0]);
        sh_print(SH_PLAIN, " tgid=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_dbg_snap[i][1]);
        sh_print(SH_PLAIN, " st=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_dbg_snap[i][2]);
        sh_print(SH_PLAIN, " nr=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_dbg_snap[i][3]);
        sh_print(SH_PLAIN, " futex=");
        show_hex64(g_dbg_snap[i][4]);
        sh_print(SH_PLAIN, " sw=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_dbg_snap[i][5]);
        sh_print(SH_PLAIN, " urip=");
        show_hex64(g_dbg_snap[i][6]);
        sh_newline();
        sh_print(SH_PLAIN, "          ret=");
        show_hex64(g_dbg_snap[i][7]);
        sh_print(SH_PLAIN, " call=");
        show_hex64(g_dbg_snap[i][8]);
        sh_print(SH_PLAIN, " lock=");
        show_hex64(g_dbg_snap[i][18]);
        sh_print(SH_PLAIN, " rsp=");
        show_hex64(g_dbg_snap[i][9]);
        sh_newline();
        {
            int k;
            sh_print(SH_PLAIN, "          chain=");
            for (k = 0; k < 8; ++k) {
                uint64_t v = g_dbg_snap[i][10 + k];
                if (v == 0u) {
                    break;
                }
                show_hex64(v);
                sh_print(SH_PLAIN, " ");
            }
            sh_newline();
        }
        /* [N6] 最近 8 次 syscall 的参数，老的在前。 */
        {
            int k;
            for (k = 0; k < (int)DBG_CALL_RING; ++k) {
                if (g_dbg_calls[i][k][0] == 0u) {
                    continue;
                }
                sh_print(SH_PLAIN, "          call");
                sh_print_u32(SH_PLAIN, (uint32_t)k);
                sh_print(SH_PLAIN, " nr=");
                sh_print_u32(SH_PLAIN, (uint32_t)g_dbg_calls[i][k][0]);
                sh_print(SH_PLAIN, " a=");
                show_hex64(g_dbg_calls[i][k][1]);
                sh_print(SH_PLAIN, " b=");
                show_hex64(g_dbg_calls[i][k][2]);
                sh_newline();
            }
        }
        sh_print(SH_PLAIN, "          ring=");
        {
            uint32_t j;
            uint32_t pid = (uint32_t)g_dbg_snap[i][0];

            for (j = 8u; j > 0u; --j) {
                uint32_t nr = syscall64_ring_get(pid, j - 1u);
                if (nr == 0xFFFFFFFFu) {
                    continue;
                }
                sh_print_u32(SH_PLAIN, nr);
                if (j > 1u) {
                    sh_print(SH_PLAIN, ",");
                }
            }
        }
        sh_newline();
        /* [N6] 最近 12 次用户态采样：静止 = 同一地址反复；空转 = 一小撮地址轮转。 */
        {
            uint32_t k;
            sh_print(SH_PLAIN, "          rips=");
            for (k = 0u; k < 12u; ++k) {
                show_hex64(g_dbg_rips[i][k]);
                sh_print(SH_PLAIN, " ");
            }
            sh_newline();
        }
    }
}

/* [N2.3] arch_prctl：ARCH_SET_FS=0x1002，ARCH_GET_FS=0x1003。
 * FS 基址是线程私有的，必须同时写 TCB 和当前 CPU 的 IA32_FS_BASE。 */
int task_arch_prctl_current(struct regs *r, uint64_t code, uint64_t addr)
{
    task_t *cur;

    (void)r;
    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return -1;
    }
    cur = &g_tasks[g_current];

    if (code == 0x1002u) {              /* ARCH_SET_FS */
        cur->fs_base = addr;
        write_fs_base(addr);
        return 0;
    }
    if (code == 0x1003u) {              /* ARCH_GET_FS */
        if (!user_word_ok(addr) ||
            !user_word_ok(addr + 4u)) {  /* 8 字节分两段检查 */
            return -1;
        }
        *(uint64_t *)(uintptr_t)addr = cur->fs_base;
        return 0;
    }
    return -1;
}

uint64_t task_fs_base_current(void)
{
    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return 0u;
    }
    return g_tasks[g_current].fs_base;
}

int task_wait_current(struct regs *r)
{
    task_t *cur;
    uint32_t i;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return -1;
    }
    cur = &g_tasks[g_current];

    /* 1) 已经有僵尸子进程：直接把退出码交回去，槽位复用 */
    for (i = 0u; i < TASK_MAX; ++i) {
        task_t *c = &g_tasks[i];
        if (c->state == TASK_DEAD && c->parent_pid == cur->pid &&
            c->has_wait_code != 0u) {
            int code = c->exit_code;
            c->has_wait_code = 0u;
            file_table_init(c->fds, ZH_MAX_FDS);   /* [M9] */
            c->state = TASK_FREE;      /* 收尸：槽位释放（它那几帧不回收） */
            ++g_wait_count;
            if (g_exec_verbose) {      /* [M14] 与 fork/exec 同一个开关 */
                sh_print(SH_PLAIN, "[kernel] wait: pid ");
                sh_print_u32(SH_PLAIN, cur->pid);
                sh_print(SH_PLAIN, " collected exit code ");
                sh_print_u32(SH_PLAIN, (uint32_t)(code < 0 ? 0 : code));
                sh_print(SH_PLAIN, " from pid ");
                sh_print_u32(SH_PLAIN, i);
                sh_newline();
            }
            return code;
        }
    }

    /* 2) 还有活着的子进程：睡下，等子进程退出时把自己唤醒 */
    for (i = 0u; i < TASK_MAX; ++i) {
        const task_t *c = &g_tasks[i];
        if (c->parent_pid == cur->pid && c->state != TASK_FREE &&
            c->state != TASK_DEAD) {
            if (g_exec_verbose) {      /* [M14] */
                sh_print(SH_PLAIN, "[kernel] wait: pid ");
                sh_print_u32(SH_PLAIN, cur->pid);
                sh_print(SH_PLAIN, " blocks until pid ");
                sh_print_u32(SH_PLAIN, i);
                sh_println(SH_PLAIN, " exits");
            }
            /*
             * 存现场、标 TASK_WAIT、换人。返回码不在这儿写：子进程退出时会把 code 写进
             * ((struct regs *)cur->frame)->rax，父进程被换回来时 iretq 用的就是这个
             * 带返回值的帧。
             */
            cur->frame = (uint64_t)(uintptr_t)r;
            cur->state = TASK_WAIT;
            schedule_away();
            return -1;                 /* 不可达 */
        }
    }

    return -1;                         /* 没有子进程 */
}

int task_exec_current(struct regs *r, const uint8_t *blob, uint64_t size,
                      elf_image_t *img)
{
    /* [M11] 老接口（无参数）直接转调带参数的版本，argv=NULL / argc=0 */
    return task_exec_current_argv(r, blob, size, img, (char *const *)0, 0u);
}

int task_exec_current_argv(struct regs *r, const uint8_t *blob, uint64_t size,
                           elf_image_t *img, char *const *argv, uint32_t argc)
{
    task_t *t;
    vmm_space_t ns;
    vmm_space_t old_space = { 0 };  /* [M12] 旧空间 */
    uint64_t stack_pa;
    uint64_t argv_off[16];      /* [M11] 每个参数字符串在栈页里的偏移 */
    uint64_t arg_rsi = 0u;      /* [M11] 指针数组的虚拟地址（没有参数就是 0） */
    uint32_t argc_used = 0u;    /* [M11] 真正铺进去的参数个数 */
    uint32_t ai;
    uint64_t aj;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX ||
        r == (struct regs *)0) {
        err("exec: no current task");
        return -1;
    }
    t = &g_tasks[g_current];

    /* 1) 建一个新地址空间，装 ELF，铺一页新栈 */
    if (vmm_space_create(&ns, VMM_USER_BASE) != 0) {
        err("exec: no frames left for a page table");
        return -1;
    }
    stack_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    if (stack_pa == 0u) {
        err("exec: no frames left for the stack");
        return -1;
    }
    if (vmm_map_4k(&ns, VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE,
                   stack_pa, 1) != 0) {
        err("exec: mapping the stack failed");
        return -1;
    }
    if (elf_load_into(&ns, blob, size, img) != 0) {
        err("exec: ELF load failed");
        plain(elf_last_error());
        return -1;
    }

    /* 2) 原地换映像。[M12] 旧的那套 mm 现在会真的被回收 ， 顺序不能反：
     *    必须先把 CR3 换到新空间，再销毁旧的（否则刚释放的页表立刻被 CPU 用）。 */
    old_space = t->space;
    t->space = ns;
    t->cr3 = ns.cr3;
    t->space_ready = 1u;
    t->entry = img->entry;
    t->code_pa = vmm_probe(&t->space, t->entry & ~0xFFFULL);
    t->stack_pa = stack_pa;
    /* [M11] 栈顶往下留 8 字节，让 _start 入口处 rsp ≡ 8 (mod 16)。gcc 认为函数是被
     * call 进来的（入口 rsp+8 对齐），iretq 不会替我们压返回地址；对不上，
     * movaps %xmm0,(%rsp) 就成 #GP（vector 13）。 */
    t->user_sp = VMM_USER_BASE + VMM_USER_SPAN - 8u;

    /*
     * [M11] 把 argv 铺进新栈页底部。参数字符串不能留在旧地址空间（那块 mm 马上要丢掉），
     * 必须写进新栈页。页帧恒等映射，所以直接用物理地址写，但写指针用的是虚拟地址
     * （stack_va + offset），因为程序看到的是 VA。
     * 一页 4KB 的布局：[0, 字符串池) 每个参数一个 NUL 结尾的串；
     * [16 对齐处, 8*(argc+1)) 指针数组，最后一个补 NULL。
     * 最后 rdi=argc、rsi=&argv[0] 交给 _start，老程序不理会这两个寄存器也没事。
     */
    if (argc != 0u && argv != (char *const *)0) {
        uint8_t *sp_mem = (uint8_t *)(uintptr_t)stack_pa;   /* 恒等映射，可直接写 */
        const uint64_t stack_va =
            VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE;
        uint64_t str_off = 0u;
        uint64_t parr_off;

        if (argc > 16u) {
            argc = 16u;   /* 与 argv_off[] 一样大 */
        }
        for (ai = 0u; ai < argc; ++ai) {
            const char *s = argv[ai];
            uint64_t len = 0u;

            if (s == (const char *)0) {
                break;
            }
            while (s[len] != '\0' && len < 96u) {
                ++len;
            }
            if (str_off + len + 1u > (VMM_PAGE_SIZE / 2u)) {
                break;      /* 参数太多太长，到这儿为止 */
            }
            for (aj = 0u; aj < len; ++aj) {
                sp_mem[str_off + aj] = (uint8_t)s[aj];
            }
            sp_mem[str_off + len] = '\0';
            argv_off[argc_used] = str_off;
            str_off += len + 1u;
            ++argc_used;
        }
        parr_off = (str_off + 15u) & ~15u;   /* 指针数组 16 字节对齐 */
        for (ai = 0u; ai < argc_used; ++ai) {
            *(uint64_t *)(uintptr_t)(sp_mem + parr_off + (uint64_t)ai * 8u) =
                stack_va + argv_off[ai];
        }
        *(uint64_t *)(uintptr_t)(sp_mem + parr_off + (uint64_t)argc_used * 8u) =
            0u;   /* argv[argc] == NULL，与 C 标准一致 */
        arg_rsi = stack_va + parr_off;
    }

    /* 3) 改中断帧：这就是 exec 的全部"魔法" ， 返回路径被换成新入口 */
    r->rip = t->entry;
    r->rsp = t->user_sp;
    r->rax = 0u;
    r->rbp = 0u;
    r->rbx = 0u;
    r->rcx = 0u;
    /* [M11] rdi = argc、rsi = &argv[0]：新程序的 _start(argc, argv) 就从这里取 */
    r->rdi = (uint64_t)argc_used;
    r->rsi = arg_rsi;
    r->rdx = 0u;
    r->r8 = 0u;
    r->r9 = 0u;
    r->r10 = 0u;
    r->r11 = 0u;
    r->r12 = 0u;
    r->r13 = 0u;
    r->r14 = 0u;
    r->r15 = 0u;

    /* 4) 换 CR3：新空间的 PDPT[0] 抄的仍是内核那份恒等映射，
     *    所以本函数所在的内核代码、以及当前任务的内核栈，换完照旧可访问。 */
    vmm_load_cr3(t->cr3);

    /* [M12] 到这一行，CR3 已经站在新空间上，旧空间彻底没人用了 ， 还给分配器。
     * 这一步以前是缺的：每 exec 一次漏 4 张页表 + 1 栈页 + N 代码页。 */
    if (old_space.cr3 != 0u) {
        reclaim_space(&old_space);
    }

    ++g_exec_count;

    if (g_exec_verbose) {
        sh_print(SH_PLAIN, "[kernel] exec: pid ");
        sh_print_u32(SH_PLAIN, t->pid);
        sh_println(SH_PLAIN, " image replaced (fresh address space)");
        sh_print(SH_PLAIN, "[kernel] exec: entry=");
        show_hex64(t->entry);
        sh_print(SH_PLAIN, " cr3=");
        show_hex64(t->cr3);
        sh_newline();
    }

    return 0;
}

/* [N5.3] 临时调试：把 64 位数按 16 进制打到 VGA，避免依赖 shell 的私有 helper。 */
static void dbg_hex64(uint64_t v)
{
    char b[17];
    for (int i = 15; i >= 0; --i) {
        b[i] = (char)('0' + (v & 15u));
        if (b[i] > '9') b[i] = (char)('a' + (v & 15u) - 10u);
        v >>= 4;
    }
    b[16] = '\0';
    sh_print(SH_PLAIN, b);
}

/* [N5.3] Linux execve 的初始栈：argc, argv[], NULL, envp[], NULL, auxv。
 * 只铺一页，给 ld.so 启动用；Chromium 那种超长命令行后面再扩栈。 */
static uint64_t build_execve_stack(uint64_t stack_pa, uint64_t stack_va,
                                   const elf_image_t *img,
                                   char *const *argv, uint32_t argc,
                                   char *const *envp, uint32_t envc)
{
    uint8_t *mem = (uint8_t *)(uintptr_t)stack_pa;
    uint64_t str_off;
    uint64_t str_va[32];
    uint64_t env_va[32];
    uint64_t argv_off;
    uint64_t envp_off;
    uint64_t aux_off;
    uint64_t sp_off = 0x40u;
    uint64_t random_va;
    uint64_t plat_va;
    uint64_t i;
    uint64_t *p;
    uint32_t envc_src;
    uint32_t inject_dbg;

    if (argc > 32u) argc = 32u;
    if (envc > 32u) envc = 32u;

    /* [N6 b62] 先决定要不要给 zygote 子进程塞 LD_DEBUG=libs，再算布局。
     * 顺序不能反：envp_off / aux_off 都是按 envc 算出来的，
     * 如果等写完 env 字符串才 envc += 1，多出来的那个指针会正好写进 auxv 区，
     * 把 auxv 的第一项覆盖成指针 —— ld.so 随后会去解引用一个垃圾地址
     * （现场就是 cr2=0x6、ld.so+0x175c6 的 movzbl (%rdi),%esi）。
     * 这段只在 ZH_DIAG=1 的诊断构建里生效，发布版不给用户程序改环境。 */
#if ZH_DIAG
    {
        const char *a0 = (argc > 0u) ? argv[0] : (const char *)0;
        const char *tail = "chrome-headless-shell";
        uint32_t n = 0u;
        uint32_t t = 0u;

        inject_dbg = 0u;
        if (a0 != (const char *)0 && argc <= 8u) {
            while (a0[n] != '\0') ++n;
            while (tail[t] != '\0') ++t;
            if (n >= t) {
                uint32_t k = 0u;

                inject_dbg = 1u;
                while (k < t) {
                    if (a0[n - t + k] != tail[k]) {
                        inject_dbg = 0u;
                        break;
                    }
                    ++k;
                }
            }
        }
        if (inject_dbg != 0u && envc < 31u) {
            ++envc;
        } else {
            inject_dbg = 0u;
        }
        envc_src = envc - inject_dbg;
    }
#else
    inject_dbg = 0u;
    envc_src = envc;
#endif

    /* [N5.3] 标准 Linux 栈布局：rsp 在最低处，往上依次是 argc、argv[]、
     * envp[]、auxv，字符串池在最高处。
     * 之前把字符串放在页首 0x40、rsp 放在 0xCC0，等于把字符串放在栈顶下方
     * 3KB 处；ld.so 一压栈就把 "child" 踩成 0，导致 argv[1] 永远对不上。 */
    argv_off = sp_off + 8u;
    envp_off = argv_off + (uint64_t)(argc + 1u) * 8u;
    aux_off = envp_off + (uint64_t)(envc + 1u) * 8u;
    str_off = (aux_off + 17u * 16u + 15u) & ~15ull;
    if (str_off >= 0x1000u) {
        return 0u;                      /* 参数/环境太多，塞不下 */
    }

    for (i = 0u; i < argc; ++i) {
        const char *s = argv[i];
        uint64_t n = 0u;
        if (s == (const char *)0) break;
        while (s[n] != '\0' && n < 127u) ++n;
        if (str_off + n + 1u > 0xF80u) break;
        for (uint64_t k = 0u; k < n; ++k) mem[str_off + k] = (uint8_t)s[k];
        mem[str_off + n] = '\0';
        str_va[i] = stack_va + str_off;
        str_off += n + 1u;
    }
    for (i = 0u; i < envc_src; ++i) {
        const char *s = envp[i];
        uint64_t n = 0u;
        if (s == (const char *)0) break;
        while (s[n] != '\0' && n < 127u) ++n;
        if (str_off + n + 1u > 0xF80u) break;
        for (uint64_t k = 0u; k < n; ++k) mem[str_off + k] = (uint8_t)s[k];
        mem[str_off + n] = '\0';
        env_va[i] = stack_va + str_off;
        str_off += n + 1u;
    }

    /* [N6 b62] zygote 子进程退出码 127 —— ld.so 对"共享库加载失败"用的就是这个码。
     * 这一支是 chrome 用很小的 argc 重新 exec 自己，把 LD_DEBUG=libs 塞进它的 envp，
     * 让 ld.so 把找库全过程打到 stderr，直接看它卡在哪个 .so 上。
     * 是否注入、envc 该加多少，早在算布局之前就定好了（inject_dbg / envc_src）。 */
#if ZH_DIAG
    if (inject_dbg != 0u && str_off + 23u < 0xF80u) {
        const char *dbg = "LD_DEBUG=libs,versions";
        uint64_t k = 0u;

        /* [N6 b69] 以前这里按 13 字节拷，LD_DEBUG=libs,versions 被截成
         * LD_DEBUG=libs —— versions 那一路的输出根本没开过，永远看不到
         * "checking for version" 行。改成按实际长度拷。 */
        while (dbg[k] != '\0') {
            mem[str_off + k] = (uint8_t)dbg[k];
            ++k;
        }
        mem[str_off + k] = '\0';
        env_va[envc_src] = stack_va + str_off;
        str_off += k + 1u;
        sh_println(SH_PLAIN, "[n6] LD_DEBUG=libs 注入 zygote 子进程 envp");
    }
#endif

    /* AT_RANDOM 的 16 字节和 AT_PLATFORM 字符串也放进字符串池。 */
    if (str_off + 16u > 0xFC0u) {
        return 0u;
    }
    for (i = 0u; i < 16u; ++i) {
        mem[str_off + i] = (uint8_t)(0x5Au + i);
    }
    random_va = stack_va + str_off;
    str_off += 16u;
    if (str_off + 7u > 0xFC0u) {
        return 0u;
    }
    mem[str_off + 0u] = 'x'; mem[str_off + 1u] = '8'; mem[str_off + 2u] = '6';
    mem[str_off + 3u] = '_'; mem[str_off + 4u] = '6'; mem[str_off + 5u] = '4';
    mem[str_off + 6u] = '\0';
    plat_va = stack_va + str_off;
    str_off += 7u;

    *(uint64_t *)(uintptr_t)(mem + sp_off) = (uint64_t)argc;
    for (i = 0u; i < argc; ++i) {
        *(uint64_t *)(uintptr_t)(mem + argv_off + i * 8u) = str_va[i];
    }
    *(uint64_t *)(uintptr_t)(mem + argv_off + (uint64_t)argc * 8u) = 0u;
    for (i = 0u; i < envc; ++i) {
        *(uint64_t *)(uintptr_t)(mem + envp_off + i * 8u) = env_va[i];
    }
    *(uint64_t *)(uintptr_t)(mem + envp_off + (uint64_t)envc * 8u) = 0u;

    p = (uint64_t *)(uintptr_t)(mem + aux_off);
    *p++ = 6u;  *p++ = VMM_PAGE_SIZE;                         /* AT_PAGESZ */
    *p++ = 3u;  *p++ = img->phdr;                             /* AT_PHDR */
    *p++ = 4u;  *p++ = img->phent;                            /* AT_PHENT */
    *p++ = 5u;  *p++ = img->phnum;                            /* AT_PHNUM */
    *p++ = 9u;  *p++ = (img->main_entry != 0u) ? img->main_entry : img->entry;
    *p++ = 7u;  *p++ = img->interp_base;                      /* AT_BASE */
    *p++ = 31u; *p++ = (argc != 0u) ? str_va[0] : 0u;         /* AT_EXECFN */
    *p++ = 25u; *p++ = random_va;                             /* AT_RANDOM */
    *p++ = 16u; *p++ = 0u;                                    /* AT_HWCAP */
    *p++ = 17u; *p++ = 100u;                                  /* AT_CLKTCK */
    *p++ = 23u; *p++ = 0u;                                    /* AT_SECURE */
    *p++ = 11u; *p++ = 0u;                                    /* AT_UID */
    *p++ = 12u; *p++ = 0u;                                    /* AT_EUID */
    *p++ = 13u; *p++ = 0u;                                    /* AT_GID */
    *p++ = 14u; *p++ = 0u;                                    /* AT_EGID */
    *p++ = 15u; *p++ = plat_va;                               /* AT_PLATFORM */
    *p++ = 0u;  *p++ = 0u;                                    /* AT_NULL */

    if (g_exec_verbose) {
        sh_print(SH_PLAIN, "[kernel] execve stack: va=");
        dbg_hex64(stack_va);
        sh_print(SH_PLAIN, " rsp_off=");
        dbg_hex64(sp_off);
        sh_print(SH_PLAIN, " argc=");
        dbg_hex64((uint64_t)argc);
        sh_newline();
    }
    return stack_va + sp_off;
}

/* [N5.3] 真正的 Linux execve：主 ELF + PT_INTERP 都装进新空间，
 * 铺 auxv，从 ld.so 入口起跑。旧映像在换 CR3 之后回收。 */
int task_exec_current_linux(struct regs *r, const uint8_t *blob, uint64_t size,
                            struct ramfs_node *src_node,
                            elf_image_t *img, char *const *argv, uint32_t argc,
                            char *const *envp, uint32_t envc)
{
    static uint8_t s_interp_blob[512u * 1024u];
    task_t *t;
    vmm_space_t ns;
    vmm_space_t old_space = { 0 };
    uint64_t stack_pa;
    uint64_t stack_va;
    uint64_t user_rsp;
    uint64_t interp_size = 0u;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX ||
        r == (struct regs *)0) {
        err("execve: no current task");
        return -1;
    }
    t = &g_tasks[g_current];

    if (vmm_space_create(&ns, VMM_USER_BASE) != 0) {
        err("execve: no page table frames");
        return -1;
    }
    stack_pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    if (stack_pa == 0u) {
        err("execve: no stack frame");
        return -1;
    }
    /* [N6] 节点装载的镜像可能大到 216MB（chrome），铺到 0x4Cxxxxxx，
     * 而老的栈顶 0x43FFF000 正好落在它的只读段里 —— 一 push 就写保护错
     * （cr2=0x43fff04 err=7）。小镜像仍留在 64MB 窗口顶，大镜像把初始栈
     * 搬到 1GB arena 顶端，那上面没有任何 PT_LOAD 覆盖。 */
    stack_va = (src_node != (struct ramfs_node *)0)
                   ? (VMM_USER_HEAP_BASE - 16u * VMM_PAGE_SIZE)
                   : (VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE);
    if (vmm_map_4k(&ns, stack_va, stack_pa, 1) != 0) {
        err("execve: stack map failed");
        return -1;
    }
    /* [N5.3] 动态 glibc 的启动栈不止一页：ld.so 在 main 之前会用到 >4KB。
     * 先给 16 页（64KB），后面的 execve 测试就不会在 0x43ffee80 处掉页。 */
    for (uint64_t k = 1u; k <= 15u; ++k) {
        uint64_t extra = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (extra == 0u ||
            vmm_map_4k(&ns, stack_va - k * VMM_PAGE_SIZE, extra, 1) != 0) {
            err("execve: extended stack map failed");
            return -1;
        }
    }
    if (src_node != (struct ramfs_node *)0) {
        /* [N6] 直接按节点懒映射装载：chrome 216MB，execve 缓冲只有 64KB。 */
        if (elf_load_node(&ns, src_node, VMM_USER_BASE, img) != 0) {
            err("execve: main ELF load failed");
            plain(elf_last_error());
            return -1;
        }
    } else if (elf_load_into(&ns, blob, size, img) != 0) {
        err("execve: main ELF load failed");
        plain(elf_last_error());
        return -1;
    }
    if (img->has_interp != 0u) {
        elf_image_t interp_img;
        if (src_node != (struct ramfs_node *)0) {
            /* [N6] 装 chrome 时解释器不能放 0x40300000：chrome 的第一个 PT_LOAD
             * 铺满 0x40000000..0x4202b000，ld.so 落进去会把主镜像的页抢走
             * （实测 ld.so 读到垃圾 GOT，cr2=0xa）。chrome 镜像最高到
             * 0x4D112DC8，解释器放到 0x4E000000，正好在堆区 0x60000000 之下。 */
            uint64_t ibase = VMM_USER_BASE + 0x0E000000u;
            struct ramfs_node *inode = ramfs_lookup(img->interp);
            uint64_t igot = 0u;

            /* [N6] ld.so 自己只有 ~250KB，走"整体读进 blob + elf_load_at"这条路，
             * 而不是 elf_load_node。原因：elf_load_node 只登记文件 VMA、不做
             * 重定位，而 zh_OS 的 ld.so 是内核用 apply_dynamic 预先重定位好的
             * （DT_RELR 13 处 / IRELATIVE 1 处），跳过这一步 ld.so 会在
             * elf_get_dynamic_info 之后拿着 0x2 当指针写（cr2=0xa）。 */
            if (inode == (struct ramfs_node *)0 || inode->type != RAMFS_FILE ||
                inode->size == 0u || inode->size > (uint64_t)sizeof(s_interp_blob) ||
                ramfs_node_read_at(inode, 0u, s_interp_blob, inode->size, &igot) !=
                    RAMFS_OK ||
                igot != inode->size) {
                err("execve: interpreter missing");
                plain(img->interp);
                return -1;
            }
            interp_size = igot;
            if (elf_load_at(&ns, s_interp_blob, interp_size, ibase, 1,
                            &interp_img) != 0) {
                err("execve: interpreter load failed");
                plain(elf_last_error());
                return -1;
            }
        } else if (ramfs_read_file(img->interp, s_interp_blob,
                            (uint64_t)sizeof(s_interp_blob), &interp_size) != RAMFS_OK) {
            err("execve: interpreter missing");
            plain(img->interp);
            return -1;
        } else if (elf_load_at(&ns, s_interp_blob, interp_size,
                        VMM_USER_BASE + 0x300000u, 1, &interp_img) != 0) {
            err("execve: interpreter load failed");
            plain(elf_last_error());
            return -1;
        }
        img->main_entry = img->entry;
        img->interp_entry = interp_img.entry;
        img->interp_base = interp_img.load_base;
        img->entry = interp_img.entry;
        /* [N6 b64] 把解释器也登记进模块表：以前 ld.so 里的崩点只显示
         * `mod=?+0x175c6`，既分不清是 ld.so 还是别人的栈，也没法直接反汇编。
         * ld.so 只有 ~250KB，按"起点 + 文件大小"登记一段足够覆盖。 */
        lx_mod_add(img->interp, interp_img.load_base, interp_size, 0u, 0u);
#if ZH_DIAG
        /* [N6 b66] 登记完立刻自检一次：表项数有没有涨、同一个地址能不能查回来。
         * 只靠 exit_group 那行分不清“没登记进去”和“登记了但查不到”。 */
        {
            const char *nm0 = (const char *)0;
            const char *nm1 = (const char *)0;
            uint64_t mo0 = 0u;
            uint64_t mo1 = 0u;
            int hit = lx_mod_lookup(interp_img.load_base + 0xf964u, &nm0, &mo0);
            int hit2 = lx_mod_lookup(interp_img.load_base, &nm1, &mo1);

            sh_print(SH_PLAIN, "[n6] interp reg mods=");
            sh_print_u32(SH_PLAIN, lx_mod_count_get());
            sh_print(SH_PLAIN, " name=");
            sh_print(SH_PLAIN, img->interp);
            sh_print(SH_PLAIN, " base=");
            show_hex64(interp_img.load_base);
            sh_print(SH_PLAIN, " len=");
            show_hex64(interp_size);
            sh_print(SH_PLAIN, " hit+964=");
            sh_print(SH_PLAIN, (hit != 0) ? nm0 : "miss");
            sh_print(SH_PLAIN, " drop=");
            sh_print_u32(SH_PLAIN, lx_mod_drop_get());
            sh_print(SH_PLAIN, " hit+0=");
            sh_print(SH_PLAIN, (hit2 != 0) ? nm1 : "miss");
            sh_newline();
        }
#endif
    }

    user_rsp = build_execve_stack(stack_pa, stack_va, img, argv, argc, envp, envc);
    if (user_rsp == 0u) {
        err("execve: initial stack overflow");
        return -1;
    }
#if ZH_DIAG
    /* [N6 b63] zygote 子进程 exit_group(127) 且 ld.so 一句话都不打，先分清两件事：
     * ① 它的 fd 0/1/2 还在不在（不在的话 ld.so 的报错写不出去，只能静默退出）；
     * ② 交给 ld.so 的 auxv 三项对不对（AT_PHDR 对 ET_EXEC 一直是错的）。
     * 只对 argv 很小、疑似 zygote 子进程的那一支打。 */
    if (argc <= 8u) {
        zfile_t *ft = task_current_fds();

        sh_print(SH_PLAIN, "[n6] child exec fd0/1/2 =");
        if (ft != (zfile_t *)0) {
            uint32_t k;

            for (k = 0u; k < 3u; ++k) {
                sh_print(SH_PLAIN, " ");
                sh_print_u32(SH_PLAIN, ft[k].used);
                sh_print(SH_PLAIN, "/");
                sh_print_u32(SH_PLAIN, ft[k].kind);
            }
        } else {
            sh_print(SH_PLAIN, " none");
        }
        sh_print(SH_PLAIN, " AT_PHDR=");
        show_hex64(img->phdr);
        sh_print(SH_PLAIN, " AT_ENTRY=");
        show_hex64(img->entry);
        sh_print(SH_PLAIN, " interp=");
        show_hex64(img->interp_base);
        sh_print(SH_PLAIN, " mods=");
        sh_print_u32(SH_PLAIN, lx_mod_count_get());
        sh_newline();
    }
#endif
    old_space = t->space;
    t->space = ns;
    t->cr3 = ns.cr3;
    t->space_ready = 1u;
    t->entry = img->entry;
    t->code_pa = vmm_probe(&t->space, t->entry & ~0xFFFULL);
    t->stack_pa = stack_pa;
    t->user_sp = user_rsp;
    t->fs_base = 0u;
    /* [N5.3] 换了新地址空间，老的 2MB 窗口基点必须同步到新的 1GB arena，
     * 否则 sys_write/read 的 user_ptr_ok 会把合法用户指针判成越界。 */
    t->user_base = VMM_USER_BASE;
    t->syscall_rsp = user_rsp;
    syscall_user_rsp = user_rsp;

    r->rip = t->entry;
    r->rsp = user_rsp;
    r->rax = 0u;
    r->rbp = 0u;
    r->rbx = 0u;
    r->rcx = 0u;
    r->rdi = (uint64_t)argc;
    r->rsi = 0u;
    r->rdx = 0u;
    r->r8 = 0u;
    r->r9 = 0u;
    r->r10 = 0u;
    r->r11 = 0u;
    r->r12 = 0u;
    r->r13 = 0u;
    r->r14 = 0u;
    r->r15 = 0u;

    vmm_load_cr3(t->cr3);
    task_arch_prctl_current(r, 0x1002u, 0u);   /* 清 FS，ld.so 会重设 TLS */

    if (old_space.cr3 != 0u) {
        reclaim_space(&old_space);
    }
    ++g_exec_count;

    if (g_exec_verbose) {
        sh_print(SH_PLAIN, "[kernel] execve: pid ");
        sh_print_u32(SH_PLAIN, t->pid);
        sh_print(SH_PLAIN, " entry=");
        show_hex64(t->entry);
        sh_newline();
    }
    return 0;
}

uint8_t *task_code_phys(uint32_t pid){
    if (pid >= TASK_MAX || !g_tasks[pid].space_ready) {
        return (uint8_t *)0;
    }
    return (uint8_t *)(uintptr_t)g_tasks[pid].code_pa;
}

uint64_t task_va_base(uint32_t pid)
{
    if (pid >= TASK_MAX || !g_tasks[pid].space_ready) {
        return 0u;
    }
    return g_tasks[pid].user_base;
}

uint64_t task_cr3(uint32_t pid)
{
    if (pid >= TASK_MAX) {
        return 0u;
    }
    return g_tasks[pid].cr3;
}

/*
 * [ADD] M15：把"当前任务"的地址空间交给调用方。
 * 放 task.c 不放 vmm.c，因为 vmm 不该认识调度器：vmm 只管页表，"现在 CPU 用的是哪张"
 * 是任务层的事。所以实现在这里，声明留在 vmm.h，vmm_cow_fault() 只管调用，不反向依赖 task.h。
 */
int vmm_current_space(vmm_space_t *out)
{
    if (out == (vmm_space_t *)0) {
        return -1;
    }
    if (g_current < 0 || g_current >= (int)TASK_MAX) {
        return -1;
    }
    if (!g_tasks[g_current].space_ready || g_tasks[g_current].space.pml4_pa == 0u) {
        return -1;
    }
    *out = g_tasks[g_current].space;
    return 0;
}

/* [N3] mmap/brk 要改 heap_top，不能改副本。 */
vmm_space_t *vmm_current_space_ptr(void)
{
    uint32_t i;
    uint32_t tg;

    if (g_current < 0 || g_current >= (int)TASK_MAX) {
        return (vmm_space_t *)0;
    }
    if (g_tasks[g_current].space_ready) {
        if (g_tasks[g_current].space.pml4_pa == 0u) {
            return (vmm_space_t *)0;
        }
        return &g_tasks[g_current].space;
    }
    /* [N6] clone(CLONE_VM) 出来的线程自己没有页表（space_ready=0，只借用 CR3）。
     * 之前这里直接返回 0，线程第一次写自己的栈就缺页失败 -> vector=14 死掉。
     * 先按 tgid 找拥有者，找不到再按 cr3 兜底。 */
    tg = g_tasks[g_current].tgid;
    if (tg < (uint32_t)TASK_MAX && tg != (uint32_t)g_current &&
        g_tasks[tg].space_ready && g_tasks[tg].space.pml4_pa != 0u) {
        return &g_tasks[tg].space;
    }
    for (i = 1u; i < (uint32_t)TASK_MAX; ++i) {
        if (g_tasks[i].state != TASK_FREE && g_tasks[i].space_ready &&
            g_tasks[i].space.pml4_pa != 0u &&
            g_tasks[i].cr3 == g_tasks[g_current].cr3) {
            return &g_tasks[i].space;
        }
    }
    return (vmm_space_t *)0;
}

uint64_t task_user_window_current(void)
{
    if (g_current < 0 || g_current >= (int)TASK_MAX) {
        return 0u;
    }
    /* 老 task_create 路径共用内核 CR3，但仍有一块独立的 2MB 用户窗口；
     * N1.2 的 syscall64task 就走这条路径。space_ready 只标记独立地址空间。 */
    return g_tasks[g_current].user_base;
}

const task_t *task_lookup(uint32_t pid)
{
    if (pid >= TASK_MAX) {
        return (const task_t *)0;
    }
    if (g_tasks[pid].state == TASK_FREE && g_tasks[pid].kstack_base == 0u) {
        return (const task_t *)0;
    }
    return &g_tasks[pid];
}

/* 调度器                                                             */

/* 从 from 的下一个开始往后找 READY（环形），找不到返回 -1。 */
static int pick_next(int from)
{
    uint32_t k;
    uint32_t start = (from < 0) ? (uint32_t)TASK_MAX : (uint32_t)from;

    for (k = 1u; k <= TASK_MAX; ++k) {
        uint32_t idx = (start + k) % TASK_MAX;
        if (g_tasks[idx].state == TASK_READY) {
            return (int)idx;
        }
    }
    return -1;
}

int task_sched_active(void)
{
    return g_active;
}

/* [N1.2] 保存/恢复 syscall 指令入口的全局现场。只在单 CPU 上跑，所以一组
 * 全局槽 + 任务切换时搬运就够；SMP 时再改成 GS 基址。 */
static void save_syscall_ctx(task_t *t)
{
    t->syscall_rsp = syscall_user_rsp;
    t->syscall_rip = syscall_user_rip;
    t->syscall_rflags = syscall_user_rflags;
}

static void load_syscall_ctx(const task_t *t)
{
    syscall_user_rsp = t->syscall_rsp;
    syscall_user_rip = t->syscall_rip;
    syscall_user_rflags = t->syscall_rflags;
    syscall64_set_kstack(t->kstack_top);
}

/* [N2.3] IA32_FS_BASE 是每 CPU 的 MSR，不是每线程自动保存的；
 * 线程切换必须自己把它搬进 TCB、再搬出来。用户态 fs:[0] 的 TLS 就靠这个。 */
static uint64_t read_fs_base(void)
{
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000100u));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void write_fs_base(uint64_t base)
{
    __asm__ volatile("wrmsr" : : "c"(0xC0000100u),
                     "a"((uint32_t)(base & 0xFFFFFFFFu)),
                     "d"((uint32_t)(base >> 32)));
}

static void save_fs_ctx(task_t *t)
{
    t->fs_base = read_fs_base();
}

static void load_fs_ctx(const task_t *t)
{
    write_fs_base(t->fs_base);
}

static int g_watch_lines = 0;
static unsigned long g_watch_total = 0;
static int g_watch_on = 0;

void task_watchdog_set(int on)
{
    g_watch_on = on;
    g_watch_lines = 0;
    g_watch_total = 0;
}

void sched_tick(struct regs *r)
{
    int next;
    task_t *cur;

    if (!g_active || g_current < 0) {
        return;                       /* 内核（Shell）在跑时不抢占 */
    }

    cur = &g_tasks[g_current];
    ++cur->ticks;
    ++g_watch_total;

    /* [N7] 每 64 tick 扫一遍所有内核栈的封底魔数。放在 sched_tick 里而不是
     * 每次系统调用返回时，是因为这里天然每 10ms 一定跑到，代价只有 64 次
     * 读一个 cache line —— 而"栈被吃穿"这类事故越早发现越值钱。 */
    if ((g_watch_total & 63ull) == 0ull) {
        kstack_check();
    }

    /* [N6] futex 超时扫描（100Hz，每 tick 扫一遍，TASK_MAX 量级可忽略）：
     * 到点的 FUTEX_WAIT 线程以 ETIMEDOUT(-110) 唤醒，让 Chrome 的 TimedWait
     * 能走完它的超时分支，而不是永远挂在 futex 上。 */
    {
        uint32_t i;
        for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
            task_t *t = &g_tasks[i];
            if (t->state != TASK_FUTEX || t->futex_deadline == 0u) {
                continue;
            }
            if (t->futex_deadline > (uint64_t)g_watch_total) {
                continue;
            }
            t->futex_deadline = 0u;
            t->futex_waiting = 0u;
            t->futex_addr = 0u;
            t->futex_bits = 0u;
            t->state = TASK_READY;
            if (t->frame != 0u) {
                ((struct regs *)(uintptr_t)t->frame)->rax =
                    (uint64_t)(int64_t)-110;
            }
        }
    }
    if ((r->cs & 3u) == 3u) {
        cur->dbg_rip = r->rip;        /* 用户态被时钟打断的位置：卡死时唯一线索 */
        {
            uint32_t pos = g_rip_pos[g_current] & 15u;
            g_rip_ring[g_current][pos] = r->rip;
            g_rip_pos[g_current] = pos + 1u;
        }
    }

    /* [N6] 临时看门狗：按**全局** tick 采样（按任务计数会因为每次时间片切换
     * 把计数清零，永远打不出第二行）。每 500 tick 打一次当前任务的用户态
     * RIP，总共 20 行。 */
    if (g_watch_on != 0 && (g_watch_total % 5000u) == 0u && g_watch_lines < 20) {
        char b[24];
        uint64_t v = r->rip;
        int i;
        ++g_watch_lines;
        for (i = 0; i < 16; ++i) {
            uint8_t d = (uint8_t)((v >> ((15 - i) * 4)) & 0xFu);
            b[i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
        }
        b[16] = '\0';
        err("chrome watch: rip=");
        err(b);
    }

    /* [N6] chrome 超时保护。它进 BrowserMain 事件循环后如果一直等不到事件
     * （我们的 timerfd/socket 事件源还不全），就会永远停在 lx_idle_tick 的
     * hlt 上，task_run_all 不返回、shell 拿不回来，整机看起来就是死机。
     * 跑过 30 秒（3000 tick）就把它标死，走和异常退出一样的路径切回 shell。 */
    /* 注意用的是全局 tick（g_watch_total），不是 cur->ticks：时间片一切换
     * cur->ticks 就归零，按它算永远等不到阈值——上一版就是这么失效的。 */
    if (g_watch_on != 0 && g_watch_total > 60000u) {
        int k;
        task_dbg_take_snapshot();
        /* [N6] 这里先不打印：实测中断里调 err() 会让 IRQ0 之后再也不来，
         * 先把"超时后能否干净回 shell"这件事单独验证掉。 */
        for (k = 0; k < (int)TASK_MAX; ++k) {
            if (g_tasks[k].state != TASK_FREE) {
                g_tasks[k].state = TASK_DEAD;                g_tasks[k].exit_code = -2;
                g_tasks[k].term_sig = 0u;
            }
        }
        schedule_away();
    }


    if (g_quantum_left > 1u) {
        --g_quantum_left;
        return;                       /* 时间片还没用完 */
    }
    g_quantum_left = TASK_QUANTUM_TICKS;

    /* 上一行这一句就是"保存现场"的全部：帧已经躺在它自己的栈上。 */
    cur->frame = (uint64_t)(uintptr_t)r;
    cur->state = TASK_READY;

    next = pick_next(g_current);
    if (next < 0 || next == g_current) {
        cur->state = TASK_RUNNING;    /* 没有别的任务可换，继续跑自己 */
        return;
    }

    g_tasks[next].state = TASK_RUNNING;
    ++g_tasks[next].switches;
    save_syscall_ctx(cur);
    save_fs_ctx(cur);
    g_current = next;
    ++g_switches;

    /* 坑 1：必须换 RSP0，否则下一个任务从 ring3 陷入时用的是旧栈。 */
    tss_set_rsp0(g_tasks[next].kstack_top);
    load_syscall_ctx(&g_tasks[next]);
    load_fs_ctx(&g_tasks[next]);

    /* 还得换 CR3。换 CR3 顺带把非全局 TLB 项刷掉，不用 invlpg。换完这一瞬间已经在新地址
     * 空间里执行了，能继续跑是因为每个进程的地址空间都把内核那 1GB 恒等映射（含本函数所在
     * 的内核代码、任务的内核栈）原样挂进去 ， "内核映射共享、用户空间私有"必须如此。 */
    if (g_tasks[next].cr3 != 0u) {
        vmm_load_cr3(g_tasks[next].cr3);
    }

    zh_resume_frame(g_tasks[next].frame);   /* 不返回 */
}

/* 当前任务已经死了（退出或被异常杀掉），切下一个，没有了就回 Shell。
 * 标 noreturn 是实话：要么 zh_resume_frame 换人跑了，要么 zh_sched_leave 把控制流
 * 交还给 Shell 的栈，两条路都不返回到调用者这里。 */
static void schedule_away(void) __attribute__((noreturn));
static void schedule_away(void)
{
    int next;

    for (;;) {
        next = pick_next(g_current);
        if (next < 0) {
            break;                    /* 全死光了 */
        }
        g_tasks[next].state = TASK_RUNNING;
        ++g_tasks[next].switches;
        if (g_current >= 0 && g_current < (int)TASK_MAX) {
            save_fs_ctx(&g_tasks[g_current]);
        }
        g_current = next;
        ++g_switches;
        tss_set_rsp0(g_tasks[next].kstack_top);
        load_syscall_ctx(&g_tasks[next]);
        load_fs_ctx(&g_tasks[next]);
        if (g_tasks[next].cr3 != 0u) {
            vmm_load_cr3(g_tasks[next].cr3);
        }
        zh_resume_frame(g_tasks[next].frame);   /* 不返回 */
    }

    g_current = -1;

    /* [M5] 回 Shell 之前把 CR3 换回内核自己的：Shell 的代码/数据虽然也在每个
     * 进程地址空间里挂着，但状态还是应该回到内核自己的那一份。 */
    vmm_load_cr3(vmm_kernel_cr3());
    write_fs_base(0u);                 /* [N2.3] Shell 不继承任何线程的 TLS */
    zh_sched_leave();                 /* 回到 task_run_all() 里 call 的下一条指令 */

    /*
     * zh_sched_leave 是 ret 跳走的，编译器角度看它"返回"了，于是 task_exit / task_fault
     * （都标了 noreturn）会被警告 'noreturn' function does return。补个死循环把控制流钉住，
     * 警告没了，语义也如实：走到这行时 CPU 已经在 Shell 的栈上，这个函数体不会再执行。
     */
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

/* [N6] 崩溃现场在用户栈上找可打印 ASCII 串。
 * Chrome 的 CHECK/FATAL 文本是先拼进自己的栈缓冲、再往 fd 2 写的；本机 fd 2
 * 这条链只要有一处丢字，控制台上就什么也看不到。栈上那段原文还在，
 * 扫出来比继续猜是哪个 CHECK 快得多。 */
static void lx_scan_ascii(vmm_space_t *dsp, uint64_t lo, uint64_t hi)
{
    uint64_t a;
    uint32_t printed = 0u;

    if (dsp == (vmm_space_t *)0 || lo > hi) {
        return;
    }
    a = lo;
    while (a + 1u < hi && printed < 6u) {
        char buf[80];
        uint32_t n = 0u;
        uint64_t b = a;

        if (vmm_probe(dsp, a) == 0u) {
            a += 0x1000u - (a & 0xFFFu);      /* 整页没映射：跳到下一页开头 */
            continue;
        }
        while (b < hi && n < 79u && vmm_probe(dsp, b) != 0u) {
            uint8_t c = *(const uint8_t *)(uintptr_t)b;
            if (c < 0x20u || c > 0x7Eu) {
                break;
            }
            buf[n++] = (char)c;
            ++b;
        }
        if (n >= 16u) {
            buf[n] = '\0';
            sh_print(SH_ERR, "\n  [asc] ");
            sh_print(SH_ERR, buf);
            ++printed;
            a = b;
        } else {
            a += (n == 0u) ? 1u : n;
        }
    }
}

/* [N6] 把当前这批任务整批收掉并回 shell。给"事件循环卡死"的兜底用：
 * chrome 会 fork/clone 出子进程，只杀当前那一个是不够的，父进程没了子进程
 * 还在继续装库，shell 照样拿不回来。调用点（syscall64 的空闲看门狗）已经把
 * 全部任务限定在 task_reset 之后，所以这里可以无差别清。
 * schedule_away 是 noreturn，走了就不再回来。 */
void task_kill_all(void)
{
    int k;

    for (k = 0; k < (int)TASK_MAX; ++k) {
        if (g_tasks[k].state != TASK_FREE) {
            g_tasks[k].state = TASK_DEAD;
            g_tasks[k].exit_code = -2;
            g_tasks[k].term_sig = 0u;
        }
    }
    schedule_away();
}

/* [M7] 子进程结束（正常退出或被异常杀掉）时叫醒父进程。做法是直接把返回值写进父进程
 * 保存的那个中断帧的 rax：父进程当初在 wait() 里睡下去时，帧就是它 int 0x80 的帧，
 * 被换回来时 iretq 用的就是这一帧，于是从父进程看，wait() 这个系统调用"返回"了子进程的退出码。 */
static void notify_parent(task_t *cur, int code)
{
    task_t *p;

    cur->exit_code = code;
    cur->has_wait_code = 1u;

    if (cur->parent_pid >= TASK_MAX) {
        return;
    }
    p = &g_tasks[cur->parent_pid];
    if (p->state != TASK_WAIT || p->frame == 0u) {
        return;                        /* 父进程没在等，就留着僵尸位等它 wait */
    }
    /* [N5.3] Linux wait4 正阻塞：按 Linux 语义回子进程 pid，并把 status 写回用户地址。
     * 子进程和父进程 CR3 不同，写 status 前要临时切到父进程的页表。 */
    if (p->linux_wait_active != 0u) {
        if (p->linux_wait_pid != 0u && p->linux_wait_pid != cur->pid) {
            return;                    /* 等的是别的 pid，别叫醒它 */
        }
        if (p->linux_wait_status != 0u) {
            uint64_t old_cr3 = paging_get_cr3() & 0x000FFFFFFFFFF000ULL;
            vmm_load_cr3(p->cr3);
            *((uint32_t *)(uintptr_t)p->linux_wait_status) =
                ((uint32_t)code & 0xFFu) << 8;
            vmm_load_cr3(old_cr3);
        }
        ((struct regs *)(uintptr_t)p->frame)->rax = (uint64_t)cur->pid;
        p->linux_wait_active = 0u;
        p->linux_wait_status = 0u;
        g_last_wait_pid = cur->pid;
        p->state = TASK_READY;
        ++g_wait_count;
        cur->has_wait_code = 0u;
        return;
    }

    ((struct regs *)(uintptr_t)p->frame)->rax = (uint64_t)(int64_t)code;
    p->state = TASK_READY;             /* 唤醒：下一次调度就会轮到它 */
    ++g_wait_count;                    /* 这次 wait 是在阻塞路径上完成的 */
    cur->has_wait_code = 0u;           /* 退出码已经被取走 */
}

/* [N6] exit_group：Linux 语义是整个线程组退出，不是只退当前这一条。
 * 之前退化成单线程退出，chrome 主线程死后 10+ 个 worker 还活着，
 * task_run_all 永远不返回（现场就是"卡住 90 秒被看门狗收尸"）。 */
void task_exit_group(int code)
{
    uint32_t g = (g_tasks[g_current].tgid != 0u) ? g_tasks[g_current].tgid
                                                 : g_tasks[g_current].pid;
    uint32_t i;

    for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
        task_t *t = &g_tasks[i];
        if ((int)i == g_current || t->state == TASK_FREE ||
            t->state == TASK_DEAD) {
            continue;
        }
        if (t->tgid != g) {
            continue;
        }
        if (t->clear_child_tid != 0u && user_word_ok(t->clear_child_tid)) {
            *(uint32_t *)(uintptr_t)t->clear_child_tid = 0u;
            (void)task_futex_wake(t->clear_child_tid, 1u);
            t->clear_child_tid = 0u;
        }
        t->state = TASK_DEAD;
        t->exit_code = code;
        t->futex_waiting = 0u;
    }
    task_exit(code);
}

void task_exit(int code)
{
    task_t *cur = &g_tasks[g_current];
    /* [N2.2] pthread_join 的退出握手：CLONE_CHILD_CLEARTID 把 ctid 清零，
     * 再 futex_wake 等在它上面的 join 线程。清零必须在标 DEAD 之前做。 */
    if (cur->clear_child_tid != 0u && user_word_ok(cur->clear_child_tid)) {
        *(uint32_t *)(uintptr_t)cur->clear_child_tid = 0u;
        (void)task_futex_wake(cur->clear_child_tid, 1u);
        cur->clear_child_tid = 0u;
    }

    cur->state = TASK_DEAD;
    cur->fault_vector = 0;
    notify_parent(cur, code);
    schedule_away();
}

/* [N6] 主栈按需增长：chrome 正常要 8MB 栈，一次性映射浪费，改成缺页时补。
 * 只认"落在 [栈顶-8MB, 当前栈底) 且页不存在"的 #PF，其余照旧杀任务。 */
static uint64_t g_stack_top_va;
static uint64_t g_stack_low_va;

void task_stack_range_set(uint64_t top, uint64_t low)
{
    g_stack_top_va = top;
    g_stack_low_va = low;
}

int task_stack_grow(uint64_t cr2, uint64_t err)
{
    vmm_space_t *sp;
    uint64_t page;
    uint64_t limit;

    if (g_stack_top_va == 0u || g_stack_low_va == 0u) {
        return 0;
    }
    if ((err & 1u) != 0u) {
        return 0;                       /* 页存在：不是缺页，交给上层 */
    }
    if (cr2 >= g_stack_low_va || cr2 >= g_stack_top_va) {
        return 0;                       /* 不在待增长的窗口里 */
    }
    /* [N7] 上限从 64MB 抬到 192MB：b40 实测主进程的栈正好在
     * 0x60000000-64MB 处打穿（cr2=0x5bfffeb8、err=6 写不存在的页），
     * 说明 chrome 启动阶段真的用掉了 64MB 栈。再往上留 128MB。
     * 不能一口气放到 512MB：栈顶 0x60000000 减 512MB 就是 VMM_USER_BASE，
     * 会直接长进 chrome 自己的镜像（铺到 0x4D112DC8）。192MB 的下限是
     * 0x54000000，离镜像顶还有 115MB 余量。 */
    limit = (g_stack_top_va > (192ull << 20)) ? (g_stack_top_va - (192ull << 20))
                                              : 0u;
    if (cr2 < limit) {
        return 0;                       /* 超过上限：真的栈溢出，杀 */
    }
    if (!task_sched_active()) {
        return 0;
    }
    sp = vmm_current_space_ptr();
    if (sp == (vmm_space_t *)0) {
        return 0;
    }
    page = cr2 & ~0xFFFull;
    while (g_stack_low_va > page && g_stack_low_va > limit) {
        uint64_t va = g_stack_low_va - VMM_PAGE_SIZE;
        uint64_t pa;
        if (vmm_probe(sp, va) != 0u) {
            break;                      /* 这里已经有映射，别覆盖 */
        }
        pa = (uint64_t)(uintptr_t)phys_alloc_frame();
        if (pa == 0u) {
            return 0;
        }
        {
            uint64_t q;
            for (q = 0u; q < VMM_PAGE_SIZE; q += 8u) {
                *(uint64_t *)(uintptr_t)(pa + q) = 0u;
            }
        }
        if (vmm_map_4k(sp, va, pa, 1) != 0) {
            return 0;
        }
        g_stack_low_va = va;
    }
    return (cr2 >= g_stack_low_va) ? 1 : 0;
}

/* [N7] 内核栈底魔数。栈从 kstack_top 向下长，真踩到栈底就说明整块都用完了，
 * 也就是说溢出已经发生（会盖住相邻分配的下一块内核栈）。每 64 tick 扫一遍，
 * 一旦发现魔数被改，就把"哪条线程把栈吃穿了"直接打出来，而不是等它变成
 * 一条毫不相干的野指针崩溃。 */
#define KSTACK_MAGIC 0x4B535441434B4D47ull

static void kstack_seal(task_t *t)
{
    if (t->kstack_base == 0u) {
        return;
    }
    *(uint64_t *)(uintptr_t)t->kstack_base = KSTACK_MAGIC;
    *(uint64_t *)(uintptr_t)(t->kstack_base + 8u) = KSTACK_MAGIC;
}

static int g_kstk_reports;

static void kstack_check(void)
{
    uint32_t i;
    for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
        task_t *t = &g_tasks[i];
        if (t->state == TASK_FREE || t->kstack_base == 0u) {
            continue;
        }
        if (*(uint64_t *)(uintptr_t)t->kstack_base == KSTACK_MAGIC) {
            continue;
        }
        if (g_kstk_reports < 8) {
            ++g_kstk_reports;
            sh_print(SH_PLAIN, "  [kstk over] pid=");
            sh_print_u32(SH_PLAIN, t->pid);
            sh_print(SH_PLAIN, " st=");
            sh_print_u32(SH_PLAIN, (uint32_t)t->state);
            sh_print(SH_PLAIN, " nr=");
            sh_print_u32(SH_PLAIN, (uint32_t)t->dbg_nr);
            sh_newline();
        }
        kstack_seal(t);        /* 重新封上，避免同一条线程连锁报警 */
    }
}

void task_fault(struct regs *r)
{
    task_t *cur = &g_tasks[g_current];


    cur->state = TASK_DEAD;
    cur->fault_vector = (int32_t)r->vector;
    cur->fault_rip = r->rip;
    cur->fault_addr = 0u;
    cur->fault_error = r->error_code;   /* [M5] 0x6 = 页不存在 + 写 + 用户；0x7 = 页存在但被拒 */
    if (r->vector == 14u) {
        uint64_t cr2_value;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2_value));
        cur->fault_addr = cr2_value;
    }

    sh_print(SH_ERR, "[task] killed: pid=");
    sh_print_u32(SH_ERR, cur->pid);
    sh_print(SH_ERR, " name=");
    sh_print(SH_ERR, cur->name);
    sh_print(SH_ERR, " vector=");
    sh_print_u32(SH_ERR, (uint32_t)r->vector);
    sh_print(SH_ERR, " rip=");
    show_hex64(r->rip);
    /* [N7] 崩的那条指令所在的页，PTE 到底长什么样。
     * vector=13 只说明解引用了一个非规范地址（这种不写 CR2），完全没有别的线索；
     * 把 rip 这一页的 PTE 打出来，就能立刻区分"这是匿名按需页(coW 后 NX 被抹掉)"
     * 还是"文件映射的库代码"——之前在这里猜了两轮都猜反。 */
    {
        uint64_t fp = vmm_pte_query(r->rip);
        sh_print(SH_ERR, " ripte=");
        show_hex64(fp);
        sh_print(SH_ERR, " p=");
        sh_print_u32(SH_ERR, (uint32_t)(fp & PAGE_PRESENT));
        sh_print(SH_ERR, " nx=");
        sh_print_u32(SH_ERR, (uint32_t)((fp >> 63) & 1ull));
        sh_print(SH_ERR, " cw=");
        sh_print_u32(SH_ERR, (uint32_t)((fp >> 9) & 1ull));
        /* [N7] 直接给"哪个 .so + 文件内偏移"，不再事后拼 [fm] 日志。 */
        {
            const char *mname = (const char *)0;
            uint64_t moff = 0ull;

            if (lx_mod_lookup(r->rip, &mname, &moff) != 0) {
                sh_print(SH_ERR, " mod=");
                sh_print(SH_ERR, mname);
                sh_print(SH_ERR, "+");
                show_hex64(moff);
            } else {
                sh_print(SH_ERR, " mod=?");
            }
        }
    }
    sh_print(SH_ERR, " rsp=");
    show_hex64(r->rsp);
    sh_print(SH_ERR, " rbp=");
    show_hex64(r->rbp);
    /*
     * [N5.5 修] 这两处曾经只按"地址落在用户区"就解引用，用户区里并没有全映射，
     * 8MB 线程栈的崩溃点就能把 rbp 指到没映射的页上，于是内核自己 #PF、整机 panic。
     * 打印诊断信息不值得把机器打死：先查页表，映射了才读。
     * [N6] 另外线程的 cur->space 是空的，要用 vmm_current_space_ptr() 找拥有者。
     */
    {
        vmm_space_t *dsp = vmm_current_space_ptr();
        if (dsp != (vmm_space_t *)0 &&
            vmm_probe(dsp, r->rbp) != 0u &&
            vmm_probe(dsp, r->rbp + 8u) != 0u) {
            sh_print(SH_ERR, " [rbp]=");
            show_hex64(*(uint64_t *)(uintptr_t)r->rbp);
            sh_print(SH_ERR, " [rbp+8]=");
            show_hex64(*(uint64_t *)(uintptr_t)(r->rbp + 8u));
        }
        if (dsp != (vmm_space_t *)0 && vmm_probe(dsp, r->rsp) != 0u) {
            sh_print(SH_ERR, " ret=");
            show_hex64(*(uint64_t *)(uintptr_t)r->rsp);
        }
        /* [N6] 栈上一排返回地址：CHECK/int3 不打印信息时靠它反查调用者。
         * [N7] 6 个太少：libc++abi 的 abort_message 会把异常文本写在自己栈帧里，
         * 真正的调用者往往在 100~200 字节之外，放宽到 20 个才捞得到。 */
        if (dsp != (vmm_space_t *)0 && vmm_probe(dsp, r->rsp) != 0u &&
            vmm_probe(dsp, r->rsp + 160u) != 0u) {
            uint32_t k;
            sh_print(SH_ERR, " [stk]");
            for (k = 0u; k < 20u; ++k) {
                sh_print(SH_ERR, " ");
                show_hex64(*(uint64_t *)(uintptr_t)(r->rsp + (uint64_t)k * 8u));
            }
        }
        /* [N6] rbp 链往上爬 6 层：0x2d48518 那块是块间填充，正常执行根本到不了，
         * 只有"跳到上一个块尾巴 / 返回地址被改"才会落进去，链路比单个地址有用。 */
        {
            uint64_t fp = r->rbp;
            uint32_t lvl;
            for (lvl = 0u; lvl < 6u; ++lvl) {
                if (fp == 0u || vmm_probe(dsp, fp) == 0u ||
                    vmm_probe(dsp, fp + 8u) == 0u) {
                    break;
                }
                sh_print(SH_ERR, " [fp");
                sh_print_u32(SH_ERR, lvl);
                sh_print(SH_ERR, "]=");
                show_hex64(*(uint64_t *)(uintptr_t)(fp + 8u));
                fp = *(uint64_t *)(uintptr_t)fp;
            }
            /* 最近 12 次用户态采样：看看是不是"一路正常、最后一跳进坑"。 */
            sh_print(SH_ERR, " [rips]");
            for (lvl = 0u; lvl < 12u; ++lvl) {
                uint32_t pos = (g_rip_pos[g_current] + 16u - 12u + lvl) & 15u;
                sh_print(SH_ERR, " ");
                show_hex64(g_rip_ring[g_current][pos]);
            }
        }
    }
    /*
     * [N7] 通用寄存器快照。Chromium 的 CHECK 失败走 IMMEDIATE_CRASH（ud2/ud1，
     * vector=6），崩溃指令本身不带任何参数，光看 rip 只能定位到"哪一行"，
     * 定位不到"哪个对象、哪个下标"。把 15 个 GPR 打出来，配合反汇编里的
     * 取数偏移（size 在 +0xa0、data 在 +0x88 之类）就能直接读出越界下标。
     */
    {
        sh_print(SH_ERR, " [r] rax=");
        show_hex64(r->rax);
        sh_print(SH_ERR, " rbx=");
        show_hex64(r->rbx);
        sh_print(SH_ERR, " rcx=");
        show_hex64(r->rcx);
        sh_print(SH_ERR, " rdx=");
        show_hex64(r->rdx);
        sh_print(SH_ERR, " rsi=");
        show_hex64(r->rsi);
        sh_print(SH_ERR, " rdi=");
        show_hex64(r->rdi);
        sh_print(SH_ERR, " r8=");
        show_hex64(r->r8);
        sh_print(SH_ERR, " r10=");
        show_hex64(r->r10);
        sh_print(SH_ERR, " r11=");
        show_hex64(r->r11);
        sh_print(SH_ERR, " r12=");
        show_hex64(r->r12);
        sh_print(SH_ERR, " r13=");
        show_hex64(r->r13);
        sh_print(SH_ERR, " r14=");
        show_hex64(r->r14);
        sh_print(SH_ERR, " r15=");
        show_hex64(r->r15);
        /* [N6 b71] 若死在 _dl_fixup 里，r13 = link_map：
         * +0x00 l_addr / +0x08 l_name / +0x28 l_real / +0x40 l_info[]，
         * +0x68 = l_info[DT_STRTAB]。字段读出来看是零页还是乱指。 */
        {
            vmm_space_t *lsp = vmm_current_space_ptr();
            if (lsp != (vmm_space_t *)0 && r->r13 != 0u &&
                vmm_probe(lsp, r->r13) != 0u &&
                vmm_probe(lsp, r->r13 + 0x70u) != 0u) {
                const uint64_t *lm = (const uint64_t *)(uintptr_t)r->r13;
                sh_print(SH_ERR, " [lk] laddr=");
                show_hex64(lm[0]);
                sh_print(SH_ERR, " namep=");
                show_hex64(lm[1]);
                sh_print(SH_ERR, " lreal=");
                show_hex64(lm[0x28u / 8u]);
                sh_print(SH_ERR, " strtab=");
                show_hex64(lm[0x68u / 8u]);
                sh_print(SH_ERR, " symtab=");
                show_hex64(lm[0x70u / 8u]);
                if (lm[1] != 0u && vmm_probe(lsp, lm[1]) != 0u) {
                    const char *nm = (const char *)(uintptr_t)lm[1];
                    uint32_t ci;
                    sh_print(SH_ERR, " name=");
                    for (ci = 0u; ci < 24u && nm[ci] != '\0'; ++ci) {
                        char b2[2];
                        b2[0] = nm[ci];
                        b2[1] = 0;
                        sh_print(SH_ERR, b2);
                    }
                }
            }
        }
        /* 顺手把疑似容器对象的 size/data 两个字段读出来（映射了才读）。 */
        {
            vmm_space_t *osp = vmm_current_space_ptr();
            if (osp != (vmm_space_t *)0 && vmm_probe(osp, r->rax) != 0u &&
                vmm_probe(osp, r->rax + 0xa8u) != 0u) {
                const uint64_t *o = (const uint64_t *)(uintptr_t)r->rax;
                sh_print(SH_ERR, " [o] 88=");
                show_hex64(o[0x88u / 8u]);
                sh_print(SH_ERR, " 90=");
                show_hex64(o[0x90u / 8u]);
                sh_print(SH_ERR, " a0=");
                show_hex64(o[0xa0u / 8u]);
                sh_print(SH_ERR, " a8=");
                show_hex64(o[0xa8u / 8u]);
            }
        }
    }
    if (r->vector == 14u) {
        sh_print(SH_ERR, " cr2=");
        show_hex64(cur->fault_addr);
        sh_print(SH_ERR, " err=");
        show_hex64((uint64_t)r->error_code);
    }
    /*
     * [N7] Linux 语义纠偏：致命信号的默认动作是"终止整个进程"，不是只杀当前线程。
     * 以前这里只把出错的那一条线程标 DEAD，剩下的照跑。Chrome 的 CHECK 失败走的是
     * int3 -> IMMEDIATE_CRASH（vector=3），死的是 renderer 线程；它手里攥着的锁和
     * 条件变量再没有人放，剩下 27 条线程全部睡在 futex/epoll 上，整机看上去"全员静止"，
     * 连 --dump-dom 超时都不触发，每轮实验白等十分钟。
     * 改成按 cr3 找到同一线程组整组收掉（cr3==0 的内核/Shell 路径不动），run 立刻结束、
     * 控制权回到 Shell，失败结论马上能读到。
     */
    {
        uint32_t group_killed = 0u;
        uint32_t k;
        if (cur->cr3 != 0u) {
            for (k = 0u; k < (uint32_t)TASK_MAX; ++k) {
                if (k == (uint32_t)g_current) {
                    continue;
                }
                if (g_tasks[k].state == TASK_FREE ||
                    g_tasks[k].state == TASK_DEAD ||
                    g_tasks[k].cr3 != cur->cr3) {
                    continue;
                }
                g_tasks[k].state = TASK_DEAD;
                g_tasks[k].exit_code = -1;
                g_tasks[k].term_sig = (r->vector == 3u) ? 5u : 11u;  /* SIGTRAP / SIGSEGV */
                ++group_killed;
            }
        }
        if (group_killed != 0u) {
            sh_print(SH_ERR, " [group] also_killed=");
            sh_print_u32(SH_ERR, group_killed);
        }
    }
    sh_print(SH_ERR, "  (fatal: whole thread group torn down)");
    sh_newline();
    {
        vmm_space_t *asp = vmm_current_space_ptr();
        if (asp != (vmm_space_t *)0) {
            lx_scan_ascii(asp, r->rsp - 0x400u, r->rsp + 0x2000u);
            sh_newline();
        }
    }

    notify_parent(cur, -1);            /* [M7] 父进程的 wait() 会拿到 -1 */
    schedule_away();
}

void task_run_all(void)
{
    int first;

    if (g_current >= 0) {
        err("task: scheduler already running");
        return;
    }

    first = pick_next(-1);
    if (first < 0) {
        err("task: no READY task");
        return;
    }

    g_tasks[first].state = TASK_RUNNING;
    ++g_tasks[first].switches;
    g_current = first;
    g_quantum_left = TASK_QUANTUM_TICKS;
    ++g_switches;

    tss_set_rsp0(g_tasks[first].kstack_top);
    load_syscall_ctx(&g_tasks[first]);
    load_fs_ctx(&g_tasks[first]);
    g_active = 1;

    /*
     * 坑，M1 就踩过：zh_sched_enter 一进去就把 rsp 拨到任务栈上、马上 iretq。中间来一个
     * 时钟中断，CPU 会把它中断帧压到我们正要用的那块栈顶，把引导帧踩坏，现象是任务一启动
     * 就 #GP、rip 指向垃圾。所以压帧换栈期间必须 cli，iretq 会按帧里的 RFLAGS 把 IF=1 还回去。
     */
    __asm__ volatile("cli");

    /* [M5] 进第一个任务之前也把 CR3 换成它的（内核映射仍在，换完照旧能跑）。 */
    if (g_tasks[first].cr3 != 0u) {
        vmm_load_cr3(g_tasks[first].cr3);
    }

    zh_sched_enter(g_tasks[first].frame);   /* 保存 Shell 现场后跳进第一个任务 */

    /* 走到这一行 = 所有任务都结束，zh_sched_leave 把 Shell 现场还了回来。 */
    vmm_load_cr3(vmm_kernel_cr3());         /* [M5] 兜底：地址空间回到内核自己的 */
    write_fs_base(0u);                      /* [N2.3] 别把线程 TLS 带进 Shell */
    __asm__ volatile("sti");                /* 回来时 IF 还是 0，不开中断键盘就没反应了 */
    g_active = 0;
    g_current = -1;
}

/* 用户程序：还是直接铺机器码（M1/M2 的老办法，不引汇编器）           */

typedef struct {
    uint8_t *base;
    uint32_t pos;
} emitter_t;

static void put8(emitter_t *e, uint8_t byte)
{
    if (e->pos < TASK_PROG_CAP) {
        e->base[e->pos++] = byte;
    }
}

static void put32(emitter_t *e, uint32_t value)
{
    put8(e, (uint8_t)(value & 0xFFu));
    put8(e, (uint8_t)((value >> 8) & 0xFFu));
    put8(e, (uint8_t)((value >> 16) & 0xFFu));
    put8(e, (uint8_t)((value >> 24) & 0xFFu));
}

/* mov ebx, imm32  -> BB id     （循环计数器，跨 int 0x80 不会丢） */
static void emit_mov_ebx(emitter_t *e, uint32_t imm)
{
    put8(e, 0xBBu);
    put32(e, imm);
}

/* mov edi, imm32  -> BF id     （参数 1） */
static void emit_mov_edi(emitter_t *e, uint32_t imm)
{
    put8(e, 0xBFu);
    put32(e, imm);
}

/* mov eax, imm32  -> B8 id     （系统调用号） */
static void emit_mov_eax(emitter_t *e, uint32_t imm)
{
    put8(e, 0xB8u);
    put32(e, imm);
}

/* int 0x80  -> CD 80 */
static void emit_int80(emitter_t *e)
{
    put8(e, 0xCDu);
    put8(e, 0x80u);
}

/* dec ebx  -> FF CB */
static void emit_dec_ebx(emitter_t *e)
{
    put8(e, 0xFFu);
    put8(e, 0xCBu);
}

/* jnz rel8  -> 75 cb   （向后跳到同窗口内的 label 偏移） */
static void emit_jnz_to(emitter_t *e, uint32_t label)
{
    const uint32_t after = e->pos + 2u;
    const int32_t rel = (int32_t)label - (int32_t)after;

    put8(e, 0x75u);
    put8(e, (uint8_t)(int8_t)rel);
}

/* xor edi, edi  -> 31 FF   （exit 的参数：0） */
static void emit_xor_edi(emitter_t *e)
{
    put8(e, 0x31u);
    put8(e, 0xFFu);
}

/* mov byte ptr [disp32], imm8  -> C6 04 25 disp32 imm8（mod=00 r/m=100 必须带 SIB 0x25） */
static void emit_store_byte(emitter_t *e, uint32_t addr, uint8_t value)
{
    put8(e, 0xC6u);
    put8(e, 0x04u);
    put8(e, 0x25u);
    put32(e, addr);
    put8(e, value);
}

/*
 * 一个任务的用户程序就是这几行：
 *   mov ebx, count
 * loop:
 *   sys_putc(letter)        打印一个字母，内核代打，用户态碰不到显存
 *   sys_sleep(sleep_ticks)  睡几个 tick 让出 CPU，脚底下是 hlt 循环
 *   dec ebx
 *   jnz loop
 *   [可选] mov byte [0xB8F34], 'X'   故意越权写显存，做 #PF
 *   sys_exit(0)
 * 返回写进去的字节数。
 */
static uint32_t build_task_program(uint8_t *win, uint32_t count, char letter,
                                   uint32_t sleep_ticks, int fault_at_end,
                                   uint32_t fault_addr)
{
    emitter_t e;
    uint32_t loop_label;

    e.base = win;
    e.pos = 0u;

    emit_mov_ebx(&e, count);
    loop_label = e.pos;
    emit_mov_edi(&e, (uint32_t)(uint8_t)letter);
    emit_mov_eax(&e, ZH_SYS_PUTC);
    emit_int80(&e);
    emit_mov_edi(&e, sleep_ticks);
    emit_mov_eax(&e, ZH_SYS_SLEEP);
    emit_int80(&e);
    emit_dec_ebx(&e);
    emit_jnz_to(&e, loop_label);

    if (fault_at_end) {
        /* [M5] 越权写的是"自己窗口里故意没映射的那一页"：
         * 页表是 4KB 粒度的，所以这一页真的不存在，用户一写就是 #PF(P=0)。 */
        emit_store_byte(&e, fault_addr, (uint8_t)'X');
    }

    emit_xor_edi(&e);
    emit_mov_eax(&e, ZH_SYS_EXIT);
    emit_int80(&e);

    return e.pos;
}

/* `taskrun` 的验收主体                                               */

int task_demo(int mode)
{
    int pid_a;
    int pid_b;
    uint32_t count_a = 12u;
    uint32_t count_b = 12u;
    const uint32_t sleep_ticks = 3u;
    /* 窗口里的第 255 页：512 页里只映射了第 0 页（代码）和最后一页（栈），
     * 这一页是空的 ， 用户写它就是 #PF，而且 error 的 P 位为 0。 */
    const uint64_t hole_va = VMM_USER_BASE + 0x000FF000ULL;

    if (task_init() != 0) {
        return -1;
    }
    task_reset();

    pid_a = task_create_va("A");
    pid_b = task_create_va("B");
    if (pid_a < 0 || pid_b < 0) {
        err("task: could not create both processes");
        return -1;
    }

    if (mode == 1) {
        count_b = 5u;   /* 故障模式：B 打 5 个字母就去踩那个空页 */
    }

    /* 把程序铺进各自代码页的物理地址（内核恒等映射，可以直接写）。
     * 程序字节是位置无关的，所以同样的代码在两个进程的同一个 VA 上各跑一份。 */
    build_task_program(task_code_phys((uint32_t)pid_a), count_a, 'A',
                       sleep_ticks, 0, 0u);
    build_task_program(task_code_phys((uint32_t)pid_b), count_b, 'B',
                       sleep_ticks, (mode != 0), (uint32_t)hole_va);

    /* 交代现场 */
    info(mode == 0 ? "task self-test (M5): two ring3 processes, private 4 KB page tables"
                   : "task self-test (M5): process B faults on an unmapped page");
    plain("  quantum   : 2 ticks (100Hz) -> 20 ms per slice");
    plain("  per proc  : own PML4+PDPT+PD+PT + own 4 KB code page + own 4 KB stack page");
    plain("  same VA   : both execute at 0x40000000, both stacks at 0x401FF000");
    plain("  isolation : same VA -> different frames -> own CR3 on every switch");
    plain("  hole      : VA 0x400FF000 not mapped (only 2 of 512 pages exist)");

    sh_print(SH_PLAIN, "  task A    : pid=");
    sh_print_u32(SH_PLAIN, (uint32_t)pid_a);
    sh_print(SH_PLAIN, " cr3=");
    show_hex64(task_cr3((uint32_t)pid_a));
    sh_print(SH_PLAIN, " code_pa=");
    show_hex64(g_tasks[pid_a].code_pa);
    sh_newline();
    sh_print(SH_PLAIN, "              kstack_top=");
    show_hex64(g_tasks[pid_a].kstack_top);
    sh_newline();

    sh_print(SH_PLAIN, "  task B    : pid=");
    sh_print_u32(SH_PLAIN, (uint32_t)pid_b);
    sh_print(SH_PLAIN, " cr3=");
    show_hex64(task_cr3((uint32_t)pid_b));
    sh_print(SH_PLAIN, " code_pa=");
    show_hex64(g_tasks[pid_b].code_pa);
    sh_newline();
    sh_print(SH_PLAIN, "              kstack_top=");
    show_hex64(g_tasks[pid_b].kstack_top);
    sh_newline();

    /* 自检：用软件按页表走一遍，确认"切 CR3 之后内核还能取指"。
     * 这是 M5 最容易翻车的地方 ， 内核那一半没挂好，mov cr3 的下一条指令就 #PF。 */
    sh_print(SH_PLAIN, "  self-check: kern ");
    show_hex64(vmm_walk(&g_tasks[pid_a].space, (uint64_t)(uintptr_t)&vmm_load_cr3));
    sh_print(SH_PLAIN, "  code ");
    show_hex64(vmm_walk(&g_tasks[pid_a].space, VMM_USER_BASE));
    sh_print(SH_PLAIN, "  stk ");
    show_hex64(vmm_walk(&g_tasks[pid_a].space, VMM_USER_BASE + VMM_USER_SPAN - VMM_PAGE_SIZE));
    sh_print(SH_PLAIN, "  hole ");
    show_hex64(vmm_walk(&g_tasks[pid_a].space, hole_va));
    sh_newline();

    /* `taskrun dry`：只建进程、只打印，不进 ring3 ， 用来单独检查页表本身。 */
    if (mode == 2) {
        sh_print(SH_PLAIN, "  raw A: pml4[0]=");
        show_hex64(*(uint64_t *)(uintptr_t)g_tasks[pid_a].space.pml4_pa);
        sh_print(SH_PLAIN, " pdpt[0]=");
        show_hex64(*(uint64_t *)(uintptr_t)(g_tasks[pid_a].space.pdpt_pa + 0u));
        sh_print(SH_PLAIN, " pdpt[1]=");
        show_hex64(*(uint64_t *)(uintptr_t)(g_tasks[pid_a].space.pdpt_pa + 8u));
        sh_newline();
        sh_print(SH_PLAIN, "         pd[0]=");
        show_hex64(*(uint64_t *)(uintptr_t)g_tasks[pid_a].space.pd_pa);
        sh_print(SH_PLAIN, " pt[0]=");
        {
            uint64_t pt0 = g_tasks[pid_a].space.pt_pages[0];
            show_hex64(pt0 != 0u ? *(uint64_t *)(uintptr_t)pt0 : 0u);
            sh_print(SH_PLAIN, " pt[511]=");
            show_hex64(pt0 != 0u ? *(uint64_t *)(uintptr_t)(pt0 + 511u * 8u) : 0u);
        }
        sh_newline();
        ok("dry run: both processes created, scheduler NOT started");
        return 0;
    }

    warn(mode == 0 ? "-- now running: expect A and B to interleave --"
                   : "-- now running: expect B to die alone, A to finish --");

    /* 开始调度 */
    task_run_all();

    /* 所有任务都结束（或被杀）之后 */
    ok("back in ring 0: all tasks are gone, Shell has the CPU again");

    task_dump();

    if (mode == 0) {
        if (g_tasks[pid_a].exit_code == 0 && g_tasks[pid_a].fault_vector == 0 &&
            g_tasks[pid_b].exit_code == 0 && g_tasks[pid_b].fault_vector == 0 &&
            g_switches >= 10u) {
            ok("M4 PASS: two tasks ran interleaved, both exited normally");
        } else {
            err("M4 FAIL: see the table above");
        }

        /* [M5] 三条硬指标：各有一份 CR3、CR3 互不相同、同一个 VA 落到不同物理页。 */
        if (g_tasks[pid_a].cr3 != 0u && g_tasks[pid_b].cr3 != 0u &&
            g_tasks[pid_a].cr3 != g_tasks[pid_b].cr3 &&
            g_tasks[pid_a].cr3 != vmm_kernel_cr3() &&
            g_tasks[pid_a].user_base == g_tasks[pid_b].user_base &&
            g_tasks[pid_a].code_pa != g_tasks[pid_b].code_pa) {
            ok("M5 PASS: same VA 0x40000000 -> different frames, each process has its own CR3");
        } else {
            err("M5 FAIL: see the address space table above");
        }
    } else {
        if (g_tasks[pid_b].fault_vector == 14 &&
            g_tasks[pid_b].fault_addr == hole_va &&
            g_tasks[pid_a].fault_vector == 0 && g_tasks[pid_a].exit_code == 0) {
            ok("M4 PASS: only the faulting task died, the other one kept running");
        } else {
            err("M4 FAIL: see the table above");
        }

        /* 页表是 4KB 粒度的，所以"窗口里没映射的那一页"真的是空的：
         * error code 6 = bit1(W)=1 + bit2(U)=1 + bit0(P)=0 ， 页不存在，不是权限。 */
        if (g_tasks[pid_b].fault_error == 6u &&
            g_tasks[pid_a].cr3 != g_tasks[pid_b].cr3) {
            ok("M5 PASS: #PF on an unmapped 4 KB page (error 6 = not present+write+user)");
        } else {
            err("M5 FAIL: unexpected page fault error code");
        }
    }

    return 0;
}

/* `tasks` 命令                                                       */

void task_dump(void)
{
    uint32_t i;
    int any = 0;

    info("Task table (M4 preemptive round-robin):");
    plain("  PID  NAME  STATE    TICKS  SWITCH  RESULT");

    for (i = 0u; i < TASK_MAX; ++i) {
        const task_t *t = &g_tasks[i];

        if (t->state == TASK_FREE && t->kstack_base == 0u) {
            continue;
        }
        any = 1;

        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, i);
        sh_print(SH_PLAIN, "    ");
        show_field(t->name, 6u);
        show_field(state_name(t->state), 9u);
        sh_print(SH_PLAIN, " ");
        sh_print_u32(SH_PLAIN, (uint32_t)t->ticks);
        sh_print(SH_PLAIN, "    ");
        sh_print_u32(SH_PLAIN, (uint32_t)t->switches);
        sh_print(SH_PLAIN, "      ");

        if (t->fault_vector != 0) {
            sh_print(SH_ERR, "killed by vector ");
            sh_print_u32(SH_ERR, (uint32_t)t->fault_vector);
            if (t->fault_vector == 14) {
                sh_print(SH_ERR, " (#PF) at cr2=");
                show_hex64(t->fault_addr);
            } else if (t->fault_vector == 13) {
                sh_print(SH_ERR, " (#GP)");
            }
            sh_newline();
        } else if (t->state == TASK_DEAD) {
            sh_print(SH_OK, "exit ");
            sh_print_u32(SH_OK, (uint32_t)t->exit_code);
            sh_newline();
        } else {
            sh_print(SH_WARN, (t->state == TASK_RUNNING) ? "on CPU" : "waiting");
            sh_newline();
        }
    }

    if (!any) {
        plain("  (no task yet - run 'taskrun' first)");
        return;
    }

    sh_print(SH_PLAIN, "  context switches: ");
    sh_print_u32(SH_PLAIN, (uint32_t)g_switches);
    sh_print(SH_PLAIN, "   tasks created: ");
    sh_print_u32(SH_PLAIN, g_created);
    sh_newline();

    /* [M5] 每个进程的地址空间 */
    info("Process address spaces (M5, 4 KB pages):");
    plain("  PID  CR3                USER VA              CODE PA              PAGES");
    for (i = 0u; i < TASK_MAX; ++i) {
        const task_t *t = &g_tasks[i];
        uint32_t pages;

        if (!t->space_ready) {
            continue;
        }
        pages = vmm_count_mapped(&t->space);

        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, i);
        sh_print(SH_PLAIN, "    ");
        show_hex64(t->cr3);
        sh_print(SH_PLAIN, "  ");
        show_hex64(t->user_base);
        sh_print(SH_PLAIN, "  ");
        show_hex64(t->code_pa);
        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, pages);
        sh_print(SH_PLAIN, "/512");
        sh_newline();
    }
    sh_print(SH_PLAIN, "  current CR3: ");
    show_hex64(paging_get_cr3() & 0x000FFFFFFFFFF000ULL);
    sh_print(SH_PLAIN, "   kernel CR3: ");
    show_hex64(vmm_kernel_cr3());
    sh_newline();
}

/* [ADD] M17：信号需要的"可写 TCB"访问点                               */

/* 按下标取可写 TCB：越界或空槽返回 0。signal.c 用它置 pending 位。 */
task_t *task_slot(uint32_t idx)
{
    if (idx >= TASK_MAX) {
        return (task_t *)0;
    }
    if (g_tasks[idx].state == TASK_FREE && g_tasks[idx].kstack_base == 0u) {
        return (task_t *)0;
    }
    return &g_tasks[idx];
}

/* 按 pid 取可写 TCB（本版 pid 就等于槽位下标；分开写是为了以后好改）。 */
task_t *task_slot_pid(uint32_t pid)
{
    return task_slot(pid);
}

/* 当前正在跑的任务 TCB；内核自己在跑时返回 0。 */
task_t *task_current_slot(void)
{
    if (g_current < 0 || g_current >= (int)TASK_MAX) {
        return (task_t *)0;
    }
    return &g_tasks[g_current];
}

/* [M17] 被信号杀死。跟 task_exit 的差别是退出码记成 128 + sig（Linux 的 WIFSIGNALED 语义），
 * 信号号留在 term_sig 里，父进程 wait 回来能分清"正常退出 42"和"被 Ctrl-C 打断(130)"。
 * 这里不把 fault_vector 写成信号号：信号不是异常，进程不算 crash。 */
void task_terminate_by_signal(uint32_t sig)
{
    task_t *cur;
    int code;

    if (g_current < 0 || g_current >= (int)TASK_MAX) {
        for (;;) {
            __asm__ volatile("cli; hlt");
        }
    }
    cur = &g_tasks[g_current];
    code = 128 + (int)sig;

    cur->term_sig = sig;
    cur->fault_vector = 0;
    cur->state = TASK_DEAD;
    cur->foreground = 0u;

    sh_print(SH_ERR, "[kernel] pid ");
    sh_print_u32(SH_ERR, cur->pid);
    sh_print(SH_ERR, " terminated by ");
    sh_print(SH_ERR, task_signal_name(sig));
    sh_print(SH_ERR, " (");
    sh_print_u32(SH_ERR, sig);
    sh_print(SH_ERR, "), exit code ");
    sh_print_u32(SH_ERR, (uint32_t)code);
    sh_newline();

    notify_parent(cur, code);
    schedule_away();                   /* 不返回 */
}

/*
 * [M17] waitpid：只等指定 pid 的子进程。Linux 的 wait4 里 pid 的语义：
 * pid > 0 只等这一个，pid == -1 等任意一个，pid == 0 等同进程组（本版不做）。
 * 实现就是 task_wait_current() 再加一层"这个子进程是不是我要等的"过滤。
 */
int task_waitpid_current(struct regs *r, int32_t pid, uint32_t flags)
{
    task_t *cur;
    uint32_t i;

    if (!g_active || g_current < 0 || g_current >= (int)TASK_MAX) {
        return -1;
    }
    cur = &g_tasks[g_current];

    /* 1) 已经退出的目标子进程：交回退出码并收尸 */
    for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
        task_t *c = &g_tasks[i];
        if (c->state != TASK_DEAD || c->parent_pid != cur->pid ||
            c->has_wait_code == 0u) {
            continue;
        }
        if (pid >= 0 && (uint32_t)pid != i) {
            continue;
        }
        {
            int code = c->exit_code;
            c->has_wait_code = 0u;
            file_table_init(c->fds, ZH_MAX_FDS);
            c->state = TASK_FREE;
            g_last_wait_pid = i;
            ++g_wait_count;
            return code;
        }
    }

    /* 2) [ADD] M18：被 SIGSTOP 停住的子进程也算"有状态变化"（Linux 的 WUNTRACED）。
     *    这里不收尸、也不释放槽位：它还活着，只是不在 CPU 上。 */
    if ((flags & ZH_WUNTRACED) != 0u) {
        for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
            task_t *c = &g_tasks[i];
            if (c->parent_pid != cur->pid || c->state != TASK_STOP) {
                continue;
            }
            if (pid >= 0 && (uint32_t)pid != i) {
                continue;
            }
            return ZH_WSTOPPED | (int)c->term_sig;   /* 0x10000 | 信号号 */
        }
    }

    /* 3) [ADD] M18：WNOHANG ， 没有可收的状态就立刻返回 0，不睡 */
    if ((flags & ZH_WNOHANG) != 0u) {
        for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
            const task_t *c = &g_tasks[i];
            if (c->parent_pid != cur->pid || c->state == TASK_FREE ||
                c->state == TASK_DEAD) {
                continue;
            }
            if (pid >= 0 && (uint32_t)pid != i) {
                continue;
            }
            return 0;                    /* 这个孩子还活着（跑着或停着） */
        }
        return -1;                       /* 根本没有这个孩子 */
    }

    /* 4) 目标子进程还活着：睡下（子进程退出时把退出码写进本帧的 rax） */
    for (i = 0u; i < (uint32_t)TASK_MAX; ++i) {
        const task_t *c = &g_tasks[i];
        if (c->parent_pid != cur->pid || c->state == TASK_FREE ||
            c->state == TASK_DEAD) {
            continue;
        }
        if (pid >= 0 && (uint32_t)pid != i) {
            continue;
        }
        cur->frame = (uint64_t)(uintptr_t)r;
        cur->state = TASK_WAIT;
        schedule_away();
        return -1;                     /* 不可达 */
    }

    return -1;                         /* 没有这个子进程（Linux 的 ECHILD） */
}

/* [ADD] M18：信号捕获（蹦床页 + sigreturn）与作业控制（STOP / CONT）     */

static uint64_t g_sigreturn_count;
static uint32_t g_stop_count;
static uint32_t g_continue_count;

uint64_t task_sigreturn_count(void) { return g_sigreturn_count; }
uint32_t task_stop_count(void)      { return g_stop_count; }
uint32_t task_continue_count(void)  { return g_continue_count; }

int task_state_of(uint32_t pid)
{
    const task_t *t = task_lookup(pid);

    if (t == (const task_t *)0) {
        return -1;
    }
    return (int)t->state;
}

/*
 * [M18] 信号蹦床页，位置在进程地址空间里栈页下面那一页。
 * 用户 handler 结束时不能直接 ret 回被打断的地方，因为中断帧藏在 TCB 里，只有内核知道
 * 怎么把 22 个寄存器加 rip/cs/rflags/rsp/ss 原样还回去。所以压栈时把"返回地址"写成
 * 这一页上的 7 个字节：
 *     b8 18 00 00 00   mov eax, 24   ; SYS_SIGRETURN
 *     cd 80            int 0x80
 * handler 一 ret 就落到这里，再进内核，由 sys_sigreturn 把整帧扣回去。glibc 的
 * __restore_rt 干的是同一件事，用的是 rt_sigreturn。这一页延迟创建，第一次真要送 handler 才分配。
 */
int task_install_trampoline(task_t *t)
{
    const uint64_t va = VMM_USER_BASE + VMM_USER_SPAN - 2u * VMM_PAGE_SIZE;
    uint64_t pa;
    uint8_t *mem;

    if (t == (task_t *)0) {
        return -1;
    }
    if (t->tramp_pa != 0u) {
        return 0;                       /* 已经有了（fork 继承来的那份） */
    }
    pa = (uint64_t)(uintptr_t)phys_alloc_frame();
    if (pa == 0u) {
        return -1;
    }
    mem = (uint8_t *)(uintptr_t)pa;     /* 恒等映射：内核可以直接写物理页 */
    mem[0] = 0xB8u;                     /* mov eax, imm32 */
    mem[1] = (uint8_t)(ZH_SYS_SIGRETURN & 0xFFu);
    mem[2] = 0u;
    mem[3] = 0u;
    mem[4] = 0u;
    mem[5] = 0xCDu;                     /* int imm8 */
    mem[6] = 0x80u;
    for (unsigned i = 7u; i < PHYS_PAGE_SIZE; ++i) {
        mem[i] = 0x90u;                 /* 后面全填 nop，防止误落进去执行垃圾 */
    }
    if (vmm_map_4k(&t->space, va, pa, 1) != 0) {
        phys_free_frame((void *)(uintptr_t)pa);
        return -1;
    }
    t->tramp_pa = pa;
    return 0;
}

/*
 * [M18] sigreturn：把进 handler 前保存的那一整帧原样扣回中断帧。做完之后 iretq 回到
 * 被信号打断的那条指令，程序完全不知道刚才有 handler 插进来过，就是 Linux 的
 * __NR_rt_sigreturn 干的事。
 */
int task_sigreturn(struct regs *r)
{
    task_t *cur;
    uint32_t i;

    if (g_current < 0 || g_current >= (int)TASK_MAX || r == (struct regs *)0) {
        return -1;
    }
    cur = &g_tasks[g_current];
    if (!cur->sig_in_handler) {
        return -1;                      /* 没人进过 handler，这调用是坏的 */
    }
    for (i = 0u; i < TASK_FRAME_QWORDS; ++i) {
        ((uint64_t *)(void *)r)[i] = cur->sig_frame[i];
    }
    cur->sig_mask &= ~(1u << (cur->sig_handling - 1u));   /* 解掉 handler 期间的屏蔽 */
    cur->sig_handling = 0u;
    cur->sig_in_handler = 0u;
    ++g_sigreturn_count;
    return 0;
}

/*
 * [M18] SIGSTOP 的默认动作：把自己停住再换人。跟"退出"的区别是不收尸、不释放槽位、
 * 不动 exit_code，只是不再进 pick_next 的候选名单（它只挑 TASK_READY）。
 * 父进程如果正阻塞在 waitpid 里，要叫醒它并告诉它孩子停住了，Linux 里就是 WUNTRACED 的语义。
 */
void task_stop_current(uint32_t sig, struct regs *r)
{
    task_t *cur;
    task_t *p;

    if (g_current < 0 || g_current >= (int)TASK_MAX) {
        for (;;) {
            __asm__ volatile("cli; hlt");
        }
    }
    cur = &g_tasks[g_current];
    /* 唤醒（SIGCONT）时 schedule_away 要靠 TCB 上的 frame 做 iretq，
     * 所以停住之前必须把"现在这一帧"记下来，否则醒来会跳进一个旧的现场。 */
    if (r != (struct regs *)0) {
        cur->frame = (uint64_t)(uintptr_t)r;
    }
    cur->state = TASK_STOP;
    cur->term_sig = sig;                /* 停住它的信号号（WUNTRACED 报这个） */
    cur->foreground = 0u;
    ++g_stop_count;

    sh_print(SH_WARN, "[kernel] pid ");
    sh_print_u32(SH_WARN, cur->pid);
    sh_print(SH_WARN, " stopped by ");
    sh_print(SH_WARN, task_signal_name(sig));
    sh_print(SH_WARN, " -- it stays in memory until SIGCONT");
    sh_newline();

    /* 叫醒在等它的父进程（阻塞 waitpid + WUNTRACED 的组合） */
    if (cur->parent_pid < TASK_MAX) {
        p = &g_tasks[cur->parent_pid];
        if (p->state == TASK_WAIT && p->frame != 0u) {
            ((struct regs *)(uintptr_t)p->frame)->rax =
                (uint64_t)(int64_t)(ZH_WSTOPPED | (int)sig);
            p->state = TASK_READY;
        }
    }
    schedule_away();                    /* 不返回 */
}

/*
 * [M18] SIGCONT：把停住的进程放回就绪队列。返回 1 说明它确实被停过，
 * Linux 里 SIGCONT 对没停的进程是无副作用的。
 */
int task_continue_pid(uint32_t pid)
{
    task_t *t = task_slot_pid(pid);

    if (t == (task_t *)0 || t->state != TASK_STOP) {
        return 0;
    }
    t->state = TASK_READY;
    t->term_sig = 0u;
    ++g_continue_count;

    sh_print(SH_WARN, "[kernel] pid ");
    sh_print_u32(SH_WARN, t->pid);
    sh_print(SH_WARN, " continued (SIGCONT): back in the ready queue");
    sh_newline();
    return 1;
}

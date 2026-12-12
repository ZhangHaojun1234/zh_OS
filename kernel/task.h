/* task.h - TCB 与每任务内核栈、抢占和轮转调度的对外声明 */

#ifndef ZH_OS_TASK_H
#define ZH_OS_TASK_H

#include <stdint.h>

#include "vmm.h"
#include "../fs/file.h"   /* [ADD] M9：每进程 fd 表 */   /* [M5] 每进程地址空间 */
#include "elf.h"   /* [M6] ELF 装载：task_create_elf 的参数类型 elf_image_t */

struct regs;   /* 中断帧，定义在 kernel/isr.h */

/*
 * M4 要解决的问题。M1/M2 的用户态是一次性的：进 ring3 跑一段，靠 sys_exit 或 #PF
 * 回内核，全程只有一个执行流，也没有"谁在跑"这回事。多任务在 Linux 那边由四块拼成：
 *   1) 每个任务有自己的内核栈，用户态一旦陷进来，CPU 按 TSS.RSP0 换栈。这就是
 *      kstack_top 的用处，换任务时写进 TSS.RSP0。
 *   2) 每个任务有自己的完整现场。现场不是几个寄存器，而是中断帧（struct regs：
 *      15 个通用寄存器加 vector/error 加 rip/cs/rflags/rsp/ss）。记住这帧在哪块栈上，
 *      恢复时 rsp 指回去、弹寄存器、iretq，就完事。
 *   3) 有一个抢占点，就是时钟中断（IRQ0）。每次进来把当前帧地址记进 TCB，配额用完换人。
 *   4) 有一个就绪队列，本版就是定长 TCB 数组加从当前位置往后找 READY，等价于 Linux 里
 *      最简单的 O(n) 轮转，没有优先级也没有 CFS。
 *
 * 跟 Linux 还差什么（M4 之后仍然缺的）：没有 fork/exec/wait，任务是内核启动时造出来的，
 * 不是用户态生出来的；没有独立地址空间，所有任务共用一张页表，各自只被限制在自己的
 * 2MB 大页里，靠 U/S 位做不到"互相看不见"，那只是"用户看不见内核"；没有优先级、
 * 没有睡眠队列、没有 SIGCHLD/SIGKILL 这类语义；调度点在中断里，内核本身不可抢占。
 * M5 换成 4KB 页表加独立 CR3 之后，第二条才会补上。
 */

#define TASK_MAX            64
#define TASK_KSTACK_BYTES   32768ull     /* 每任务内核栈：32768 字节，16 字节对齐
                                          * [N7] 原来是 8KB。linux_write() 一个函数
                                          * 就在栈上开 4KB 缓冲，加上中断帧、struct
                                          * regs、以及中断里还会调 sched_tick ——
                                          * 8KB 余量太小，溢出会踩到相邻的下一块内核栈，
                                          * 表现就是"随机线程随机时刻寄存器变野指针"。
                                          * 32KB 对 chrome 这种深调用链是安全的余量。 */
#define TASK_QUANTUM_TICKS  2ull         /* 时间片：100Hz 下 2 tick = 20ms */
#define TASK_USER_WINDOW    0x200000ull  /* 每任务 2MB 用户窗口（= 一个 2MB 大页） */

/* 中断帧共 22 个 8 字节槽：15 个通用寄存器 + vector + error + rip/cs/rflags/rsp/ss */
#define TASK_FRAME_QWORDS   22u

/* [ADD] M18：信号常量必须在 task_t 之前，因为 TCB 里按 ZH_SIG_MAX 开 handler 数组 */
#define ZH_SIG_NONE     0u
#define ZH_SIGINT       2u      /* Ctrl-C */
#define ZH_SIGKILL      9u      /* 不可捕获、不可忽略 */
#define ZH_SIGTERM     15u      /* kill 的默认 */
#define ZH_SIGCHLD     17u      /* 子进程退出时给父进程的通知 */
#define ZH_SIGCONT     18u      /* [ADD] M18：让停住的进程继续 */
#define ZH_SIGSTOP     19u      /* [ADD] M18：停住（不可捕获） */
#define ZH_SIGTSTP     20u      /* [ADD] M18：Ctrl-Z ， 可捕获的"停住" */
#define ZH_SIG_MAX     32u

enum task_state {
    TASK_FREE    = 0,   /* 槽位空 */
    TASK_READY   = 1,   /* 就绪，等待被调度 */
    TASK_RUNNING = 2,   /* 正在 CPU 上跑 */
    TASK_DEAD    = 3,   /* 已退出或因异常被杀 */
    TASK_WAIT    = 4,   /* [M7] 阻塞在 wait()：等子进程退出，调度器先跳过它 */
    TASK_STOP    = 5,   /* [ADD] M18：被 SIGSTOP 停住；pick_next 跳过，直到 SIGCONT */
    TASK_FUTEX   = 6,   /* [ADD] N2.2：阻塞在 futex(FUTEX_WAIT)，等同一个字上的 wake */
};

typedef struct {
    uint32_t pid;
    uint32_t state;             /* enum task_state */
    const char *name;

    uint64_t kstack_base;       /* 内核栈底（页帧分配器给的地址） */
    uint64_t kstack_top;        /* 内核栈顶 = base + TASK_KSTACK_BYTES，写进 TSS.RSP0 */
    uint64_t frame;             /* 上次被换出时的中断帧地址；首次运行前是造好的引导帧 */

    uint64_t user_base;         /* 2MB 用户窗口基址（代码从 +0 开始，栈在窗口顶端） */
    uint64_t user_sp;
    uint64_t entry;

    uint64_t ticks;             /* 累计占用 CPU 的 tick 数 */
    uint64_t switches;          /* 被换入的次数 */

    int32_t  exit_code;         /* sys_exit 的返回值 */
    int32_t  fault_vector;      /* 0 = 正常；否则是杀它的异常向量（14 = #PF, 13 = #GP） */
    uint64_t fault_addr;        /* #PF 时的 CR2（出错的线性地址） */
    uint64_t fault_rip;
    uint64_t fault_error;       /* [M5] 异常帧里的 error code（0x6 = 页不存在 + 写 + 用户） */

    /* [M5] 每进程独立地址空间 */
    vmm_space_t space;          /* 自己的 PML4/PDPT/PD/PT */
    uint64_t cr3;               /* = space.cr3；0 = 老路径（共用内核页表，不做切换） */
    uint64_t code_pa;           /* 用户代码页的物理地址（内核往里铺机器码用） */
    uint64_t stack_pa;          /* 用户栈页的物理地址 */
    uint32_t space_ready;       /* 地址空间已经建好（重复 taskrun 时复用，不泄漏帧） */

    /* [ADD] N1.2：syscall 指令入口的用户现场，切换任务时随 TCB 保存/恢复 */
    uint64_t syscall_rsp;
    uint64_t syscall_rip;
    uint64_t syscall_rflags;

    /* [ADD] N2.1：clone 出来的线程。tgid 是线程组首进程的 pid；线程共享父进程的
     * 地址空间（space_ready=0，cr3 指向父进程那套页表），退出时不能销毁它。 */
    uint32_t tgid;
    uint32_t is_thread;
    uint64_t fs_base;           /* [N2.3] 每线程 TLS 的 FS 基址 */
    uint64_t clear_child_tid;   /* [N2.2] CLONE_CHILD_CLEARTID 的用户地址 */
    uint64_t futex_addr;        /* [N2.2] 正在等哪个用户地址 */
    uint32_t futex_waiting;     /* [N2.2] 1 = 阻塞在 futex */
    uint64_t futex_deadline;    /* [N6] FUTEX_WAIT 带超时时，到点的全局 tick；0 = 无限等 */
    uint32_t futex_bits;        /* [N6] FUTEX_WAIT_BITSET 的掩码：只有 WAKE_BITSET 掩码
                                 * 与它相交才允许叫醒（Chrome 的 JobTaskSource 靠这个
                                 * 区分“有活干”和“要退出”，一律唤醒会让它的状态机
                                 * 跳到不该去的分支） */
    uint64_t dbg_nr;            /* [N6] 最后进入的 Linux syscall 号（超时快照用） */
    uint64_t dbg_rip;           /* [N6] 最近一次被时钟打断时的用户态 RIP */

    /* [M7] fork / wait */
    uint32_t parent_pid;        /* fork 出来的子进程记父进程；0xFFFFFFFF = 无父进程 */
    uint32_t has_wait_code;     /* 已经退出、退出码还没被父进程 wait 取走（僵尸位） */
    uint64_t linux_wait_status; /* [N5.3] Linux wait4 的 status 用户地址；0 = 老 wait 语义 */
    uint32_t linux_wait_pid;    /* [N5.3] wait4 指定 pid；0 = 任意 */
    uint32_t linux_wait_active; /* [N5.3] 父进程正阻塞在 Linux wait4 */

    /* [M9] 每进程文件描述符表。N2.4 起 TCB 里存的是一块 per-task 后备区，
     * fds 指针在 CLONE_FILES 时直接指向父线程的表，做到真正共享。 */
    zfile_t  fd_storage[ZH_MAX_FDS];
    zfile_t *fds;

    /* [ADD] M17：信号 */
    uint32_t sig_pending;       /* 待处理信号位图（bit n = 信号 n） */
    uint32_t term_sig;          /* 非 0 = 是被这个信号杀死的（Linux 的 exit_signal） */
    uint32_t sig_mask;          /* 屏蔽字：这些位上的信号先不送（M17 只做保存/恢复） */
    uint32_t foreground;        /* 1 = 它是前台进程（Ctrl-C 的接收者） */

    /* [ADD] M18：信号捕获（handler + sigreturn）。N2.4 起 sig_handler 也是指针，
     * CLONE_SIGHAND 的线程共享同一张 handler 表。 */
    uint64_t sig_handler_storage[ZH_SIG_MAX];
    uint64_t *sig_handler;      /* 用户 handler 地址；0 = 默认动作 */
    uint64_t sig_flags[ZH_SIG_MAX];    /* [N5.4d] rt_sigaction 的 sa_flags */
    uint64_t sig_restorer[ZH_SIG_MAX]; /* [N5.4d] SA_RESTORER 的返回蹦床地址 */
    uint32_t sig_linux_frame;   /* [N5.4d] 1 = 这套 handler 由 glibc 装，用 Linux rt_sigframe */
    uint64_t sig_frame[TASK_FRAME_QWORDS]; /* 进 handler 之前那一整帧（22 个 qword） */
    uint32_t sig_in_handler;    /* 1 = 正在 handler 里（防嵌套覆盖 sig_frame） */
    uint32_t sig_handling;      /* 正在处理的信号号（sigreturn 时用它解屏蔽） */
    uint64_t tramp_pa;          /* 信号蹦床页物理地址（VA 在栈页下面一页） */
    uint64_t sigalt_sp;         /* [N5.4d] sigaltstack 的 ss_sp；0 = 没设备用栈 */
    uint64_t sigalt_size;       /* [N5.4d] ss_size */
    uint32_t sigalt_flags;      /* [N5.4d] ss_flags（SS_ONSTACK/SS_DISABLE） */
} task_t;

/* 内核侧接口                                                         */

/* 幂等初始化：只清空 64 个 TCB；2MB 用户窗口改为按需分配（N1.2）。0 成功，-1 失败。 */
int task_init(void);

/* 把所有槽位复位成 FREE（保留已分配的用户窗口与内核栈，重复运行不泄漏）。 */
void task_reset(void);

/* 造一个任务：分配内核栈 + 造引导帧，返回 pid；失败返回 -1。 */
int task_create(const char *name, uint64_t entry, uint64_t user_sp);

/*
 * [M5] 造一个带独立地址空间的任务：自己的 PML4/PDPT/PD/PT 加代码页加栈页，代码页映到
 * VMM_USER_BASE，栈页映到窗口最顶上一页，其余 510 页故意不映射，用户一碰就 #PF
 * （error 的 P 位为 0）。返回 pid，失败 -1。地址空间建好之后重复调用会复用，不漏帧。
 */
int task_create_va(const char *name);

/*
 * [M6] 用一段 ELF64 文件建进程：地址空间还是 M5 那套（PML4/PDPT/PD/PT 加栈页），
 * 代码页不由内核铺了，交给 elf_load_into() 按 PT_LOAD 逐段装进来，入口取 e_entry。
 * img 回填装载统计（段数、页数、字节数）。返回 pid，失败 -1。
 */
int task_create_elf(const char *name, const uint8_t *blob, uint64_t size,
                    elf_image_t *img);

/* [N4.2b] 带 interpreter 的 ELF：先装 main，再装 interp，boot 到 interp。 */
int task_create_elf_dyn(const char *name, const uint8_t *blob, uint64_t size,
                        const uint8_t *interp_blob, uint64_t interp_size,
                        elf_image_t *img);

/* [N6] 从 ramfs 节点建进程（主程序按页映射、不预读），栈放在 1GB arena 顶部。
 * 给 chrome-headless-shell 这种 216MB 的大程序用。返回 pid，失败 -1。 */
struct ramfs_node;

/* 额外 argv（不含 argv[0]），给 chrome 这种必须带 --no-sandbox 的程序用；
 * 没有参数就传 (const char *const *)0, 0。 */
int task_create_elf_node(const char *name, struct ramfs_node *main_node,
                         struct ramfs_node *interp_node,
                         const char *const *extra_argv, int extra_n,
                         elf_image_t *img);

/*
 * [M7] fork：把当前任务和它此刻的现场复制成第二个任务。地址空间由 vmm_space_clone()
 * 整页复制（这时还没做 COW）；子进程的引导帧是父进程中断帧的副本，只把 rax 改成 0；
 * 于是父子都从 int 0x80 的下一条继续跑，父拿到子 pid，子拿到 0。Linux 的 fork 返回值
 * 语义就是这么来的：一份寄存器映像复制两份。返回子进程 pid，失败 -1。
 */
int task_fork_current(struct regs *r);

/*
 * [N2.1] clone(CLONE_VM|...)：造一个和当前任务共享地址空间的线程 TCB。
 * 子线程从 clone 的下一条用户指令继续，rax=0；父线程拿到子线程 pid。
 * 目前只接受共享地址空间（CLONE_VM），独立地址空间仍走 fork。
 */
int task_clone_current(struct regs *r, uint64_t flags, uint64_t child_stack,
                       uint64_t tls, uint64_t clear_child_tid);

/* [N2.1] 已经创建过多少个线程 TCB（自检用）。 */
uint32_t task_thread_count(void);

/* [N2.2] futex(FUTEX_WAIT/WAKE)：等/唤醒同一个用户地址上的线程。 */
/* [N9] Chrome 自杀时把用户栈上的返回地址反查成 模块+偏移。只做一次。 */
void task_abort_backtrace(struct regs *r);

int task_futex_wait_current(struct regs *r, uint64_t uaddr, uint64_t val,
                            uint64_t timeout, uint32_t absolute, uint32_t bits);
uint32_t task_futex_wake(uint64_t uaddr, uint32_t count);
uint32_t task_futex_wake_bits(uint64_t uaddr, uint32_t count, uint32_t bits);
/* [N6] glibc condvar 的 broadcast 走 REQUEUE：搬等待者到另一个 futex 字上。 */
uint32_t task_futex_requeue(uint64_t uaddr, uint32_t nr_wake, uint64_t uaddr2,
                            uint32_t nr_requeue);

/* [N6] chrome 卡死取证：记最后 syscall 号，超时时拍快照，事后打印。 */
void task_dbg_set_nr(uint64_t nr);
void task_dbg_set_call(uint64_t nr, uint64_t a, uint64_t b);
void task_dbg_take_snapshot(void);
void task_dbg_dump(void);
/* [N6] 阻塞在 syscall 里的线程：从用户栈里捞调用链。 */
void task_dbg_user_stack(int want);
void task_dbg_set_frame(uint64_t frame);

/* [N2.3] arch_prctl(ARCH_SET_FS/ARCH_GET_FS)：每线程 FS 基址。 */
int task_arch_prctl_current(struct regs *r, uint64_t code, uint64_t addr);
uint64_t task_fs_base_current(void);

/*
 * [M7] wait：取一个已退出子进程的退出码。有僵尸子进程就直接返回它的退出码并释放槽位；
 * 有活着的子进程就把自己标成 TASK_WAIT、调 schedule_away() 让出 CPU，子进程退出时把码
 * 写回这个帧的 rax，父进程被换回来时 syscall 就"返回"了；没有子进程返回 -1。
 * 阻塞那条分支不会返回到调用者。
 */
int task_wait_current(struct regs *r);

/*
 * [M8] exec：把当前任务的映像换成一段 ELF，pid 不变，地址空间换新的。
 * 新建一个 vmm 空间（旧的不回收，写进已知限制），装载 ELF，映射一页新栈；然后把中断帧
 * 里的 rip 改成 e_entry、rsp 改成新栈顶、rax/rbp 等清零，于是 syscall_dispatch 返回后
 * iretq 直接落在新程序入口，旧程序从这一刻从内存里消失。Linux 的 start_thread() 也是改
 * pt_regs。最后 mov cr3 到新空间，内核栈在新空间里照旧映射着。成功 0，失败 -1。
 */
int task_exec_current(struct regs *r, const uint8_t *blob, uint64_t size,
                      elf_image_t *img);

/*
 * [M11] 带参数的 exec，也就是 Linux execve(path, argv, envp) 里 argv 那部分。内核把每个
 * 参数字符串拷到新地址空间的栈页底部，在那页里排一个指针数组，然后把 rdi=argc、
 * rsi=&argv[0] 交给新程序 _start，程序这才知道"我叫什么、带了什么参数"。
 * argv 为 NULL 时等价于老的 exec(path)。
 */
int task_exec_current_argv(struct regs *r, const uint8_t *blob, uint64_t size,
                           elf_image_t *img, char *const *argv, uint32_t argc);

/* [N5.3] Linux execve 的内核侧实现：真正的初始栈 + PT_INTERP 装载。
 * 成功时不返回，r 已被改成新程序入口；失败返回 -1，旧映像保持不动。
 * [N6] src_node 非空时忽略 blob，直接从 pakfs 节点按需读页装载（chrome 216MB
 * 塞不进 64KB 的 execve 缓冲，zygote 的 execve 全走这一条）。 */
int task_exec_current_linux(struct regs *r, const uint8_t *blob, uint64_t size,
                            struct ramfs_node *src_node,
                            elf_image_t *img, char *const *argv, uint32_t argc,
                            char *const *envp, uint32_t envc);

/* [M7] 当前正在跑的任务 pid；没有任务在跑时返回 0xFFFFFFFF。 */
uint32_t task_current_pid(void);
uint64_t task_last_user_rip(uint32_t back);

/* [ADD] M17：信号 API（常量已在文件上方定义） */

/* 信号名（给 kill 命令和日志用）；未知返回 "SIG?"。 */
const char *task_signal_name(uint32_t sig);

/*
 * [M17] 投递一个信号：只往 sig_pending 置一位，不立刻打断对方。真正送达是在那个进程
 * 下一次从内核回 ring3 的那一刻（interrupt_dispatch 的出口），对应 Linux 里 ret_from_intr
 * 检查 _TIF_SIGPENDING 的位置。返回 0 成功，-1 表示没有这个 pid。
 */
int task_signal(uint32_t pid, uint32_t sig);

/* [M17] 给"前台进程"发信号（Ctrl-C 走这里）；没有前台进程时返回 -1。 */
int task_signal_foreground(uint32_t sig);

/* [M17] 设置/查询前台进程（shell 在 fork+exec 之后、wait 之前调用）。 */
void task_set_foreground(uint32_t pid);
void task_clear_foreground(void);   /* [M17] 前台没了（子进程已退出）：清零所有标记 */
uint32_t task_foreground_pid(void);

/*
 * [M17] 在"内核到用户"的边界上查待处理信号。有默认动作要执行时：终止类（SIGKILL /
 * SIGINT / SIGTERM 且没装 handler）就自杀并 schedule_away()，不返回，退出码 128 + sig，
 * 父进程 wait 能拿到；其余情况清 pending，让 iretq 照常回 ring3。
 */
void task_check_signals(struct regs *r);

/* [M17] 槽位访问（signal.c 用）：按 pid / 按下标取可写的 TCB，取不到返回 0。 */
task_t *task_slot_pid(uint32_t pid);
task_t *task_slot(uint32_t idx);
task_t *task_current_slot(void);

/* [M17] 被信号杀死：标 DEAD、退出码 128+sig、叫醒父进程、换人跑（不返回）。 */
void task_terminate_by_signal(uint32_t sig) __attribute__((noreturn));

/* [M7] 指定 pid 的 waitpid：等某个子进程（pid < 0 表示任意一个）。 */
int task_waitpid_current(struct regs *r, int32_t pid, uint32_t flags);

/* [N5.3] 最近一次 waitpid 收尸的子进程 pid；给 Linux wait4 的返回值用。 */
uint32_t task_last_wait_pid(void);

/* [ADD] M18：waitpid 的 flags（与 Linux 同名，只做本版用得到的那两位） */
#define ZH_WNOHANG   0x00000001  /* 不阻塞：没有已结束的子进程就返回 0 */
#define ZH_WUNTRACED 0x00000002  /* 被 SIGSTOP 停住的子进程也算"有状态变化" */
#define ZH_WSTOPPED  0x00010000  /* 返回值里的停止标记：0x10000 | 信号号 */

/* [ADD] M18：sys_sigreturn 的实体：把 sig_frame 原样扣回中断帧（恢复整帧） */
int task_sigreturn(struct regs *r);

/* [ADD] M18：任务状态查询（SYS_GETSTATE 用；相当于 /proc/<pid>/stat 的第一个字母） */
int task_state_of(uint32_t pid);

/* [ADD] M18：SIGSTOP 的默认动作 ， 把自己标成 TASK_STOP 然后让人（不返回）。 */
void task_stop_current(uint32_t sig, struct regs *r) __attribute__((noreturn));

/* [ADD] M18：SIGCONT ， 把停住的进程重新放回就绪队列。返回 1 = 它确实曾被停住。 */
int task_continue_pid(uint32_t pid);

/* [ADD] M18：把一个任务装进蹦床页（第一次送 handler 之前调用；幂等） */
int task_install_trampoline(task_t *t);

/* [ADD] M18：作业控制计数（jobs 的 PASS 判定用） */
uint32_t task_stop_count(void);
uint32_t task_continue_count(void);
uint64_t task_sigreturn_count(void);

/* [M17] 计数：一共投递了几个信号、有几个真的送到了（terminate 或 handler）。 */
uint32_t task_signal_send_count(void);
uint32_t task_signal_deliver_count(void);
/* [M7] 计数：一共 fork 了几次、wait 成功了几次（供 `elf fork` 做 PASS 判定）。 */
uint32_t task_fork_count(void);
uint32_t task_wait_count(void);

/* [M8] 一共成功 exec 了几次（供 `elf exec` 做 PASS 判定）。 */
uint32_t task_exec_count(void);

/* [ADD] M12：exec 日志开关（0 = 只留结论，给 mm 命令用） */
void task_set_exec_verbose(int on);
int task_exec_verbose_enabled(void);

/* [ADD] M12：地址空间回收统计（回收了几套 mm / 几个用户页） */
uint32_t task_reclaim_space_count(void);
uint32_t task_reclaim_page_count(void);

/* [M9] 当前任务的 fd 表（syscall 层 open/read/close 用）；没有任务在跑时返回 0。 */
zfile_t *task_current_fds(void);

/* [M5] 第 pid 个任务的代码页物理地址（内核在这里铺机器码；恒等映射可直接写）。 */
uint8_t *task_code_phys(uint32_t pid);

/* [M5] 第 pid 个任务的私有窗口虚拟地址基点（本版所有任务都是 VMM_USER_BASE）。 */
uint64_t task_va_base(uint32_t pid);

/* [M5] 第 pid 个任务的 CR3；没有独立地址空间时返回 0。 */
uint64_t task_cr3(uint32_t pid);

/* [M5] 当前在跑的任务的用户窗口虚拟地址基点，没有任务返回 0。给 syscall.c 的
 * copy_from_user 用：M5 之后用户指针是虚拟地址，不能拿 M1 那块窗口的物理地址去比。 */
uint64_t task_user_window_current(void);

/* [M5] 按 pid 取 TCB（只读；槽位空返回 0）。给 `vmspace` 命令打印页表用。 */
const task_t *task_lookup(uint32_t pid);

/* 第 pid 个任务的 2MB 用户窗口基址（pid 越界返回 0）。 */
uint8_t *task_user_window(uint32_t pid);

/* 让用户窗口所在的那个 2MB 大页对 ring3 可访问（四级页表 U/S 全置 1）。 */
void task_allow_user_window(uint8_t *win);

/* 从这里开始跑所有 READY 任务；所有任务都结束后返回（回到 Shell）。 */
void task_run_all(void);

/* 调度器是否正在运行（sys_exit / 异常处理据此决定"交还 Shell"还是"杀掉任务"）。 */
int task_sched_active(void);

/* IRQ0 抢占点：由 isr.c 在 pit_irq_handler() 之后调用。可能直接切换、不返回。 */
void sched_tick(struct regs *r);

/* [N6] 临时看门狗：打开后每 500 个 tick 打印一次当前任务的用户态 RIP，
 * 最多 20 行。只在跑 chrome 这种长时间不返回的程序时打开。 */
void task_watchdog_set(int on);
void task_kill_all(void);   /* [N6] 整批收掉当前任务并回 shell（noreturn 语义） */

/* sys_exit：把当前任务标成 DEAD，然后切到下一个任务（不返回）。 */
void task_exit(int code) __attribute__((noreturn));
void task_exit_group(int code) __attribute__((noreturn));   /* [N6] 整组退出 */

/* 用户态异常：杀掉当前任务、切到下一个（不返回）。CPU/内核自己的异常不走这里。 */
void task_fault(struct regs *r) __attribute__((noreturn));

/* [N6] 主栈缺页增长：cr2 落在栈窗口内且页不存在时补一页，返回 1 = 已修好。 */
void task_stack_range_set(uint64_t top, uint64_t low);
int task_stack_grow(uint64_t cr2, uint64_t err);

/* `tasks` 命令：打印 TCB 表。 */
void task_dump(void);

/* `taskrun` 命令：mode 0 = 正常双任务；mode 1 = 让 B 故意触发 #PF 被单独杀掉。 */
int task_demo(int mode);

/* kernel/task_switch.asm 提供的三个"永不按常规返回"的入口            */
/*
 * zh_sched_enter / zh_sched_leave 故意不标 noreturn。它们确实是成对返回的，任务全死光
 * 之后 zh_sched_leave 会 ret 回 task_run_all；标了 noreturn，GCC 会把 task_run_all 里
 * call 之后的收尾代码整段删掉，那就永远回不到 Shell。这跟 ring3.h 里 usermode_enter 一样。
 */
void zh_sched_enter(uint64_t frame);   /* 保存 Shell 现场后跳进第一个任务 */
void zh_sched_leave(void);             /* 所有任务结束后回到 Shell 现场 */
void zh_resume_frame(uint64_t frame) __attribute__((noreturn)); /* 按中断帧恢复某个任务 */

#endif /* ZH_OS_TASK_H */

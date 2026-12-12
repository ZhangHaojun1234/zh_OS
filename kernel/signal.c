/* signal.c - 信号的 pending 位图、默认动作，送达点只放在回用户态那一帧 */

#include "task.h"

#include "isr.h"
#include "syscall.h"
#include "syscall64.h"       /* [N8] lx_mod_lookup：把栈上的返回地址反查成 模块+偏移 */
#include "paging.h"          /* [ADD] M18：VMM_USER_BASE / VMM_USER_SPAN / VMM_PAGE_SIZE */
#include "../shell/shell.h"

/* [N8] SIGABRT 栈回溯。
 * Chrome 因为 `new T[n]` 负长度自杀，而那一刻用户栈还没被 unwind，
 * 返回地址链是完好的。之前试过挂在 write(fd=2) 上，但那条消息并不是
 * 经 linux_write 出去的（挂了钩子一次都没触发），改挂在信号送达点最稳。 */
static void lx_bt_hex(uint64_t v)
{
    char b[19];
    uint32_t i;

    b[0] = '0';
    b[1] = 'x';
    for (i = 0u; i < 16u; ++i) {
        uint32_t nib = (uint32_t)((v >> (60u - 4u * i)) & 0xFu);
        b[2u + i] = (char)((nib < 10u) ? ((char)('0' + nib))
                                       : ((char)('a' + (nib - 10u))));
    }
    b[18] = 0;
    sh_print(SH_PLAIN, b);
}

void task_abort_backtrace(struct regs *r)
{
    static uint32_t done;
    uint32_t k;

    if (done != 0u || r == (struct regs *)0 || (r->cs & 3u) != 3u) {
        return;
    }
    done = 1u;
    lx_neg_dump();          /* [N11] 先把"谁返回过 -1"摊开 */
    sh_print(SH_PLAIN, "[bt] rsp=");
    lx_bt_hex(r->rsp);
    sh_print(SH_PLAIN, " rip=");
    lx_bt_hex(r->rip);
    sh_print(SH_PLAIN, "\n");
    /* [N6 b69w] 栈金丝雀现场：fs 基址 + fs:0x28 的金丝雀值 + 栈上同值副本数。
     * 栈保护比对失败只有两种可能：帧内金丝雀被写坏，或 fs:0x28 在函数执行中被改。
     * 副本数为 0 说明帧内金丝雀全被踩；fs28 异常说明 TLS 区被踩。 */
    {
        uint64_t fsb = task_fs_base_current();
        uint8_t cb[8];
        uint64_t canary = 0u;
        uint64_t slot = 0u;
        uint32_t bi;
        uint32_t hits = 0u;

        sh_print(SH_PLAIN, "[bt] fs=");
        lx_bt_hex(fsb);
        if (syscall_copy_from_user(fsb + 0x28u, cb, 8u) == 0) {
            for (bi = 0u; bi < 8u; ++bi) {
                canary |= ((uint64_t)cb[bi]) << (8u * bi);
            }
        }
        sh_print(SH_PLAIN, " fs28=");
        lx_bt_hex(canary);
        if (syscall_copy_from_user(r->rbp - 0x20u, cb, 8u) == 0) {
            for (bi = 0u; bi < 8u; ++bi) {
                slot |= ((uint64_t)cb[bi]) << (8u * bi);
            }
        }
        sh_print(SH_PLAIN, " rbp20=");
        lx_bt_hex(slot);
        for (bi = 0u; bi < 256u; ++bi) {
            uint8_t qb[8];
            uint64_t q = 0u;
            uint32_t bj;

            if (syscall_copy_from_user(r->rsp + (uint64_t)bi * 8u, qb, 8u) != 0) {
                break;
            }
            for (bj = 0u; bj < 8u; ++bj) {
                q |= ((uint64_t)qb[bj]) << (8u * bj);
            }
            if (q == canary) {
                ++hits;
            }
        }
        sh_print(SH_PLAIN, " canary_copies=");
        {
            char hb[8];
            hb[0] = (char)('0' + ((hits / 10u) % 10u));
            hb[1] = (char)('0' + (hits % 10u));
            hb[2] = 0;
            sh_print(SH_PLAIN, hb);
        }
        sh_print(SH_PLAIN, "\n");
    }
    for (k = 0u; k < 128u; ++k) {
        uint8_t qb[8];
        uint64_t q = 0u;
        const char *nm = (const char *)0;
        uint64_t mo = 0u;
        uint32_t bi;

        if (syscall_copy_from_user(r->rsp + (uint64_t)k * 8u, qb, 8u) != 0) {
            break;                  /* 走到栈顶没映射的地方就停 */
        }
        for (bi = 0u; bi < 8u; ++bi) {
            q |= ((uint64_t)qb[bi]) << (8u * bi);
        }
        /* [N10] 精确找"谁调用了 __throw_bad_array_new_length"。
         * 该函数在 chrome 里是 vaddr 0x5e1d2d0（运行时 0x45e1d2d0），
         * 它是 noreturn，所以栈上一定留着调用者的返回地址 ra，
         * 且 ra-5 处那条指令必须正好是 `e8 rel32`、目标等于该函数。
         * 这个判据比"值落在模块区间里"强得多，能直接把噪声帧筛掉。 */
        if (q >= 0x40000000ull && q < 0x4D300000ull && q >= 5u) {
            uint8_t pre[5];
            if (syscall_copy_from_user(q - 5u, pre, 5u) == 0 && pre[0] == 0xE8u) {
                int32_t rel = (int32_t)((uint32_t)pre[1] |
                                        ((uint32_t)pre[2] << 8) |
                                        ((uint32_t)pre[3] << 16) |
                                        ((uint32_t)pre[4] << 24));
                if ((uint64_t)((int64_t)q + (int64_t)rel) == 0x45E1D2D0ull) {
                    sh_print(SH_PLAIN, "[bt!] caller ret=");
                    lx_bt_hex(q);
                    sh_print(SH_PLAIN, " k=");
                    sh_print_u32(SH_PLAIN, k);
                    sh_print(SH_PLAIN, "\n");
                }
            }
        }
        if (lx_mod_lookup(q, &nm, &mo) == 0) {
            continue;
        }
        sh_print(SH_PLAIN, "[bt] ");
        sh_print_u32(SH_PLAIN, k);
        sh_print(SH_PLAIN, " ");
        sh_print(SH_PLAIN, nm);
        sh_print(SH_PLAIN, "+");
        lx_bt_hex(mo);
        sh_print(SH_PLAIN, "\n");
    }
}


/* [M17] 计数：投递了几个、真的送到（终止）了几个 */
static uint32_t g_sig_sent;
static uint32_t g_sig_delivered;

uint32_t task_signal_send_count(void)
{
    return g_sig_sent;
}

uint32_t task_signal_deliver_count(void)
{
    return g_sig_delivered;
}

const char *task_signal_name(uint32_t sig)
{
    switch (sig) {
    case ZH_SIGINT:   return "SIGINT";
    case ZH_SIGKILL:  return "SIGKILL";
    case ZH_SIGTERM:  return "SIGTERM";
    case ZH_SIGCONT:  return "SIGCONT";   /* [ADD] M18 */
    case ZH_SIGSTOP:  return "SIGSTOP";   /* [ADD] M18 */
    case ZH_SIGTSTP:  return "SIGTSTP";   /* [ADD] M18 */
    case ZH_SIGCHLD:  return "SIGCHLD";
    default:          return "SIG?";
    }
}

/*
 * 投递：只置 pending 位。这里不碰对方的中断帧，对方可能正躺在自己内核栈上跑内核代码，
 * 也可能在 ring3。改帧是送达那一步的事，而且是它自己改自己的帧。
 */
int task_signal(uint32_t pid, uint32_t sig)
{
    task_t *t;

    if (sig == ZH_SIG_NONE || sig >= ZH_SIG_MAX) {
        return -1;
    }
    t = task_slot_pid(pid);
    if (t == (task_t *)0) {
        return -1;
    }
    if (t->state == TASK_FREE || t->state == TASK_DEAD) {
        return -1;                    /* 已经死了，信号没意义（Linux 也是 ESRCH） */
    }

    t->sig_pending |= (1u << sig);
    ++g_sig_sent;

    /*
     * [ADD] M18 的关键一步，对应 Linux 的 signal_wake_up_state：SIGCONT 不能指望"pending
     * 位等它自己回 ring3 时查"，因为它被停住了，根本跑不到任何检查点。所以对 TASK_STOP
     * 的进程必须直接放回就绪队列。第一版只置位，结果 fg 1 打印完 SIGCONT 之后进程一动不动，
     * jobs 里还是 Stopped，屏幕上的 tick 一个都不往下走。
     */
    if (sig == ZH_SIGCONT && (t->state == TASK_STOP ||
                              t->state == TASK_WAIT)) {
        t->sig_pending &= ~(1u << sig);
        (void)task_continue_pid(t->pid);
    }
    return 0;
}

int task_signal_foreground(uint32_t sig)
{
    uint32_t i;

    for (i = 0u; i < TASK_MAX; ++i) {
        task_t *t = task_slot(i);
        if (t->state != TASK_FREE && t->state != TASK_DEAD && t->foreground != 0u) {
            return task_signal(t->pid, sig);
        }
    }
    return -1;
}

void task_set_foreground(uint32_t pid)
{
    uint32_t i;

    for (i = 0u; i < TASK_MAX; ++i) {
        if (task_slot(i)->pid == pid) {
            task_slot(i)->foreground = 1u;
        }
    }
}

void task_clear_foreground(void)
{
    uint32_t i;

    for (i = 0u; i < TASK_MAX; ++i) {
        task_slot(i)->foreground = 0u;
    }
}

uint32_t task_foreground_pid(void)
{
    uint32_t i;

    for (i = 0u; i < TASK_MAX; ++i) {
        const task_t *t = task_slot(i);
        if (t->state != TASK_FREE && t->state != TASK_DEAD && t->foreground != 0u) {
            return t->pid;
        }
    }
    return 0xFFFFFFFFu;
}

/*
 * [ADD] M18：把一帧改成"去执行用户 handler"，跟 Linux setup_rt_frame() 做的一样：
 * 1) 当前整帧（22 个 qword）存进 TCB 的 sig_frame，handler 返回后要原样还回去；
 * 2) 在用户栈上压一个返回地址，值是蹦床页地址，也就是那段 7 字节的 int 0x80；
 * 3) rip 改成用户 handler，rdi 给信号号（handler(sig)），rax 清 0。
 * handler 最后一条 ret 弹出第 2 步压的地址，跳进蹦床，SYS_SIGRETURN，整帧复原。
 */
static void deliver_to_handler(task_t *cur, struct regs *r, uint32_t sig)
{
    uint64_t rax_saved = r->rax;
    uint64_t slot;
    uint32_t i;

    if (task_install_trampoline(cur) != 0) {
        return;                      /* 没帧可分配：这次算了，留在 pending 里 */
    }

    for (i = 0u; i < TASK_FRAME_QWORDS; ++i) {
        cur->sig_frame[i] = ((uint64_t *)(void *)r)[i];
    }

    /* 返回地址槽：对齐到 16 字节边界再减 8，让 handler 拿到 rsp ≡ 8 (mod 16)
     * （SysV ABI 要求：函数入口处 rsp+8 是 16 的倍数，否则 movaps 会 #GP） */
    slot = (r->rsp & ~0xFULL) - 8u;
    *((uint64_t *)(uintptr_t)slot) =
        VMM_USER_BASE + VMM_USER_SPAN - 2u * VMM_PAGE_SIZE;

    r->rsp = slot;
    r->rip = cur->sig_handler[sig];
    r->rdi = (uint64_t)sig;
    r->rax = 0u;
    (void)rax_saved;

    cur->sig_in_handler = 1u;
    cur->sig_handling = sig;
    cur->sig_mask |= (1u << (sig - 1u));   /* handler 期间屏蔽自己（glibc 位图：信号 n 在 bit n-1） */
}

/*
 * [N5.4d] Linux 风格送达：glibc 在 x86_64 上装 handler 时会给 SA_RESTORER，
 * 并把 restorer 填成 __restore_rt（mov $15,%rax; syscall）。所以帧必须按 Linux
 * 的 rt_sigframe 摆：
 *   [rsp]      pretcode (restorer)
 *   [rsp+8]    ucontext { uc_flags, uc_link, uc_stack, uc_mcontext, uc_sigmask }
 *   [rsp+312]  siginfo (128 字节)
 * 少了 ucontext，glibc 的 handler 一进门读 uc_mcontext 就崩。
 */
#define LX_FRAME_BYTES   440u
#define LX_UC_OFF        8u
#define LX_MC_OFF        48u      /* 8 + 40 */
#define LX_MASK_OFF      304u     /* 8 + 40 + 256 */
#define LX_INFO_OFF      312u     /* 8 + 304 */

static void put64(uint8_t *p, uint64_t v)
{
    *(uint64_t *)(void *)p = v;
}

static void deliver_linux_frame(task_t *cur, struct regs *r, uint32_t sig)
{
    const uint64_t flags = cur->sig_flags[sig];
    const uint64_t restorer = cur->sig_restorer[sig];
    uint64_t sp = r->rsp;
    uint64_t frame;
    uint8_t *f;
    uint8_t *mc;

    if (restorer == 0u) {
        return;
    }
    if ((flags & 0x08000000u) != 0u && cur->sigalt_sp != 0u &&
        cur->sig_in_handler == 0u) {
        sp = cur->sigalt_sp + cur->sigalt_size;   /* SA_ONSTACK：切到备用栈顶 */
    }
    if (sp < VMM_USER_BASE + LX_FRAME_BYTES ||
        sp > VMM_USER_BASE + VMM_USER_SPAN) {
        return;                                   /* 栈坏了就不送，留在 pending */
    }
    /* 与 Linux 的 get_sigframe 一致：先把原栈 16 对齐，再减 440。
     * 440 % 16 == 8，所以 handler 入口 rsp % 16 == 8，正好符合 SysV ABI；
     * 直接 (sp - 440) & ~0xF 会给出 rsp % 16 == 0，handler 里的 movaps 立刻 #GP。 */
    frame = (sp & ~0xFULL) - LX_FRAME_BYTES;
    if (frame < VMM_USER_BASE) {
        return;
    }
    f = (uint8_t *)(uintptr_t)frame;
    mc = f + LX_MC_OFF;

    put64(f + 0u, restorer);           /* pretcode：handler 的 ret 落到 __restore_rt */
    put64(f + LX_UC_OFF + 0u, 0u);     /* uc_flags */
    put64(f + LX_UC_OFF + 8u, 0u);     /* uc_link */
    put64(f + LX_UC_OFF + 16u, 0u);    /* uc_stack.ss_sp */
    *(uint32_t *)(void *)(f + LX_UC_OFF + 24u) = 2u;   /* SS_DISABLE */
    put64(f + LX_UC_OFF + 32u, 0u);    /* uc_stack.ss_size */

    put64(mc + 0u,   r->r8);
    put64(mc + 8u,   r->r9);
    put64(mc + 16u,  r->r10);
    put64(mc + 24u,  r->r11);
    put64(mc + 32u,  r->r12);
    put64(mc + 40u,  r->r13);
    put64(mc + 48u,  r->r14);
    put64(mc + 56u,  r->r15);
    put64(mc + 64u,  r->rdi);
    put64(mc + 72u,  r->rsi);
    put64(mc + 80u,  r->rbp);
    put64(mc + 88u,  r->rbx);
    put64(mc + 96u,  r->rdx);
    put64(mc + 104u, r->rax);
    put64(mc + 112u, r->rcx);
    put64(mc + 120u, r->rsp);
    put64(mc + 128u, r->rip);
    put64(mc + 136u, r->rflags);
    *(uint16_t *)(void *)(mc + 144u) = (uint16_t)(r->cs & 0xFFFFu);
    *(uint16_t *)(void *)(mc + 146u) = 0u;    /* gs */
    *(uint16_t *)(void *)(mc + 148u) = 0u;    /* fs */
    *(uint16_t *)(void *)(mc + 150u) = (uint16_t)(r->ss & 0xFFFFu);
    put64(mc + 152u, 0u);              /* err */
    put64(mc + 160u, 0u);              /* trapno */
    put64(mc + 168u, 0u);              /* oldmask */
    put64(mc + 176u, 0u);              /* cr2 */
    put64(mc + 184u, 0u);              /* fpstate */
    put64(mc + 192u, 0u);              /* __reserved1 */
    put64(mc + 200u, 0u);

    put64(f + LX_MASK_OFF, (uint64_t)cur->sig_mask);

    put64(f + LX_INFO_OFF + 0u, (uint64_t)sig);   /* si_signo */
    put64(f + LX_INFO_OFF + 8u, 0u);              /* si_errno + si_code */
    put64(f + LX_INFO_OFF + 16u, 0u);

    r->rsp = frame;
    r->rip = cur->sig_handler[sig];
    r->rax = 0u;
    if ((flags & 0x00000004u) != 0u) {  /* SA_SIGINFO */
        r->rdi = (uint64_t)sig;
        r->rsi = frame + LX_INFO_OFF;
        r->rdx = frame + LX_UC_OFF;
    } else {
        r->rdi = (uint64_t)sig;
    }
    cur->sig_in_handler = 1u;
    cur->sig_handling = sig;
    cur->sig_mask |= (1u << (sig - 1u));
}

/*
 * [N7] Linux 的信号默认动作：下面这些号没人装 handler 时必须**终止进程**。
 * 这里踩过一个很贵的坑：原来只认 KILL/INT/TERM，其余一律当"没有默认动作"丢掉，
 * 于是 glibc abort() 里 raise(SIGABRT) 顺利返回、进程还活着，abort 继续走到
 * 最后兜底的 hlt（在 CPL=3 是 #GP），崩溃现场就从"abort 带原因"变成了
 * "vector=13 at libc.so.6+0x2896e"，真相被埋了一整批。
 * 默认是忽略的（SIGCHLD/SIGURG/SIGWINCH）不在这里，落进 default 分支。
 */
static int sig_default_terminates(uint32_t sig)
{
    switch (sig) {
    case 1u:  /* SIGHUP  */
    case 2u:  /* SIGINT  */
    case 3u:  /* SIGQUIT */
    case 4u:  /* SIGILL  */
    case 5u:  /* SIGTRAP */
    case 6u:  /* SIGABRT */
    case 7u:  /* SIGBUS  */
    case 8u:  /* SIGFPE  */
    case 9u:  /* SIGKILL */
    case 10u: /* SIGUSR1 */
    case 11u: /* SIGSEGV */
    case 12u: /* SIGUSR2 */
    case 13u: /* SIGPIPE */
    case 14u: /* SIGALRM */
    case 15u: /* SIGTERM */
    case 24u: /* SIGXCPU */
    case 25u: /* SIGXFSZ */
    case 26u: /* SIGVTALRM */
    case 27u: /* SIGPROF */
    case 29u: /* SIGIO */
    case 30u: /* SIGPWR */
    case 31u: /* SIGSYS */
        return 1;
    default:
        return 0;
    }
}

/*
 * 边界检查，位置等于 Linux 的 exit_to_user_mode_loop()。M18 加的三处，顺序跟 get_signal()
 * 里一样：有用户 handler（且不是 SIGKILL）就改帧，让它去跑 handler；SIGSTOP / SIGTSTP 默认
 * 动作是停住，作业控制要用；SIGCONT 默认动作是继续，对正在跑的进程无副作用。
 * 其余走 M17：默认动作是终止的号自杀，退出码 128 + sig。
 */
void task_check_signals(struct regs *r)
{
    task_t *cur;
    uint32_t sig;
    uint32_t pending;

    if (!task_sched_active()) {
        return;                        /* 内核（Shell）自己跑的时候没有信号 */
    }
    if (r == (struct regs *)0) {
        return;
    }
    cur = task_current_slot();
    if (cur == (task_t *)0) {
        return;
    }
    if (cur->sig_in_handler != 0u) {
        return;      /* 已经在 handler 里：这一帧就是 handler 的现场，不能再覆盖 */
    }
    pending = cur->sig_pending & (uint32_t)~(1u << ZH_SIGCHLD);
    if (pending == 0u) {
        return;
    }
    /*
     * [ADD] M18 踩过的坑：只在"回用户态"的那一帧上动手。
     * 键盘 IRQ 完全可能在进程陷在内核里的时候到来，比如 SYS_SLEEP 里的 hlt 循环。这时 r 是
     * 内核里那层的中断帧（cs=0x08、rsp 是内核栈），照它去改 rip/rsp，iretq 就会拿内核的 cs
     * 去跳用户地址，结果 #GP、整机 halt，本版真踩过。
     * Linux 是等最外层 exit_to_user_mode 时才 get_signal()，这里用 (r->cs & 3) == 3 表达
     * 同一件事：pending 位留着，等 syscall 或 IRQ 一路退到用户态边界时再送。
     */
    if ((r->cs & 3u) != 3u) {
        return;
    }

    for (sig = 1u; sig < ZH_SIG_MAX; ++sig) {
        uint32_t bit = 1u << sig;                 /* pending 内部位图：bit = 信号号 */
        uint32_t mbit = 1u << (sig - 1u);         /* sig_mask 是 glibc 布局：bit n-1 */
        if ((pending & bit) == 0u) {
            continue;
        }
        if ((cur->sig_mask & mbit) != 0u) {
            continue;                  /* 被屏蔽：留着，等放开再送 */
        }

        /* [N5.4d] SIG_IGN：handler == 1 时把信号直接丢掉（Linux 的 SIG_IGN 语义） */
        if (sig != ZH_SIGKILL && cur->sig_handler[sig] == 1u) {
            cur->sig_pending &= ~bit;
            ++g_sig_delivered;
            continue;
        }

        /* [M18/N5.4d] 1) 用户装了 handler（SIGKILL 不可捕获）：改帧去跑 handler */
        if (sig != ZH_SIGKILL && cur->sig_handler[sig] != 0u) {
            uint32_t before = cur->sig_pending;
            cur->sig_pending &= ~bit;
            ++g_sig_delivered;
            if (sig == 6u) {            /* [N8] SIGABRT：先把调用栈抓下来 */
                task_abort_backtrace(r);
            }
            if (cur->sig_linux_frame != 0u && cur->sig_restorer[sig] != 0u) {
                deliver_linux_frame(cur, r, sig);
            } else {
                deliver_to_handler(cur, r, sig);
            }
            if (cur->sig_pending != before) {
                sh_print(SH_WARN, "[kernel] ");
                sh_print(SH_WARN, task_signal_name(sig));
                sh_print(SH_WARN, " -> entering the user handler "
                                  "(saved frame in the TCB)");
                sh_newline();
            }
            return;
        }

        /* [M18] 2) 作业控制：SIGSTOP / SIGTSTP 停住，SIGCONT 继续 */
        if (sig == ZH_SIGSTOP || sig == ZH_SIGTSTP) {
            cur->sig_pending &= ~bit;
            ++g_sig_delivered;
            task_stop_current(sig, r);  /* 不返回（r 是当前帧，停住/唤醒都要它） */
        }
        if (sig == ZH_SIGCONT) {
            cur->sig_pending &= ~bit;
            ++g_sig_delivered;
            continue;                   /* 它正在跑，本来就是"继续"状态 */
        }

        if (sig_default_terminates(sig) == 0) {
            cur->sig_pending &= ~bit;  /* 默认动作是忽略/停住/本版不做的号，丢掉 */
            continue;
        }

        cur->sig_pending &= ~bit;
        ++g_sig_delivered;
        if (sig == 6u) {
            /* [N6 b69] SIGABRT 默认动作终止（如 stack smashing 的 abort）也要
             * 现场：以前只有装了 handler 的分支才抓 [bt]，abort 路径全瞎。 */
            task_abort_backtrace(r);
        }
        task_terminate_by_signal(sig);   /* 不返回 */
    }
}

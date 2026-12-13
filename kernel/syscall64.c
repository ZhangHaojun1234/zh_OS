/* syscall64.c - x86_64 syscall 入口初始化与 N1.1 自检 */

#include "syscall64.h"

#include "isr.h"
#include "ring3.h"
#include "syscall.h"
#include "pit.h"
#include "task.h"
#include "tss.h"
#include "usermode.h"
#include "vmm.h"
#include "../mm/phys.h"
#include "../fs/file.h"
#include "../fs/ramfs.h"
#include "../shell/shell.h"
#include "socket.h"

/* [N13] 诊断探针开关：build.sh 默认传 -DZH_DIAG=0。
 * 打开后才会编入 writev 热路径的缓冲扫描（lx_wv_probe）、[fx] futex 流水
 * 和 [w2] fd 探针；发布版不带这些，避免在正常程序的写路径上多拷一遍内存。 */
#ifndef ZH_DIAG
#define ZH_DIAG 0
#endif

extern uint64_t syscall_user_rsp;   /* [N5.4d] syscall64_entry.asm 里定义的入口栈 */

#define USER_MSG_OFF   0x200u
#define USER_MSG_MAX   256u
#define USER_RES_OFF   0x300u
#define USER_RES_COUNT 16u
#define USER_CODE_CAP  4096u
#define USER_WINDOW_BYTES (2u * 1024u * 1024u)
#define USER_MMAP_OFF  0x100000u   /* N1.3 的匿名 mmap 暂放在窗口 1MB 处 */

/* Linux x86_64 调用号（只取 N1.3 要用的五个） */
#define LX_SYS_WRITE  1u
#define LX_SYS_READ   0u
#define LX_SYS_CLOSE  3u
#define LX_SYS_LSEEK  8u
#define LX_SYS_MMAP   9u
#define LX_SYS_MPROTECT 10u
#define LX_SYS_MUNMAP 11u
#define LX_SYS_BRK    12u
#define LX_SYS_GETPID 39u
#define LX_SYS_CLONE  56u
#define LX_SYS_EXECVE 59u
#define LX_SYS_WAIT4  61u
#define LX_SYS_EXIT   60u
#define LX_SYS_OPENAT 257u
#define LX_SYS_STATX  332u
#define LX_SYS_GETDENTS64 217u
#define LX_SYS_MEMFD_CREATE 319u
#define LX_SYS_ARCH_PRCTL 158u
#define LX_SYS_FUTEX  202u
#define LX_SYS_SET_TID_ADDRESS 218u
#define LX_SYS_CLOCK_GETTIME 228u
#define LX_SYS_FSTAT 5u
#define LX_SYS_PREAD64 17u
#define LX_SYS_WRITEV 20u
#define LX_SYS_NEWFSTATAT 262u
#define LX_SYS_READLINK 89u
#define LX_SYS_READLINKAT 267u
#define LX_SYS_PRLIMIT64 302u
#define LX_SYS_GETRANDOM 318u
#define LX_SYS_EXIT_GROUP 231u
#define LX_SYS_SET_ROBUST_LIST 273u
#define LX_SYS_RSEQ 334u

/* [N6] Chromium 启动面第二批：readv / 终端 ioctl / fcntl / 时间 / rlimit 语义。
 * 这一批全是"语义补齐"，不碰地址空间和文件系统，能独立用 user/n6sys.c 验收。 */
#define LX_SYS_IOCTL 16u
#define LX_SYS_READV 19u
#define LX_SYS_MREMAP 25u
#define LX_SYS_MSYNC 26u
#define LX_SYS_MINCORE 27u
#define LX_SYS_DUP 32u
#define LX_SYS_DUP2 33u
#define LX_SYS_FCNTL 72u
#define LX_SYS_FLOCK 73u
#define LX_SYS_TRUNCATE 76u
#define LX_SYS_FTRUNCATE 77u
#define LX_SYS_GETCWD 79u
#define LX_SYS_GETTIMEOFDAY 96u
#define LX_SYS_GETRLIMIT 97u
#define LX_SYS_GETPPID 110u
#define LX_SYS_CAPGET 125u
#define LX_SYS_CAPSET 126u
#define LX_SYS_PERSONALITY 135u
#define LX_SYS_STATFS 137u
#define LX_SYS_FSTATFS 138u
#define LX_SYS_SCHED_GETPARAM 143u
#define LX_SYS_SCHED_SETSCHEDULER 144u
#define LX_SYS_SCHED_GETSCHEDULER 145u
#define LX_SYS_SETRLIMIT 160u
#define LX_SYS_TIME 201u
#define LX_SYS_FALLOCATE 285u
#define LX_SYS_MEMBARRIER 324u
#define LX_SYS_RT_SIGACTION 13u
#define LX_SYS_RT_SIGPROCMASK 14u
#define LX_SYS_RT_SIGRETURN 15u
#define LX_SYS_KILL 62u
#define LX_SYS_SIGALTSTACK 131u
/* [N5.5] Chromium/glibc 启动早期会碰的一批小调用 */
#define LX_SYS_PRCTL 157u
#define LX_SYS_SYSINFO 99u
#define LX_SYS_SCHED_GETAFFINITY 204u
#define LX_SYS_SCHED_SETAFFINITY 203u
#define LX_SYS_CLOCK_GETRES 229u
#define LX_SYS_NANOSLEEP 35u
#define LX_SYS_CLOCK_NANOSLEEP 230u
#define LX_SYS_FACCESSAT 269u
#define LX_SYS_DUP3 292u
#define LX_SYS_PPOLL 271u
#define LX_SYS_FACCESSAT2 439u
#define LX_SYS_PIPE2 293u
#define LX_SYS_GETTID 186u
#define LX_SYS_SETPRIORITY 141u   /* [N6] chrome 启动时给自己调优先级，接受即可 */
/* [N5.4a] BSD socket 调用号（Linux x86_64） */
#define LX_SYS_SOCKET     41u
#define LX_SYS_CONNECT    42u
#define LX_SYS_ACCEPT     43u
#define LX_SYS_SENDTO     44u
#define LX_SYS_RECVFROM   45u
#define LX_SYS_SENDMSG    46u
#define LX_SYS_RECVMSG    47u
#define LX_SYS_SHUTDOWN   48u
#define LX_SYS_BIND       49u
#define LX_SYS_LISTEN     50u
#define LX_SYS_GETSOCKNAME 51u
#define LX_SYS_GETPEERNAME 52u
#define LX_SYS_SOCKETPAIR 53u
#define LX_SYS_SETSOCKOPT 54u
#define LX_SYS_GETSOCKOPT 55u
#define LX_SYS_TGKILL 234u
#define LX_SYS_CLONE3 435u
#define LX_SYS_SCHED_YIELD 24u
#define LX_SYS_MADVISE 28u
#define LX_SYS_POLL   7u
#define LX_SYS_SELECT 23u
#define LX_SYS_UNAME  63u
#define LX_SYS_GETUID 102u
#define LX_SYS_GETEUID 107u
#define LX_SYS_GETGID 104u
#define LX_SYS_GETEGID 108u
/* [N5.4c] epoll / eventfd：Chromium 的事件循环只认 epoll_wait，
 * 它的跨线程唤醒（base::WaitableEvent）走 eventfd，两个必须一起有。 */
#define LX_SYS_EPOLL_WAIT 232u
#define LX_SYS_EPOLL_CTL  233u
#define LX_SYS_EPOLL_PWAIT 281u
#define LX_SYS_EPOLL_CREATE1 291u
#define LX_SYS_EVENTFD2   290u
#define LX_SYS_TIMERFD_CREATE 283u
#define LX_SYS_TIMERFD_SETTIME 286u
#define LX_SYS_TIMERFD_GETTIME 287u

extern uint64_t syscall64_kstack;

static uint8_t *g_win;

/* [N4.2b2b2 调试] 记录最近 8 次 file mmap，崩溃后由 cmd_elf 打出来。 */
typedef struct {
    uint64_t addr;
    uint64_t len;
    uint64_t prot;
    uint64_t flags;
    uint64_t fd;
    uint64_t off;
    uint64_t ret;
    uint64_t htop;
} lx_mmap_log_t;
static lx_mmap_log_t g_mmap_log[40];
static uint32_t g_mmap_log_pos;
static uint32_t g_pos;
static int g_linux_abi;

/* [N4.2b2b2] 动态链接调试环形缓冲。 */
#define LX_TRACE_MAX 64u
typedef struct {
    uint64_t nr;
    uint64_t rip;
    uint64_t a;
    uint64_t b;
    uint64_t c;
    uint64_t ret;
} lx_trace_ent_t;
static lx_trace_ent_t g_lx_trace[LX_TRACE_MAX];
static uint32_t g_lx_trace_pos;
static uint32_t g_lx_trace_count;
static int g_lx_trace_on;
/* [N6] 逐条打印 mmap/open 的开关。它和 trace 分开：trace 只往环形缓冲里记
 * 号，几乎零成本；逐条打印要写 VGA，加载 44 个库（每个库 3 个 mmap）时
 * 会把启动拖慢一个数量级，而且刷屏把有用信息顶走。 */
static int g_lx_verbose;
static uint32_t g_fm_lines;
static uint32_t g_mm_lines;  /* [N6 b67] 文件 mmap 取证行计数 */   /* [N6] [fm] 只打前 40 条，防止刷屏 */
/* [N7] 已加载模块表：崩溃时 rip 落在哪个 .so、文件内偏移多少。
 * 之前靠事后 grep `[fm]` 日志反查，结果 `[fm]` 只打前 40 条、chrome 有 176 条
 * 映射，直接查成空的，把"库代码"误判成"堆里执行"，白走两批。 */
#define LX_MOD_MAX 512u
static char g_mod_name[LX_MOD_MAX][28];
static uint64_t g_mod_va[LX_MOD_MAX];
static uint64_t g_mod_len[LX_MOD_MAX];
static uint64_t g_mod_off[LX_MOD_MAX];
/* [N6] 每个 PT_LOAD 的 (p_vaddr - p_offset)。chrome 的段这两者差 0x1000，
 * 只报文件偏移会和 objdump 的地址对不上（拿 objdump 反汇编时会看错一条指令）。 */
static uint64_t g_mod_delta[LX_MOD_MAX];
static uint32_t g_mod_count;
static uint32_t g_mod_drop;  /* [N6 b66] 被丢掉的登记次数（表满/名字为空） */

static void lx_mod_record(const char *name, uint64_t va, uint64_t len, uint64_t off,
                          uint64_t delta)
{
    uint32_t n;
    uint32_t i;

    if (name == (const char *)0 || g_mod_count >= LX_MOD_MAX) {
        ++g_mod_drop;
        return;
    }
    n = g_mod_count;
    for (i = 0u; i < 27u && name[i] != 0; ++i) {
        g_mod_name[n][i] = name[i];
    }
    g_mod_name[n][i] = 0;
    g_mod_va[n] = va;
    g_mod_len[n] = len;
    g_mod_off[n] = off;
    g_mod_delta[n] = delta;
    ++g_mod_count;
}

/* [N7] 给 ELF 装载器用：把它铺好的每个 PT_LOAD 段登记进来。
 * 以前 chrome 自己走 execve，段是 elf_load_at 铺的，不经过 mmap 文件分支，
 * 所以模块表里没有它，崩溃行只能显示 `mod=?`。 */
void lx_mod_add(const char *name, uint64_t va, uint64_t len, uint64_t off, uint64_t delta)
{
    lx_mod_record(name, va, len, off, delta);
}

/* [N6 b65] 模块表现在是 512 项、全局共享，塞满就会静默丢登记
 * （现场表现就是崩在 ld.so 里却显示 mod=?）。这条给诊断打印用。 */
uint32_t lx_mod_count_get(void)
{
    return g_mod_count;
}

uint32_t lx_mod_drop_get(void)
{
    return g_mod_drop;
}

/* 给崩溃诊断用：va 落在哪个模块里，返回 1 并填名字/链接地址偏移。 */
int lx_mod_lookup(uint64_t va, const char **name, uint64_t *off){
    uint32_t i;

    for (i = 0u; i < g_mod_count; ++i) {
        if (va >= g_mod_va[i] && va < g_mod_va[i] + g_mod_len[i]) {
            if (name != (const char **)0) {
                *name = g_mod_name[i];
            }
            if (off != (uint64_t *)0) {
                /* off 存的是文件偏移，加 delta 换回链接时的 vaddr：
                 * 这样 `objdump -d --start-address=0x...` 能直接对上。 */
                *off = g_mod_delta[i] + g_mod_off[i] + (va - g_mod_va[i]);
            }
            return 1;
        }
    }
    return 0;
}
static uint32_t g_lx_fail_lines;  /* [N6] 失败 syscall 只打前 40 条 */
static uint32_t g_open_fail_lines;  /* [N6] /chrome/ 打开失败，只打前 24 条 */
static int g_fstat_lines;      /* [N6] fstat 取证行的上限计数器 */
static uint32_t g_ovl_log;   /* [N6 b69x] 预拷贝撞已存在页的取证，限量 8 条 */
/* [N6] mmap 预拷贝的 64KB 中转缓冲（16 页一批，一次 ATA 读填满） */
static uint8_t g_mmap_pre[16u * 4096u];

void syscall64_set_verbose(int on)
{
    g_lx_verbose = (on != 0) ? 1 : 0;
}

int syscall64_verbose_on(void)
{
    return g_lx_verbose;
}

void syscall64_set_trace(int on)
{
    g_lx_trace_on = on;
    if (on != 0) {
        g_lx_trace_pos = 0u;
        g_lx_trace_count = 0u;
    } else {
        /* [N6] 关掉 trace 时把环形缓冲也清空：否则看门狗还会把上一次的
         * 陈旧记录打 20 行出来，把 VGA 上真正的 FATAL 信息顶出屏幕。 */
        g_lx_trace_pos = 0u;
        g_lx_trace_count = 0u;
    }
}

void syscall64_trace_dump(void)
{
    uint32_t start;
    uint32_t n;
    uint32_t i;
    sh_println(SH_PLAIN, "  [lx trace] nr/rip/a/b/c (low 32 bits):");
    n = (g_lx_trace_count > 64u) ? 64u : g_lx_trace_count;
    start = (g_lx_trace_pos + LX_TRACE_MAX - n) % LX_TRACE_MAX;
    for (i = 0u; i < n; ++i) {
        const lx_trace_ent_t *e = &g_lx_trace[(start + i) % LX_TRACE_MAX];
        sh_print(SH_PLAIN, "   ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->nr);
        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->rip);
        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->a);
        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->b);
        sh_print(SH_PLAIN, "  ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->c);
        sh_print(SH_PLAIN, " -> ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->ret);
        sh_newline();
    }
}


static void out8(uint8_t b)
{
    if (g_pos < USER_CODE_CAP) {
        g_win[g_pos++] = b;
    }
}

static void out32(uint32_t v)
{
    out8((uint8_t)(v & 0xFFu));
    out8((uint8_t)((v >> 8) & 0xFFu));
    out8((uint8_t)((v >> 16) & 0xFFu));
    out8((uint8_t)((v >> 24) & 0xFFu));
}

static void emit_mov_eax(uint32_t nr)
{
    out8(0xB8u);
    out32(nr);
}

/* mov edi, imm32 -> BF id（零扩展，适合用户地址） */
static void emit_mov_edi(uint32_t v)
{
    out8(0xBFu);
    out32(v);
}

/* mov rdi, imm32 -> 48 C7 C7 id（符号扩展，适合 AT_FDCWD=-100） */
static void emit_mov_rdi_signed(uint32_t v)
{
    out8(0x48u);
    out8(0xC7u);
    out8(0xC7u);
    out32(v);
}

static void emit_mov_esi(uint32_t v)
{
    out8(0xBEu);
    out32(v);
}

static void emit_mov_edx(uint32_t v)
{
    out8(0xBAu);
    out32(v);
}

/* mov r10d, imm32 -> 41 BA id（Linux 的第四个参数） */
static void emit_mov_r10d(uint32_t v)
{
    out8(0x41u);
    out8(0xBAu);
    out32(v);
}

/* mov r8d, imm32 -> 41 B8 id */
static void emit_mov_r8d(uint32_t v)
{
    out8(0x41u);
    out8(0xB8u);
    out32(v);
}

/* mov r8d, eax -> 41 89 C0 */
static void emit_mov_r8d_eax(void)
{
    out8(0x41u);
    out8(0x89u);
    out8(0xC0u);
}

/* mov r9d, imm32 -> 41 B9 id */
static void emit_mov_r9d(uint32_t v)
{
    out8(0x41u);
    out8(0xB9u);
    out32(v);
}

static void emit_xor_edi(void)
{
    out8(0x31u);
    out8(0xFFu);
}

static void emit_xor_edx(void)
{
    out8(0x31u);
    out8(0xD2u);
}

static void emit_xor_esi(void)
{
    out8(0x31u);
    out8(0xF6u);
}

static void emit_test_eax(void)
{
    out8(0x85u);
    out8(0xC0u);
}

/* 0F 84 rel32：目标地址在 patch 时填。返回 disp 在代码区里的偏移。 */
static uint32_t emit_jz32_placeholder(void)
{
    uint32_t disp_pos = g_pos + 2u;
    out8(0x0Fu);
    out8(0x84u);
    out32(0u);
    return disp_pos;
}

/* E9 rel32 */
static uint32_t emit_jmp32_placeholder(void)
{
    uint32_t disp_pos = g_pos + 1u;
    out8(0xE9u);
    out32(0u);
    return disp_pos;
}

static void patch_rel32(uint32_t disp_pos, uint32_t target)
{
    uint32_t rel = target - (disp_pos + 4u);
    uint32_t i;
    for (i = 0u; i < 4u; ++i) {
        g_win[disp_pos + i] = (uint8_t)((rel >> (8u * i)) & 0xFFu);
    }
}

/* mov ecx, [eax+disp8] -> 8B 48 dd */
static void emit_load_ecx_at_eax_disp(uint8_t disp)
{
    out8(0x8Bu);
    out8(0x48u);
    out8(disp);
}

/* mov edx, [eax] -> 8B 10 */
static void emit_load_edx_at_eax(void)
{
    out8(0x8Bu);
    out8(0x10u);
}

/* mov eax, dword ptr fs:[0] -> 64 8B 04 25 00 00 00 00（TLS 自检） */
static void emit_load_eax_fs0(void)
{
    out8(0x64u);
    out8(0x8Bu);
    out8(0x04u);
    out8(0x25u);
    out32(0u);
}

/* mov dword [rax], imm32 -> C7 00 id */
static void emit_store_at_eax(uint32_t v)
{
    out8(0xC7u);
    out8(0x00u);
    out32(v);
}

/* mov ecx, [rax] -> 8B 08；mov [edi+disp8], ecx -> 89 4F dd */
static void emit_load_ecx_at_eax(void)
{
    out8(0x8Bu);
    out8(0x08u);
}

/* mov eax, [edi+disp8] -> 8B 47 dd */
static void emit_load_eax_at_edi(uint8_t disp)
{
    out8(0x8Bu);
    out8(0x47u);
    out8(disp);
}

/* mov edi, eax -> 89 C7 */
static void emit_mov_edi_eax(void)
{
    out8(0x89u);
    out8(0xC7u);
}

/* add eax, imm32 -> 05 id */
static void emit_add_eax(uint32_t v)
{
    out8(0x05u);
    out32(v);
}

static void emit_store_ecx(uint8_t disp)
{
    out8(0x89u);
    out8(0x4Fu);
    out8(disp);
}

static void emit_syscall(void)
{
    out8(0x0Fu);
    out8(0x05u);
}

static void emit_store_eax(uint8_t disp)
{
    out8(0x89u);
    out8(0x47u);
    out8(disp);
}

static void build_program(uint32_t msg_addr, uint32_t msg_len, uint32_t res_addr)
{
    g_pos = 0u;

    /* write(msg, len) */
    emit_mov_eax(ZH_SYS_WRITE);
    emit_mov_edi(msg_addr);
    emit_mov_esi(msg_len);
    emit_syscall();

    /* res[0] = write 返回值 */
    emit_mov_edi(res_addr);
    emit_store_eax(0u);

    /* ticks() */
    emit_mov_eax(ZH_SYS_TICKS);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(4u);

    /* cpl()：必须返回 3，证明 syscall 真从 ring3 进来 */
    emit_mov_eax(ZH_SYS_CPL);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(8u);

    /* exit(0) */
    emit_mov_eax(ZH_SYS_EXIT);
    out8(0x31u);   /* xor edi, edi */
    out8(0xFFu);
    emit_syscall();
}

void syscall64_init(void)
{
    uint32_t lo;
    uint32_t hi;
    uint64_t efer;
    uint64_t star;
    uint64_t fmask = 0x44700u;  /* IF | DF | TF | AC | NT */

    /* EFER.SCE = 1：允许 syscall/sysret */
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000080u));
    efer = ((uint64_t)hi << 32) | (uint64_t)lo;
    efer |= 1ull;
    /* [N7] EFER.NXE(bit 11)：打开 PTE 的 NX 位。开着它以后，匿名堆页标 NX，
     * 坏跳转就当场 #PF（cr2 = 目标地址、栈上就是调用者），而不是跑进数据里
     * 连跑几百条指令才撞 #GP —— 前几批就是因为这个把崩点认错了好几次。 */
    efer |= (1ull << 11);
    __asm__ volatile("wrmsr" : : "c"(0xC0000080u), "a"((uint32_t)(efer & 0xFFFFFFFFu)),
                     "d"((uint32_t)(efer >> 32)));

    /* STAR：kernel CS = 0x08, user CS = 0x1B */
    star = ((uint64_t)0x08u << 32) | ((uint64_t)0x1Bu << 48);
    __asm__ volatile("wrmsr" : : "c"(0xC0000081u), "a"((uint32_t)(star & 0xFFFFFFFFu)),
                     "d"((uint32_t)(star >> 32)));

    /* LSTAR = syscall64_entry */
    __asm__ volatile("wrmsr" : : "c"(0xC0000082u),
                     "a"((uint32_t)((uint64_t)(uintptr_t)syscall64_entry & 0xFFFFFFFFu)),
                     "d"((uint32_t)((uint64_t)(uintptr_t)syscall64_entry >> 32)));

    /* FMASK：syscall 进入时自动清 IF/DF/TF/AC/NT */
    __asm__ volatile("wrmsr" : : "c"(0xC0000084u), "a"((uint32_t)(fmask & 0xFFFFFFFFu)),
                     "d"((uint32_t)(fmask >> 32)));

    syscall64_kstack = tss_kernel_stack_top();
}

void syscall64_set_kstack(uint64_t top)
{
    syscall64_kstack = top;
}

/* [N3] Linux mmap：匿名映射只登记按需页；文件映射在调用时把内容拷进
 * 新分配的物理页并直接建 PTE。两条都落第二个 2MB 堆窗口。 */
/* [N4.2b2b2] ELF 的 .bss 在文件里没有内容，但文件后面还可能跟着别的段；
 * 整文件 mmap 会把那些字节带进 BSS。按 PT_LOAD 的 p_memsz > p_filesz
 * 把 BSS 尾巴清零，否则 libc 的 _IO_stdfile_1_lock 会读到调试字符串。 */
static void zero_elf_bss(ramfs_node_t *node, uint64_t va, uint64_t off, uint64_t len)
{
    uint8_t eh[64];
    uint8_t ph[64];
    uint64_t got = 0u;
    uint64_t phoff;
    uint16_t phentsize;
    uint16_t phnum;
    uint32_t i;

    if (off != 0u || len < 64u) {
        return;
    }
    if (ramfs_node_read_at(node, 0u, eh, 64u, &got) != 0 || got < 64u) {
        return;
    }
    if (eh[0] != 0x7Fu || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' ||
        eh[4] != 2u) {
        return;
    }
    phoff = *(uint64_t *)(uintptr_t)(eh + 0x20);
    phentsize = *(uint16_t *)(uintptr_t)(eh + 0x36);
    phnum = *(uint16_t *)(uintptr_t)(eh + 0x38);
    if (phentsize < 56u || phnum == 0u) {
        return;
    }
    for (i = 0u; i < phnum; ++i) {
        uint64_t vaddr;
        uint64_t filesz;
        uint64_t memsz;
        uint64_t bss_start;
        uint64_t bss_end;
        uint64_t j;

        if (ramfs_node_read_at(node, phoff + (uint64_t)i * phentsize,
                               ph, 56u, &got) != 0 || got < 56u) {
            return;
        }
        if (*(uint32_t *)(uintptr_t)(ph + 0) != 1u) {  /* PT_LOAD */
            continue;
        }
        vaddr = *(uint64_t *)(uintptr_t)(ph + 16);
        filesz = *(uint64_t *)(uintptr_t)(ph + 32);
        memsz = *(uint64_t *)(uintptr_t)(ph + 40);
        if (memsz <= filesz) {
            continue;
        }
        bss_start = va + vaddr + filesz;
        bss_end = va + vaddr + memsz;
        if (bss_start < va) {
            bss_start = va;
        }
        if (bss_end > va + len) {
            bss_end = va + len;
        }
        for (j = bss_start; j < bss_end; ++j) {
            *((uint8_t *)(uintptr_t)j) = 0u;
        }
    }
}

/* [N6] 给 vmm 的文件页回调：读 node 的一段进物理帧，返回实际读到的字节数。
 * vmm 不认识 ramfs，靠这个回调把两层接起来。 */
static int lx_fs_read_page(void *node, uint64_t off, uint8_t *buf, uint64_t len)
{
    uint64_t got = 0u;

    if (node == (void *)0) {
        return -1;
    }
    if (ramfs_node_read_at((ramfs_node_t *)node, off, buf, len, &got) != RAMFS_OK) {
        return -1;
    }
    return (int)got;
}

/* [N7] V8 的 cage 是 64 位进程启动时一次性 mmap 的一大片保留区（x64 上按 4GB 量级）。
 * 它拿不到，V8 后面就会在"半初始化"的堆上跑，表现是毫不相干的地方空指针解引用。
 * 这里只盯 >=1GB 的匿名请求：打 want/got 两列就够判断"到底给没给"。
 * lx_wd_hex 实现在文件后半段，所以先声明。 */
static void lx_wd_hex(uint64_t v);
static uint32_t g_cage_lines;

static uint64_t linux_mmap(uint64_t addr, uint64_t len, uint64_t prot,
                           uint64_t flags, uint64_t fd, uint64_t off)
{
    uint64_t base;
    uint64_t va;
    uint64_t i;
    uint64_t pages;
    vmm_space_t *sp;
    (void)addr;

    if (g_lx_verbose != 0) {
        sh_print(SH_PLAIN, "  [lx mmap] addr=");
        sh_print_u32(SH_PLAIN, (uint32_t)addr);
        sh_print(SH_PLAIN, " len=");
        sh_print_u32(SH_PLAIN, (uint32_t)len);
        sh_print(SH_PLAIN, " prot=");
        sh_print_u32(SH_PLAIN, (uint32_t)prot);
        sh_print(SH_PLAIN, " flags=");
        sh_print_u32(SH_PLAIN, (uint32_t)flags);
        sh_print(SH_PLAIN, " fd=");
        sh_print_u32(SH_PLAIN, (uint32_t)fd);
        sh_print(SH_PLAIN, " off=");
        sh_print_u32(SH_PLAIN, (uint32_t)off);
        sh_newline();
    }

    if (len == 0u || len > VMM_HIGH_SPAN) {
        return (uint64_t)-1;
    }

    /* [ADD] N5.5b：所有 mmap（含匿名）都记一条，方便看 pthread 的栈请求。 */
    {
        lx_mmap_log_t *ml = &g_mmap_log[g_mmap_log_pos % 40u];
        ++g_mmap_log_pos;
        ml->addr = addr; ml->len = len; ml->prot = prot; ml->flags = flags;
        ml->fd = fd; ml->off = off; ml->ret = 0u; ml->htop = 0u;
    }

    sp = vmm_current_space_ptr();
    if (sp == (vmm_space_t *)0) {
        if ((flags & 0x20u) == 0u && (int64_t)fd >= 0) {
            return (uint64_t)-1;       /* 老路径没有按文件建页的能力 */
        }
        /* 老路径：没有独立地址空间，窗口 1MB 处整块可写。 */
        base = task_user_window_current();
        if (base == 0u) {
            base = (uint64_t)(uintptr_t)g_win;
        }
        if (base == 0u || len > VMM_USER_SPAN - USER_MMAP_OFF) {
            return (uint64_t)-1;
        }
        va = base + USER_MMAP_OFF;
        for (i = 0u; i < len; ++i) {
            ((uint8_t *)(uintptr_t)(va + i))[0] = 0u;
        }
        return va;
    }

    /*
     * [N5.5 修] 匿名判定放宽：Linux 只认 MAP_ANONYMOUS(0x20)，但 glibc 的
     * pthread 栈会带 MAP_STACK/MAP_GROWSDOWN 之类的位，且 fd 必为 -1。
     * fd == -1 时一律按匿名处理，否则这种请求会被当文件映射直接 EINVAL。
     */
    if ((flags & 0x20u) != 0u || (int64_t)fd < 0) {       /* MAP_ANONYMOUS 或 fd=-1 */
        uint64_t want = 0u;
        uint32_t hprot = (uint32_t)(prot & 0x7u);   /* READ/WRITE/EXEC */
        if ((prot & 0x2u) != 0u) {     /* PROT_WRITE */
            want |= VMM_WANT_WRITE;
        }
        if ((flags & 0x10u) != 0u && addr != 0u) {
            if (addr >= VMM_HIGH_BASE) {
                /* [N5.2d] 高区 MAP_FIXED：Chrome/V8 在 1TB 保留区里切子段。 */
                return vmm_high_map_fixed(sp, addr, len, hprot);
            }
            if ((addr & (VMM_PAGE_SIZE - 1u)) != 0u ||
                addr < VMM_USER_BASE ||
                addr + len > VMM_USER_BASE + VMM_USER_TOTAL_SPAN) {
                return (uint64_t)-1;
            }
            if (vmm_space_want(sp, addr, len, want) != 0) {
                return (uint64_t)-1;
            }
            return addr;
        }
        /* [N6 b69] 匿名 mmap 一律走 2TB 高区。低 1GB 堆区是 brk（glibc malloc /
         * ld.so dl-minimal sbrk）的独占地盘：b65-b68 追查的"随机踩内存"总根源
         * 就是这里曾把 mmap bump 和 brk 混在同一个游标上——mmap 发出的地址可能
         * 已被 ld.so MAP_FIXED 拼好的库段占着（预拷贝换 PTE 直接毁页），反过来
         * brk 增长 [heap_top,new) 也会盖进已发出的 mmap 段（malloc 写坏
         * link_map/l_libname，find_needed 返回 NULL 就是这么来的）。
         * 高区 bump 游标（high_top）与 brk 的 heap_top 完全隔离，分带后互不相干。 */
        va = vmm_high_alloc(sp, len, hprot);
        if (len >= (1ull << 30) && g_cage_lines < 8u) {
            ++g_cage_lines;
            sh_print(SH_PLAIN, "  [cage] prot=");
            sh_print_u32(SH_PLAIN, (uint32_t)prot);
            sh_print(SH_PLAIN, " want=0x");
            lx_wd_hex(len);
            sh_print(SH_PLAIN, " got=0x");
            lx_wd_hex(va);
            sh_newline();
        }
        return (va == 0u) ? (uint64_t)-1 : va;
    }

    /* 文件映射：fd 必须有效，长度按页切，每页从文件 off+i*4K 拷内容。 */
    {
        zfile_t *tab = task_current_fds();
        ramfs_node_t *node;
        uint64_t size;
        uint64_t got;
        uint64_t copy;
        uint64_t pa;
        int writable = 1;   /* ld.so 会对文件映射做重定位写入；本版先全部可写 */

        if (tab == (zfile_t *)0 || fd >= ZH_MAX_FDS || tab[fd].used == 0u ||
            tab[fd].node == (void *)0) {
            return (uint64_t)-1;
        }
        node = (ramfs_node_t *)tab[fd].node;
        if (node->type != RAMFS_FILE) {
            return (uint64_t)-1;
        }
        size = node->size;
        if (g_lx_verbose != 0) {
            sh_print(SH_PLAIN, "  [lx mmap file] size=");
            sh_print_u32(SH_PLAIN, (uint32_t)size);
            sh_print(SH_PLAIN, " heap_top=");
            sh_print_u32(SH_PLAIN, (uint32_t)sp->heap_top);
        }
        if ((flags & 0x10u) != 0u && addr != 0u) {
            /* MAP_FIXED：ld.so 用这个把同一张 .so 的各个段拼在同一个基址上。
             * 以前忽略 addr 会把段拆散，重定位后跳进数据段，表现为 GP。 */
            if (addr >= VMM_HIGH_BASE) {
                if (vmm_high_map_fixed(sp, addr, len, 0x3u) == 0u) {
                    return (uint64_t)-1;
                }
                va = addr;
            } else {
                if ((addr & (VMM_PAGE_SIZE - 1u)) != 0u ||
                    addr < VMM_USER_BASE ||
                    addr + len > VMM_USER_BASE + VMM_USER_TOTAL_SPAN) {
                    return (uint64_t)-1;
                }
                va = addr;
            }
        } else {
            /* [N6 b69] 文件 mmap 同样统一上高区（与匿名分支同一理由：低堆是
             * brk 的独占地盘，混 bump 游标会互相踩页）。内容仍走下面的逐页
             * 预拷贝（vmm_map_4k 高区分支支持），writable=1 语义不变：
             * ld.so 要对映射做重定位写入。 */
            va = vmm_high_alloc(sp, len, 0x3u);
        }
        if (g_lx_verbose != 0) {
            sh_print(SH_PLAIN, " va=");
            sh_print_u32(SH_PLAIN, (uint32_t)va);
            sh_newline();
        }
        if (va == 0u) {
            sh_print(SH_PLAIN, "  [mmap fail] va0 name=");
            sh_print(SH_PLAIN, node->name);
            sh_print(SH_PLAIN, " len=");
            sh_print_u32(SH_PLAIN, (uint32_t)len);
            sh_print(SH_PLAIN, " heap_top=");
            sh_print_u32(SH_PLAIN, (uint32_t)sp->heap_top);
            sh_newline();
            return (uint64_t)-1;
        }
        /* [N6] 每个文件映射打一行（chrome 只加载几十个 .so，日志可接受）。
         * 崩溃时只有 RIP 落在 0x60xxxxxx 这种堆区地址，没这条就不知道
         * 到底跑进了哪个库。只打前 40 条，避免刷屏把 VGA 顶掉。 */
        lx_mod_record(node->name, va, len, off, 0u);
        if (g_fm_lines < 200u) {
            ++g_fm_lines;
            sh_print(SH_PLAIN, "  [fm] ");
            sh_print(SH_PLAIN, node->name);
            sh_print(SH_PLAIN, " va=");
            sh_print_u32(SH_PLAIN, (uint32_t)va);
            sh_print(SH_PLAIN, " len=");
            sh_print_u32(SH_PLAIN, (uint32_t)len);
            sh_newline();
        }
        /* [N6] 大文件映射取证：chrome 会 mmap 上百 MB 的文件，预拷贝是逐页读盘，
         * 打一行就能看出卡在哪一次、还剩多少物理帧。 */
        if (len >= (4u << 20)) {
            sh_print(SH_PLAIN, "  [big mmap] ");
            sh_print(SH_PLAIN, node->name);
            sh_print(SH_PLAIN, " len=0x");
            sh_print_u32(SH_PLAIN, (uint32_t)len);
            sh_print(SH_PLAIN, " off=0x");
            sh_print_u32(SH_PLAIN, (uint32_t)off);
            sh_print(SH_PLAIN, " file=0x");
            sh_print_u32(SH_PLAIN, (uint32_t)size);
            sh_print(SH_PLAIN, " freeframes=");
            sh_print_u32(SH_PLAIN, (uint32_t)phys_free_frame_count());
            sh_newline();
        }
        /* [N6] 这里曾经试过"大文件走按需"，但 ld.so 拿 MAP_FIXED 把同一个 .so
         * 的多个段拼在它自己算出来的基址上，和按需登记的 file VMA 一重叠，
         * 缺页就从错误的文件偏移取页——.gnu.hash 被读坏之后 ld.so 会在
         * _dl_lookup_symbol_x 里死循环（实测 RIP 反复停在 0x7f00bdxx）。
         * 现在 ata_insw 已经是 rep insw（一页一次 VMExit），预拷贝 16MB 也就
         * 一两秒，正确性优先，全走下面的逐页预拷贝。 */
        /* [N6] 这里保持逐页预拷贝。为什么不用按需：
         * ld.so 用 MAP_FIXED 把同一个 .so 的多个段拼到它自己算出来的基址上，
         * 那些地址与 elf_load_at 预装的主程序段/库段是重叠的。按需映射一旦
         * 清掉已有页（或反过来保留旧页），第一次访问读到的就是别的段的文件
         * 偏移，进程直接跑飞（实测 cr2=0 或 cr2=0x40040358）。文件页按需留给
         * ELF 装载路径（elf.c 的 elf_load_at），那条路没有 MAP_FIXED 复用。 */
        /* [N6] 超过 8MB 的文件映射只登记 VMA，不预拷贝。
         * chrome 会 mmap 上百 MB 的镜像段：逐页预拷贝等于把整份文件从 PIO 盘上
         * 读一遍，一次 mmap 就卡几十秒，而这段时间在 syscall 里 IF=0，PIT 不响，
         * 看门狗一行都打不出来——整机看起来就是死机。
         * 已经存在的 PTE 不动（elf_load_at 预装的主程序段都还在），所以不会重演
         * N6.1 那次"按需把已映射页按错的文件偏移重填"的事故：只有真正缺页的
         * 地址才会走到 vmm_file_fault。 */
#if ZH_DIAG
        /* [N6 b67] 每个文件 mmap 记一行：ld.so 给 .so 的段是逐个 MAP_FIXED 拼的，
         * 同一个库会出现好几次。要看清楚 libmount 到底被映射到哪、off 是多少，
         * 才能判断版本表（DT_VERNEED）读到 0 是映射错位还是别的。 */
        if (g_mm_lines < 160u) {
            ++g_mm_lines;
            sh_print(SH_PLAIN, "  [mm] ");
            sh_print(SH_PLAIN, node->name);
            sh_print(SH_PLAIN, " va=0x");
            sh_print_u32(SH_PLAIN, (uint32_t)va);
            sh_print(SH_PLAIN, " off=0x");
            sh_print_u32(SH_PLAIN, (uint32_t)off);
            sh_print(SH_PLAIN, " len=0x");
            sh_print_u32(SH_PLAIN, (uint32_t)len);
            sh_newline();
        }
#endif
        if (len > (64u << 20)) {
            if (vmm_file_map(sp, va, len, (void *)node, off, writable) == 0) {
                return va;
            }
            /* VMA 表满（24 条）：退回老路，慢但正确 */
        }
        {
            /* [N6] 60KB 一批预拷贝：一次 ramfs 读（底层一次 ATA 多扇区命令）盖 16 页，
             * 比逐页读快一个数量级。ld.so 装 44 个库全靠这段，之前逐页读要 100 秒。 */
            uint64_t pages2 = (len + VMM_PAGE_SIZE - 1u) / VMM_PAGE_SIZE;
            uint64_t kfl_pre;
            /* [N6 b73] 整段预拷贝关中断：g_mmap_pre 是全局暂存，被时钟换出后
             * 别的任务会用同一块暂存，自己的页就混进别人的内容。 */
            __asm__ volatile("pushfq; pop %0; cli" : "=r"(kfl_pre));
            uint64_t k2 = 0u;
            while (k2 < pages2) {
                uint64_t chunk_pages = pages2 - k2;
                uint64_t chunk_bytes;
                uint64_t got2 = 0u;
                uint64_t j2;
                uint64_t pa2;

                if (chunk_pages > 16u) {
                    chunk_pages = 16u;
                }
                chunk_bytes = chunk_pages * VMM_PAGE_SIZE;
                for (j2 = 0u; j2 < chunk_bytes; ++j2) {
                    g_mmap_pre[j2] = 0u;
                }
                if (off + k2 * VMM_PAGE_SIZE < size) {
                    uint64_t n2 = size - (off + k2 * VMM_PAGE_SIZE);
                    if (n2 > chunk_bytes) {
                        n2 = chunk_bytes;
                    }
                    (void)ramfs_node_read_at(node, off + k2 * VMM_PAGE_SIZE,
                                             g_mmap_pre, n2, &got2);
                }
                for (j2 = 0u; j2 < chunk_pages; ++j2) {
                    uint64_t z2;
                    /* [N6 b71b] 不再跳过已存在页：MAP_FIXED 就要覆盖。
                     * 之前"先到先得"把 libdl/libpthread 的段映射跳过了，
                     * 整文件视图的旧内容被当成段内容，.dynamic 解析出全 0
                     * （l_info[DT_STRTAB]=0 → _dl_fixup 在 0x17e6d 崩）。
                     * 换页现场由 vmm_map_4k 的 [repl] 打印取证。 */
                    pa2 = (uint64_t)(uintptr_t)phys_alloc_frame();
                    if (pa2 == 0u) {
                        sh_print(SH_PLAIN, "  [mmap fail] noframe name=");
                        sh_print(SH_PLAIN, node->name);
                        sh_print(SH_PLAIN, " len=");
                        sh_print_u32(SH_PLAIN, (uint32_t)len);
                        sh_newline();
                        return (uint64_t)-1;
                    }
                    for (z2 = 0u; z2 < VMM_PAGE_SIZE; ++z2) {
                        ((uint8_t *)(uintptr_t)pa2)[z2] =
                            g_mmap_pre[j2 * VMM_PAGE_SIZE + z2];
                    }
                    if (vmm_map_4k(sp, va + (k2 + j2) * VMM_PAGE_SIZE, pa2,
                                   writable) != 0) {
                        sh_print(SH_PLAIN, "  [mmap fail] pte name=");
                        sh_print(SH_PLAIN, node->name);
                        sh_print(SH_PLAIN, " va=");
                        sh_print_u32(SH_PLAIN, (uint32_t)(va + (k2 + j2) * VMM_PAGE_SIZE));
                        sh_print(SH_PLAIN, " pf=");
                        sh_print_u32(SH_PLAIN, (uint32_t)phys_free_frame_count());
                        sh_newline();
                        return (uint64_t)-1;
                    }
                }
                k2 += chunk_pages;
            }
            __asm__ volatile("push %0; popfq" : : "r"(kfl_pre));
            zero_elf_bss(node, va, off, len);
        }
        if (g_mmap_log_pos != 0u) {
            g_mmap_log[(g_mmap_log_pos - 1u) % 40u].ret = va;
        }
        return va;
    }
}

static uint64_t linux_munmap(uint64_t va, uint64_t len)
{
    vmm_space_t *sp = vmm_current_space_ptr();
    /* [N6 b71] 巨长 munmap 取证：真有调用方传 0xFF800040 这种 len 就地正法。 */
    if (len > (uint64_t)0x10000000u) {
        static uint32_t g_mun_huge;
        if (g_mun_huge < 4u) {
            ++g_mun_huge;
            sh_print(SH_PLAIN, "  [lx munmap huge] va=0x");
            lx_wd_hex(va);
            sh_print(SH_PLAIN, " len=0x");
            lx_wd_hex(len);
            sh_newline();
        }
    }
    if (g_lx_verbose != 0) {
        sh_print(SH_PLAIN, "  [lx munmap] va=");
        sh_print_u32(SH_PLAIN, (uint32_t)va);
        sh_print(SH_PLAIN, " len=");
        sh_print_u32(SH_PLAIN, (uint32_t)len);
        sh_newline();
    }
    if (sp == (vmm_space_t *)0) {
        return 0u;
    }
    return (vmm_unmap_range(sp, va, len) == 0) ? 0u : (uint64_t)-1;
}

/* [N3] Linux 文件号：openat/lseek/getdents64/statx 都落在现有 ramfs + fd 表上。 */
#define LX_AT_FDCWD   ((uint64_t)-100)
/* C 的 int 参数在 x86-64 上只写 edi，零扩展成 0x00000000FFFFFF9C；
 * 不能拿 64 位 -100 直接比，否则 AT_FDCWD 永远被当成非法 dirfd。 */
#define LX_AT_FDCWD32 0xFFFFFF9Cu
#define LX_O_CREAT    0x40u
#define LX_O_TRUNC    0x200u
#define LX_O_DIRECTORY 0x10000u

static int lx_str_eq(const char *a, const char *b)
{
    uint32_t i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return 0;
        }
        ++i;
    }
    return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

/* [N3] /proc/self/maps：先给一个够 glibc/Chromium 探针解析的最小合成文件。
 * 真实值等进程页表统计接进来后再动态生成；这里至少格式与权限位是对的。 */
static uint64_t linux_proc_maps_fd(zfile_t *tab)
{
    static const char maps[] =
        "0040000000-0040001000 r-xp 00000000 00:00 0 [code]\n"
        "00401ff000-0040200000 rw-p 00000000 00:00 0 [stack]\n"
        "0040200000-0040201000 rw-p 00000000 00:00 0 [heap]\n";
    int fd;
    ramfs_node_t *node;

    fd = file_create_anon(tab, ZH_MAX_FDS);
    if (fd < 0) {
        return (uint64_t)-1;
    }
    node = (ramfs_node_t *)tab[fd].node;
    if (ramfs_node_append(node, (const uint8_t *)maps, sizeof(maps) - 1u)
        != RAMFS_OK) {
        (void)file_close(tab, ZH_MAX_FDS, fd);
        return (uint64_t)-1;
    }
    tab[fd].off = 0u;
    return (uint64_t)fd;
}

/* [N6] 前缀判断：/dev/shm/ 下面每个名字都是一个匿名共享文件。 */
static int lx_has_prefix(const char *s, const char *p)
{
    while (*p != '\0') {
        if (*s != *p) {
            return 0;
        }
        ++s;
        ++p;
    }
    return 1;
}

/* [N6] /dev/shm 的按名字缓存：同一个 "/dev/shm/xxx" 反复 open 必须落在同一个
 * ramfs 节点上。Chromium 建共享内存的流程是“O_CREAT|O_RDWR 建一个文件，再用
 * O_RDONLY 打开同一个路径，比较两个 fd 的 st_ino”。我们以前每次 open 都新建
 * 匿名节点，inode 自然对不上，Chrome 直接报
 * "Writable and read-only inodes don't match; bailing" 然后 CHECK 崩溃。 */
#define LX_MAX_SHM 48
typedef struct {
    int used;
    char name[80];
    ramfs_node_t *node;
} lx_shm_t;

static lx_shm_t g_shms[LX_MAX_SHM];

static int lx_str_eq(const char *a, const char *b);

static ramfs_node_t *lx_shm_node(const char *path)
{
    int i;
    int free_i = -1;
    ramfs_node_t *node;

    for (i = 0; i < LX_MAX_SHM; ++i) {
        if (g_shms[i].used != 0) {
            if (lx_str_eq(g_shms[i].name, path)) {
                return g_shms[i].node;
            }
        } else if (free_i < 0) {
            free_i = i;
        }
    }
    if (free_i < 0) {
        return (ramfs_node_t *)0;
    }
    node = ramfs_create_anon_file();
    if (node == (ramfs_node_t *)0) {
        return (ramfs_node_t *)0;
    }
    g_shms[free_i].used = 1;
    g_shms[free_i].node = node;
    {
        uint32_t k = 0u;
        while (path[k] != '\0' && k + 1u < sizeof(g_shms[free_i].name)) {
            g_shms[free_i].name[k] = path[k];
            ++k;
        }
        g_shms[free_i].name[k] = '\0';
    }
    return node;
}

/* unlink("/dev/shm/xxx")：只把名字从表里摘掉，节点本体跟着还开着的 fd 活
 * （Linux 上 shm_unlink 就是这个语义）。其它路径一律返回 -1。 */
static uint64_t linux_unlink_path(uint64_t path_ptr)
{
    char path[128];
    int i;

    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-1;
    }
    if (lx_has_prefix(path, "/dev/shm/")) {
        for (i = 0; i < LX_MAX_SHM; ++i) {
            if (g_shms[i].used != 0 && lx_str_eq(g_shms[i].name, path)) {
                g_shms[i].used = 0;
                g_shms[i].node = (ramfs_node_t *)0;
                g_shms[i].name[0] = '\0';
                return 0u;
            }
        }
        return 0u;                 /* 本来就不存在：unlink 语义上也算成功 */
    }
    return (uint64_t)-1;
}

static void lx_sp_retain_fd(zfile_t *tab, int fd);   /* 定义在后面，先声明 */

/* [N6] "/proc/self/fd/<n>" 的语义就是 dup(fd)：它不是一个真文件路径，而是
 * 内核替你复制一份 fd。Chromium 的 PlatformSharedMemoryRegion::ConvertToReadOnly
 * 就是靠这条路把可写句柄换成只读句柄（随后再比较两个 inode）。以前这里按普通
 * 路径处理，必然 open 失败，Chrome 直接 NOTREACHED（崩在 base/memory/
 * platform_shared_memory_region_posix.cc 的那串代码里）。 */
static int lx_procfd_dup(uint64_t path_ptr, uint64_t flags)
{    char path[128];
    uint32_t i;
    uint32_t v = 0u;
    int fd;
    zfile_t *tab = task_current_fds();

    if (tab == (zfile_t *)0) {
        return -1;
    }
    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return -1;
    }
    if (lx_has_prefix(path, "/proc/self/fd/")) {
        i = 12u;                        /* 跳过 "/proc/self/fd/" */
    } else if (lx_has_prefix(path, "self/fd/")) {
        i = 8u;
    } else {
        return -1;
    }
    if (path[i] < '0' || path[i] > '9') {
        return -1;
    }
    while (path[i] >= '0' && path[i] <= '9') {
        v = v * 10u + (uint32_t)(path[i] - '0');
        ++i;
    }
    if (path[i] != '\0' || v >= (uint32_t)ZH_MAX_FDS || tab[v].used == 0u) {
        return -1;
    }
    fd = file_dup_fd(tab, ZH_MAX_FDS, (int)v);
    if (fd < 0) {
        return -1;
    }
    lx_sp_retain_fd(tab, fd);
    (void)flags;
    return fd;
}

static uint64_t linux_openat(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                             uint64_t mode)
{
    char path[128];
    zfile_t *tab = task_current_fds();
    int fd;
    (void)mode;

    if (tab == (zfile_t *)0) {
        return (uint64_t)-9;      /* [N6 b72] EBADF，别再报 EPERM */
    }
    if ((uint32_t)dirfd != LX_AT_FDCWD32 && dirfd != 0u) {
        void *dn = (void *)0;
        /* [N6] 只额外认一个相对目录：/proc/ 的 fd（chrome 的
         * openat(proc_fd, "self/fd/", O_DIRECTORY) 就是这条路）。 */
        if (dirfd >= (uint64_t)ZH_MAX_FDS ||
            file_fd_kind(tab, ZH_MAX_FDS, (int)dirfd, &dn) != ZH_FD_DEV ||
            (uint32_t)(uintptr_t)dn != ZH_DEV_PROCDIR) {
            /* [N6 b72] 语义缺失按 ENOENT：-1 是 EPERM，glibc 把它当权限拒绝，
             * 报 "Operation not permitted" 且不走任何回退。 */
            return (uint64_t)-2;
        }
    }
    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-14;     /* [N6 b72] EFAULT */
    }
    if (g_lx_verbose != 0) {
        sh_print(SH_PLAIN, "  [lx open] ");
        sh_println(SH_PLAIN, path);
    }
    {
        int dupfd = lx_procfd_dup(path_ptr, flags);
        if (dupfd >= 0) {
            return (uint64_t)(uint32_t)dupfd;
        }
    }
    if (lx_str_eq(path, "/proc/self/maps")) {
        return linux_proc_maps_fd(tab);
    }
    /* [N6] 合成 /proc 目录：Chromium 的 ProcUtil::HasOpenDirectory() 在 zygote
     * 子进程里 open("/proc/") 再 openat(fd, "self/fd/") 然后 readdir。以前这里
     * 一律失败，PCHECK 直接把它打死：Check failed: . : Operation not permitted (1)。 */
    if (lx_str_eq(path, "/proc") || lx_str_eq(path, "/proc/")) {
        int df = file_alloc_dev(tab, ZH_MAX_FDS, ZH_DEV_PROCDIR);
        return (df < 0) ? (uint64_t)-24 : (uint64_t)(uint32_t)df;
    }
    if (lx_str_eq(path, "/proc/self/fd") || lx_str_eq(path, "/proc/self/fd/") ||
        lx_str_eq(path, "self/fd/") || lx_str_eq(path, "self/fd")) {
        int df = file_alloc_dev(tab, ZH_MAX_FDS, ZH_DEV_PROCFD);
        return (df < 0) ? (uint64_t)-24 : (uint64_t)(uint32_t)df;
    }
    /* [N6] /proc/self/task：Chromium 的 ThreadHelpers::IsSingleThreaded() 打开它
     * 再 getdents64，期望目录里只有自己一个 tid。以前没有这个路径，
     * open 失败 → PCHECK "Operation not permitted (1)" 把 zygote 打死。 */
    if (lx_str_eq(path, "/proc/self/task") || lx_str_eq(path, "/proc/self/task/") ||
        lx_str_eq(path, "self/task") || lx_str_eq(path, "self/task/")) {
        int df = file_alloc_dev(tab, ZH_MAX_FDS, ZH_DEV_PROCTASK);
        return (df < 0) ? (uint64_t)-24 : (uint64_t)(uint32_t)df;
    }

    /* [N6] 伪设备：Chromium 启动第一件事就是打开 /dev/null，再把共享内存放 /dev/shm。
     * 这些不是 ramfs 节点，按设备号占一个 fd，读写语义在 READ/WRITE 里分流。 */
    if (lx_str_eq(path, "/dev/null")) {
        int df = file_alloc_dev(tab, ZH_MAX_FDS, ZH_DEV_NULL);
        return (df < 0) ? (uint64_t)-24 : (uint64_t)(uint32_t)df;
    }
    if (lx_str_eq(path, "/dev/zero")) {
        int df = file_alloc_dev(tab, ZH_MAX_FDS, ZH_DEV_ZERO);
        return (df < 0) ? (uint64_t)-24 : (uint64_t)(uint32_t)df;
    }
    if (lx_str_eq(path, "/dev/urandom") || lx_str_eq(path, "/dev/random")) {
        int df = file_alloc_dev(tab, ZH_MAX_FDS, ZH_DEV_URANDOM);
        return (df < 0) ? (uint64_t)-24 : (uint64_t)(uint32_t)df;
    }
    if (lx_has_prefix(path, "/dev/shm/")) {
        ramfs_node_t *shm = lx_shm_node(path);
        if (shm == (ramfs_node_t *)0) {
            return (uint64_t)-24;
        }
        {
            int sfd = file_bind_node(tab, ZH_MAX_FDS, (void *)shm);
            if (sfd >= 0) {
                tab[sfd].flags = (uint32_t)(flags & 3u);
            }
            return (uint64_t)(int64_t)sfd;
        }
    }
    if ((flags & LX_O_DIRECTORY) != 0u) {
        return (uint64_t)file_open_dir(tab, ZH_MAX_FDS, path);
    }
    fd = file_open(tab, ZH_MAX_FDS, path);
    if (fd >= 0) {
        if ((flags & LX_O_TRUNC) != 0u) {
            (void)file_close(tab, ZH_MAX_FDS, fd);
            fd = file_creat(tab, ZH_MAX_FDS, path);
            if (fd >= 0) {
                tab[fd].flags = (uint32_t)(flags & 3u);
            }
            return (uint64_t)fd;
        }
        tab[fd].flags = (uint32_t)(flags & 3u);
        return (uint64_t)fd;
    }
    if ((flags & LX_O_CREAT) != 0u) {
        fd = file_creat(tab, ZH_MAX_FDS, path);
        if (fd >= 0) {
            tab[fd].flags = (uint32_t)(flags & 3u);
        }
        return (uint64_t)fd;
    }
    /* [N6] ld.so 的 "cannot open shared object file" 只是警告，不一定会打到串口；
     * 但少了某个 .so 之后 _dl_check_map_versions 会直接 assert（needed != NULL）。
     * 只把 /chrome/ 下的失败打出来，限 24 条。 */
    if (lx_has_prefix(path, "/chrome/") && g_open_fail_lines < 24u) {
        uint32_t used = 0u;
        uint32_t k;

        ++g_open_fail_lines;
        /* [N6 b68] 原来用 err()，只上 VGA、串口里看不见，等于白打。
         * 现在连 flags 和 fd 表占用一起走串口：如果是 fd 用光了，
         * file_open 也是返回 -1，ld.so 只会说 “Operation not permitted”。 */
        sh_print(SH_PLAIN, "  [open failed] pid=");
        sh_print_u32(SH_PLAIN, task_current_pid());
        sh_print(SH_PLAIN, " flags=0x");
        sh_print_u32(SH_PLAIN, (uint32_t)flags);
        sh_print(SH_PLAIN, " usedfds=");
        if (tab != (zfile_t *)0) {
            for (k = 0u; k < (uint32_t)ZH_MAX_FDS; ++k) {
                if (tab[k].used != 0u) {
                    ++used;
                }
            }
        }
        sh_print_u32(SH_PLAIN, used);
        sh_print(SH_PLAIN, " path=");
        sh_println(SH_PLAIN, path);
    }
    /* [N6 b72] 缺文件必须是 ENOENT(-2)。以前回 -1(=EPERM)，
     * ld.so 的 "cannot open shared object file" 后面跟的就是
     * "Operation not permitted"，查库缺失时全被带偏。 */
    return (uint64_t)-2;
}

/* [N8] 当前系统调用对应的寄存器现场（真定义在文件后半段，这里先做暂定定义，
 * 好让 linux_write() 里的 abort 栈回溯能拿到用户 rsp）。 */
static struct regs *g_lx_regs;

static uint64_t linux_write(uint64_t fd, uint64_t buf_ptr, uint64_t len)
{
    zfile_t *tab = task_current_fds();
    uint8_t buf[4096];
    uint64_t want = len;

    if (want == 0u) {
        return 0u;
    }
    if (want > sizeof(buf)) {
        want = sizeof(buf);
    }
    if (tab == (zfile_t *)0 || syscall_copy_from_user(buf_ptr, buf, want) != 0) {
        return (uint64_t)-1;
    }
    /* [N7] fd 1 / fd 2 直接接到串口。
     * Chrome 用 --enable-logging=stderr 把日志全写 fd 2，而这里以前只会
     * file_append 到 ramfs 里的文件，等于全部扔掉 —— 所以十几批里一条
     * [FATAL:...] 都没看见，只能从栈上捡 "bad_arra" 这种碎片反推。
     * 限 256KB，防止刷屏把 VGA/串口顶掉。 */
    if (fd == 1u || fd == 2u) {
        static uint32_t g_con_bytes;
#if ZH_DIAG
        static uint32_t g_con_probe;
#endif
        char chunk[65];
        uint32_t off = 0u;

#if ZH_DIAG
        /* [N9] 探针：确认这条路径到底有没有被 fd 2 命中、每次写多长。
         * b45 里 abort 文本打到了串口但钩子没响，最可能的解释是
         * 它被拆成很小的几次 write（20 字节的关键字跨不了块）。 */
        if (g_con_probe < 4u) {
            ++g_con_probe;
            sh_print(SH_PLAIN, "[w2] fd=");
            sh_print_u32(SH_PLAIN, (uint32_t)fd);
            sh_print(SH_PLAIN, " len=");
            sh_print_u32(SH_PLAIN, (uint32_t)want);
            sh_print(SH_PLAIN, "\n");
        }
#endif

        if (g_con_bytes >= (256u << 10)) {
            return want;
        }
        while (off < (uint32_t)want) {
            uint32_t n = 0u;
            while (off < (uint32_t)want && n < 64u) {
                chunk[n] = (char)buf[off];
                ++n;
                ++off;
            }
            chunk[n] = 0;
            sh_print(SH_PLAIN, chunk);
            g_con_bytes += n;
            if (g_con_bytes >= (256u << 10)) {
                break;
            }
        }
        /* [N8] 抓到 Chrome 自己报的 abort 原因那一刻，用户栈还没被 unwind，
         * 返回地址链是完好的。沿 rsp 扫 96 个 qword，把落在已登记模块里的
         * 值反查成 "模块+偏移"，就能直接定位是谁调用了那个负长度的 new[]。
         * 只做一次，避免刷屏。 */
        {
            static uint32_t g_bt_done;
            static const char key[] = "bad_array_new_length";
            uint32_t hit = 0u;
            uint32_t i;

            if (g_bt_done == 0u && (uint32_t)want >= 20u) {
                for (i = 0u; i + 20u <= (uint32_t)want; ++i) {
                    uint32_t j = 0u;
                    while (j < 20u && buf[i + j] == (uint8_t)key[j]) {
                        ++j;
                    }
                    if (j == 20u) {
                        hit = 1u;
                        break;
                    }
                }
            }
            if (hit != 0u) {
                struct regs *rg = g_lx_regs;
                g_bt_done = 1u;
                sh_print(SH_PLAIN, "[bt] user rsp=");
                lx_wd_hex((rg != (struct regs *)0) ? rg->rsp : 0u);
                sh_print(SH_PLAIN, "\n");
                if (rg != (struct regs *)0) {
                    uint32_t k;
                    for (k = 0u; k < 96u; ++k) {
                        uint64_t va = rg->rsp + (uint64_t)k * 8u;
                        uint8_t qb[8];
                        uint64_t q = 0u;
                        const char *nm = (const char *)0;
                        uint64_t mo = 0u;

                        if (syscall_copy_from_user(va, qb, 8u) != 0) {
                            break;
                        }
                        {
                            uint32_t bi;
                            for (bi = 0u; bi < 8u; ++bi) {
                                q |= ((uint64_t)qb[bi]) << (8u * bi);
                            }
                        }
                        if (lx_mod_lookup(q, &nm, &mo) == 0) {
                            continue;
                        }
                        sh_print(SH_PLAIN, "[bt] [");
                        sh_print_u32(SH_PLAIN, k);
                        sh_print(SH_PLAIN, "] ");
                        sh_print(SH_PLAIN, nm);
                        sh_print(SH_PLAIN, "+");
                        lx_wd_hex(mo);
                        sh_print(SH_PLAIN, "\n");
                    }
                }
            }
        }
        return want;
    }
    return (uint64_t)file_append(tab, ZH_MAX_FDS, (int)fd, buf, want);
}

static uint64_t linux_lseek(uint64_t fd, uint64_t off, uint64_t whence)
{
    zfile_t *tab = task_current_fds();
    int64_t base;
    int64_t pos;

    if (tab == (zfile_t *)0 || fd >= ZH_MAX_FDS || tab[fd].used == 0u ||
        tab[fd].node == (void *)0) {
        return (uint64_t)-1;
    }
    if (whence == 0u) {
        base = 0;
    } else if (whence == 1u) {
        base = (int64_t)tab[fd].off;
    } else if (whence == 2u) {
        base = (int64_t)file_size(tab, ZH_MAX_FDS, (int)fd);
    } else {
        return (uint64_t)-1;
    }
    pos = base + (int64_t)off;
    if (pos < 0) {
        return (uint64_t)-1;
    }
    tab[fd].off = (uint64_t)pos;
    return (uint64_t)pos;
}

static uint64_t linux_clock_gettime(uint64_t clock_id, uint64_t tp_ptr)
{
    int64_t ts[2];
    uint64_t ticks = pit_get_ticks();

    /* CLOCK_REALTIME=0, MONOTONIC=1, PROCESS_CPUTIME=2, THREAD_CPUTIME=3,
     * MONOTONIC_RAW=4, REALTIME_COARSE=5, MONOTONIC_COARSE=6, BOOTTIME=7,
     * REALTIME_ALARM=8, BOOTTIME_ALARM=9。Chromium 会取 BOOTTIME(7)，
     * 之前只放到 4，返回 -1 会被上层当成"时钟坏了"。统一用 PIT 100Hz 的
     * uptime 代替，宁可精度差也不能失败。 */
    if (clock_id > 9u || tp_ptr == 0u) {
        return (uint64_t)-1;
    }
    ts[0] = (int64_t)(ticks / 100u);
    ts[1] = (int64_t)((ticks % 100u) * 10000000u);
    if (syscall_copy_to_user(tp_ptr, (const uint8_t *)ts, sizeof(ts)) != 0) {
        return (uint64_t)-1;
    }
    return 0u;
}

struct lx_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t pad0;
    uint64_t st_rdev;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
    uint64_t st_atime;
    uint64_t st_atime_nsec;
    uint64_t st_mtime;
    uint64_t st_mtime_nsec;
    uint64_t st_ctime;
    uint64_t st_ctime_nsec;
    uint64_t reserved[3];
};

/* [N4.2b2b2] pread64：按显式 offset 读，不能动 fd 的 read 偏移。
 * ld.so 用它先读 ELF 头，再决定 mmap 哪些段。 */
static uint8_t g_pread_buf[4096];

void syscall64_mmap_log_reset(void)
{
    g_mmap_log_pos = 0u;
}

void syscall64_mmap_dump(void)
{
    uint32_t i;
    uint32_t n = (g_mmap_log_pos > 40u) ? 40u : g_mmap_log_pos;
    sh_println(SH_PLAIN, "  [mmap log] addr/len/prot/flags/fd/off -> ret (htop)");
    for (i = 0u; i < n; ++i) {
        const lx_mmap_log_t *e = &g_mmap_log[i];
        sh_print(SH_PLAIN, "   ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->addr);
        sh_print(SH_PLAIN, " ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->len);
        sh_print(SH_PLAIN, " ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->prot);
        sh_print(SH_PLAIN, " ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->flags);
        sh_print(SH_PLAIN, " ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->fd);
        sh_print(SH_PLAIN, " ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->off);
        sh_print(SH_PLAIN, " -> ");
        sh_print_u32(SH_PLAIN, (uint32_t)e->ret);
        sh_print(SH_PLAIN, " (");
        sh_print_u32(SH_PLAIN, (uint32_t)e->htop);
        sh_print(SH_PLAIN, ")");
        sh_newline();
    }
}

static uint64_t linux_pread64(uint64_t fd_arg, uint64_t buf_ptr, uint64_t len,
                              uint64_t off)
{
    zfile_t *tab = task_current_fds();
    uint64_t got;
    uint64_t want = len;
    uint64_t i;

    if (tab == (zfile_t *)0 || buf_ptr == 0u) {
        return (uint64_t)-1;
    }
    if (want > 4096u) {
        want = 4096u;
    }
    got = (uint64_t)file_read_at(tab, ZH_MAX_FDS, (int)fd_arg, g_pread_buf, want, off);
    if ((int64_t)got < 0) {
        return (uint64_t)-1;
    }
    for (i = 0u; i < got; ++i) {
        if (!syscall_user_ptr_ok(buf_ptr + i, 1u)) {
            return (uint64_t)-1;
        }
        *((char *)(uintptr_t)(buf_ptr + i)) = (char)g_pread_buf[i];
    }
    return got;
}

/* [N4.2b2b2] ld.so 会先 newfstatat 检查 libc/ld.so 路径，再 openat+mmap。
 * 这一版按 Linux x86_64 的 struct stat 偏移填最小字段。 */
static uint64_t linux_fstat_fd(uint64_t fd, uint64_t st_ptr);

/* [N6 b72] /proc/self/task 的合成 stat：st_nlink=3（"."、".."、当前线程）。
 * thread_helpers.cc 的 PCHECK(fstatat) 和 CHECK_LE(3UL, st_nlink) 都压在它上面。 */
static uint64_t lx_taskdir_stat(uint64_t st_ptr)
{
    struct lx_stat st;
    uint64_t i;

    if (st_ptr == 0u) {
        return (uint64_t)-14;
    }
    for (i = 0u; i < sizeof(st); ++i) {
        ((uint8_t *)(void *)&st)[i] = 0u;
    }
    st.st_dev = 1u;
    st.st_ino = 0x70726f6374736b00ull;   /* "proctsk" 标记 */
    st.st_nlink = 3u;
    st.st_mode = 0040755u;
    st.st_blksize = 4096u;
    if (syscall_copy_to_user(st_ptr, (const uint8_t *)(const void *)&st,
                             sizeof(st)) != 0) {
        return (uint64_t)-14;
    }
    return 0u;
}

static uint64_t linux_newfstatat(uint64_t dirfd, uint64_t path_ptr,
                                 uint64_t st_ptr, uint64_t flags)
{
    char path[128];
    ramfs_node_t *node;
    struct lx_stat st;
    uint64_t i;
    if (st_ptr == 0u) {
        return (uint64_t)-14;
    }
    /* glibc 2.35 的 ld.so 用 newfstatat(fd, "", &st, AT_EMPTY_PATH) 取库文件属性，
     * 这里必须按 fd 填，否则它拿到的 errno 是 EPERM（表现为
     * "cannot stat shared object: Operation not permitted"）。 */
    if (path_ptr == 0u && (flags & 0x1000u) == 0u) {
        return (uint64_t)-14;
    }
    path[0] = 0;
    if (path_ptr != 0u) {
        if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
            return (uint64_t)-14;
        }
    }
    if (g_lx_verbose != 0) {
        sh_print(SH_PLAIN, "  [lx stat] ");
        sh_println(SH_PLAIN, path);
    }
    /* [N6 b72] /proc/self/task 合成 stat。Chromium 的
     * sandbox/linux/services/thread_helpers.cc:41
     *   PCHECK(0 == fstatat(proc_fd, "self/task/", &task_stat, 0));
     * 紧跟着 CHECK_LE(3UL, task_stat.st_nlink)，最后要求 st_nlink==3（单线程）。
     * 以前"目录 fd + 相对路径"直接回 -1（=EPERM），PCHECK 当场把 zygote 打死。
     * 这里给 st_nlink=3："."、".."、当前线程。 */
    if (lx_str_eq(path, "self/task") || lx_str_eq(path, "self/task/") ||
        lx_str_eq(path, "/proc/self/task") || lx_str_eq(path, "/proc/self/task/")) {
        return lx_taskdir_stat(st_ptr);
    }
    if ((uint32_t)dirfd != LX_AT_FDCWD32) {
        if ((flags & 0x1000u) != 0u) {
            return linux_fstat_fd((uint64_t)(uint32_t)dirfd, st_ptr);
        }
        /* [N6 b72] 目录 fd + 其他相对路径：按 ENOENT 报，绝不能回 -1（EPERM）。
         * glibc/ld.so 看到 EPERM 会放弃一切回退路径，只会说
         * "Operation not permitted"，现场完全没法归因。 */
        return (uint64_t)-2;
    }
    node = ramfs_lookup(path);
    if (node == (ramfs_node_t *)0) {
        return (uint64_t)-2;
    }
    for (i = 0u; i < sizeof(st); ++i) {
        ((uint8_t *)(void *)&st)[i] = 0u;
    }
    st.st_dev = 1u;
    st.st_ino = (uint64_t)(uintptr_t)node;
    st.st_nlink = (node->type == RAMFS_DIR) ? 2u : 1u;
    st.st_mode = (node->type == RAMFS_FILE) ? 0100644u : 0040755u;
    st.st_size = (node->type == RAMFS_FILE) ? node->size : 0u;
    st.st_blksize = 4096u;
    st.st_blocks = (st.st_size + 511u) / 512u;
    if (syscall_copy_to_user(st_ptr, (const uint8_t *)(const void *)&st,
                             sizeof(st)) != 0) {
        return (uint64_t)-1;
    }
    return 0u;
}

/* [cloud] stat(4)/lstat(6)/fstat(5)：旧版 glibc 的 ld.so 用 stat 而不是 statx，
 * 不补这三个，动态程序会在 "cannot stat shared object" 处直接退出（errno EPERM）。 */
static void lx_stat_fill(struct lx_stat *st, ramfs_node_t *node)
{
    uint64_t i;

    for (i = 0u; i < sizeof(*st); ++i) {
        ((uint8_t *)(void *)st)[i] = 0u;
    }
    st->st_dev = 1u;
    st->st_ino = (uint64_t)(uintptr_t)node;
    st->st_nlink = (node->type == RAMFS_DIR) ? 2u : 1u;
    st->st_mode = (node->type == RAMFS_FILE) ? 0100644u : 0040755u;
    st->st_size = (node->type == RAMFS_FILE) ? node->size : 0u;
    st->st_blksize = 4096u;
    st->st_blocks = (st->st_size + 511u) / 512u;
}

static uint64_t linux_stat_path(uint64_t path_ptr, uint64_t st_ptr)
{
    char path[128];
    ramfs_node_t *node;
    struct lx_stat st;

    if (path_ptr == 0u || st_ptr == 0u) {
        return (uint64_t)-14;
    }
    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-14;
    }
    node = ramfs_lookup(path);
    if (node == (ramfs_node_t *)0) {
        return (uint64_t)-2;
    }
    lx_stat_fill(&st, node);
    if (syscall_copy_to_user(st_ptr, (const uint8_t *)(const void *)&st,
                             sizeof(st)) != 0) {
        return (uint64_t)-14;
    }
    return 0u;
}

static uint64_t linux_fstat_fd(uint64_t fd, uint64_t st_ptr)
{
    zfile_t *tab = task_current_fds();
    void *node = (void *)0;
    struct lx_stat st;
    uint32_t kind = file_fd_kind(tab, ZH_MAX_FDS, (int)fd, &node);
    uint64_t i;

    if (kind == ZH_FD_FREE) {
        return (uint64_t)-9;
    }
    if (st_ptr == 0u) {
        return (uint64_t)-14;
    }
    if (kind == ZH_FD_DEV) {
        /* [N6 b72] 伪设备 fd：以前掉进 else 分支把 ZH_DEV_* 小整数当
         * ramfs_node_t* 解引用，内核自己 #PF。/proc 族给目录形态，
         * task 目录 nlink=3（thread_helpers 的 CHECK_LE(3UL, nlink)）。 */
        uint32_t dev = (uint32_t)(uintptr_t)node;
        for (i = 0u; i < sizeof(st); ++i) {
            ((uint8_t *)(void *)&st)[i] = 0u;
        }
        st.st_dev = 1u;
        st.st_ino = 0x70726f6300000000ull | (uint64_t)dev;
        if (dev == ZH_DEV_PROCDIR || dev == ZH_DEV_PROCFD || dev == ZH_DEV_PROCTASK) {
            st.st_mode = 0040755u;
            st.st_nlink = (dev == ZH_DEV_PROCTASK) ? 3u : 2u;
        } else {
            st.st_mode = 0100666u;
            st.st_nlink = 1u;
        }
        st.st_blksize = 4096u;
        if (syscall_copy_to_user(st_ptr, (const uint8_t *)(const void *)&st,
                                 sizeof(st)) != 0) {
            return (uint64_t)-14;
        }
        return 0u;
    }
    if (kind == ZH_FD_SOCKET || kind == ZH_FD_UNIX || kind == ZH_FD_SP) {
        for (i = 0u; i < sizeof(st); ++i) {
            ((uint8_t *)(void *)&st)[i] = 0u;
        }
        st.st_dev = 1u;
        st.st_ino = (uint64_t)(uintptr_t)node;
        st.st_mode = 0140777u;
        st.st_nlink = 1u;
        st.st_blksize = 4096u;
    } else {
        lx_stat_fill(&st, (ramfs_node_t *)node);
        /* [N6] ld.so 报 "file too short" 时看这一行：我们报给它的 st_size 对不对 */
        if (g_lx_verbose != 0 && g_fstat_lines < 30) {
            ++g_fstat_lines;
            sh_print(SH_PLAIN, "  [lx fstat] fd=");
            sh_print_u32(SH_PLAIN, (uint32_t)fd);
            sh_print(SH_PLAIN, " name=");
            sh_print(SH_PLAIN, (node != (void *)0)
                                   ? ((ramfs_node_t *)node)->name : "?");
            sh_print(SH_PLAIN, " size=");
            sh_print_u32(SH_PLAIN, (uint32_t)st.st_size);
            sh_newline();
        }
    }
    if (syscall_copy_to_user(st_ptr, (const uint8_t *)(const void *)&st,
                             sizeof(st)) != 0) {
        return (uint64_t)-14;
    }
    return 0u;
}

static uint64_t linux_statx(uint64_t dirfd, uint64_t path_ptr, uint64_t flags,
                            uint64_t mask, uint64_t buf_ptr)
{
    char path[128];
    ramfs_node_t *node;
    uint8_t st[256];
    uint64_t i;
    uint64_t size;
    uint32_t mode;
    int rc;
    (void)flags;
    (void)mask;

    if ((uint32_t)dirfd != LX_AT_FDCWD32 || buf_ptr == 0u) {
        return (uint64_t)-1;
    }
    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-1;
    }
    node = ramfs_lookup(path);
    if (node == (ramfs_node_t *)0) {
        return (uint64_t)-1;
    }
    size = (node->type == RAMFS_FILE) ? node->size : 0u;
    mode = (node->type == RAMFS_FILE) ? 0100644u : 0040755u;   /* 八进制字面量 */
    for (i = 0u; i < sizeof(st); ++i) {
        st[i] = 0u;
    }
    /* 按 Linux struct statx 的字段偏移直接填；这是 ABI，不能用内核结构体想当然。 */
    *(uint32_t *)(uintptr_t)(st + 0u) = 0x7FFu;       /* stx_mask */
    *(uint32_t *)(uintptr_t)(st + 4u) = 4096u;        /* stx_blksize */
    *(uint32_t *)(uintptr_t)(st + 16u) = 1u;          /* stx_nlink */
    *(uint32_t *)(uintptr_t)(st + 20u) = 0u;          /* stx_uid */
    *(uint32_t *)(uintptr_t)(st + 24u) = 0u;          /* stx_gid */
    *(uint16_t *)(uintptr_t)(st + 28u) = (uint16_t)mode;
    *(uint64_t *)(uintptr_t)(st + 32u) = (uint64_t)(uintptr_t)node;
    *(uint64_t *)(uintptr_t)(st + 40u) = size;
    *(uint64_t *)(uintptr_t)(st + 48u) = (size + 511u) / 512u;
    *(uint64_t *)(uintptr_t)(st + 56u) = 0u;
    if (syscall_copy_to_user(buf_ptr, st, sizeof(st)) != 0) {
        return (uint64_t)-1;
    }
    rc = 0;
    return (uint64_t)rc;
}

struct lx_dirent64 {
    uint64_t ino;
    int64_t off;
    uint16_t reclen;
    uint8_t type;
    char name[64];
} __attribute__((packed));

static uint64_t linux_getdents64(uint64_t fd, uint64_t buf_ptr, uint64_t count)
{    zfile_t *tab = task_current_fds();
    ramfs_node_t *dir;
    ramfs_node_t *child;
    uint64_t index;
    uint64_t written = 0u;
    struct lx_dirent64 ent;
    uint32_t reclen;
    uint32_t name_len;
    uint64_t i;

    if (tab == (zfile_t *)0 || fd >= ZH_MAX_FDS || tab[fd].used == 0u ||
        tab[fd].node == (void *)0 || count == 0u) {
        return (uint64_t)-1;
    }
    if (tab[fd].kind == ZH_FD_DEV) {
        /* [N6] 合成 /proc 目录：只回 "." 和 ".."（/proc 再加 "self"）。
         * HasOpenDirectory 会跳过这两个，于是"没有打开的目录 fd"成立、
         * CountOpenFds 得到 0，Chromium 的 PCHECK 就不会再炸。 */
        uint32_t dev = (uint32_t)(uintptr_t)tab[fd].node;
        uint64_t start = tab[fd].off;
        uint64_t produced = 0u;

        if (dev == ZH_DEV_PROCDIR || dev == ZH_DEV_PROCFD || dev == ZH_DEV_PROCTASK) {
            const char *names[3] = { ".", "..", "self" };
            char tidbuf[12];
            uint32_t nn;
            uint32_t k;

            if (dev == ZH_DEV_PROCTASK) {
                /* 只放出当前 tid 一项：IsSingleThreaded() 数到 1 就放行。 */
                uint32_t tid = task_current_pid();
                uint32_t tlen = 0u;
                char rev[12];
                while (tid != 0u && tlen < 11u) {
                    rev[tlen++] = (char)('0' + (tid % 10u));
                    tid /= 10u;
                }
                if (tlen == 0u) {
                    rev[tlen++] = '0';
                }
                for (k = 0u; k < tlen; ++k) {
                    tidbuf[k] = rev[tlen - 1u - k];
                }
                tidbuf[tlen] = '\0';
                names[2] = tidbuf;
                nn = 3u;
            } else {
                nn = (dev == ZH_DEV_PROCDIR) ? 3u : 2u;
            }

            for (k = (uint32_t)start; k < nn; ++k) {
                uint32_t nl = 0u;
                while (names[k][nl] != '\0') ++nl;
                reclen = (uint32_t)((19u + nl + 7u) & ~7u);
                if (written + reclen > count) {
                    break;
                }
                for (i = 0u; i < sizeof(ent); ++i) {
                    ((uint8_t *)&ent)[i] = 0u;
                }
                ent.ino = (uint64_t)(k + 1u);
                ent.off = (int64_t)(k + 1u);
                ent.reclen = (uint16_t)reclen;
                ent.type = 4u;
                for (i = 0u; i < nl; ++i) {
                    ent.name[i] = (uint8_t)names[k][i];
                }
                if (syscall_copy_to_user(buf_ptr + written, (const uint8_t *)&ent,
                                         reclen) != 0) {
                    return (uint64_t)-1;
                }
                written += reclen;
                tab[fd].off = (uint64_t)(k + 1u);
                produced = 1u;
            }
            (void)produced;
            return written;
        }
    }
    dir = (ramfs_node_t *)tab[fd].node;
    if (dir->type != RAMFS_DIR) {
        return (uint64_t)-1;
    }
    index = tab[fd].off;
    for (child = dir->children; child != (ramfs_node_t *)0 && index > 0u;
         child = child->next) {
        --index;
    }
    while (child != (ramfs_node_t *)0) {
        name_len = 0u;
        while (child->name[name_len] != '\0' && name_len < 63u) {
            ++name_len;
        }
        reclen = (uint32_t)((19u + name_len + 7u) & ~7u);
        if (written + reclen > count) {
            break;
        }
        for (i = 0u; i < sizeof(ent); ++i) {
            ((uint8_t *)&ent)[i] = 0u;
        }
        ent.ino = tab[fd].off + 1u;
        ent.off = (int64_t)(tab[fd].off + 1u);
        ent.reclen = (uint16_t)reclen;
        ent.type = (child->type == RAMFS_DIR) ? 4u : 8u;
        for (i = 0u; i < name_len; ++i) {
            ent.name[i] = child->name[i];
        }
        if (syscall_copy_to_user(buf_ptr + written, (const uint8_t *)&ent,
                                 reclen) != 0) {
            return (uint64_t)-1;
        }
        written += reclen;
        tab[fd].off += 1u;
        child = child->next;
    }
    return written;
}

static uint64_t linux_memfd_create(uint64_t name_ptr, uint64_t flags)
{
    zfile_t *tab = task_current_fds();
    (void)name_ptr;
    (void)flags;
    if (tab == (zfile_t *)0) {
        return (uint64_t)-1;
    }
    {
        int mfd = file_create_anon(tab, ZH_MAX_FDS);
        if (mfd >= 0) {
            tab[mfd].flags = 2u;          /* memfd_create 一律 O_RDWR */
        }
        return (uint64_t)mfd;
    }
}

/* [N5.3] execve(path, argv, envp)：Linux 59。
 * 与老 sys_exec 的差别：走真正的 Linux 初始栈（argc/argv/envp/auxv），
 * 动态 ELF 的 PT_INTERP 会被装进新地址空间，然后从 ld.so 入口起跑。 */
#define LX_EXEC_MAX_ARGS 32u
#define LX_EXEC_ARG_MAX  255u
#define LX_EXEC_MAX_BYTES (64u * 1024u)

static uint8_t g_execve_buf[LX_EXEC_MAX_BYTES];
static char g_execve_argv_buf[LX_EXEC_MAX_ARGS][LX_EXEC_ARG_MAX + 1u];
static char g_execve_envp_buf[LX_EXEC_MAX_ARGS][LX_EXEC_ARG_MAX + 1u];
static char *g_execve_argv[LX_EXEC_MAX_ARGS];
static char *g_execve_envp[LX_EXEC_MAX_ARGS];

static int copy_user_path(uint64_t ptr, char *dst, uint32_t cap)
{
    uint32_t i;

    if (!syscall_user_ptr_ok(ptr, 1u)) {
        return -1;
    }
    for (i = 0u; i < cap - 1u; ++i) {
        if (!syscall_user_ptr_ok(ptr + i, 1u)) {
            return -1;
        }
        dst[i] = *((const char *)(uintptr_t)(ptr + i));
        if (dst[i] == '\0') {
            return (i == 0u) ? -1 : 0;
        }
    }
    dst[cap - 1u] = '\0';
    return 0;
}

static int copy_user_vec(uint64_t vec_ptr, char (*buf)[LX_EXEC_ARG_MAX + 1u],
                         char **out, uint32_t max)
{
    uint32_t n = 0u;

    if (vec_ptr == 0u) {
        return 0;
    }
    while (n < max) {
        uint64_t s;
        uint32_t j;

        if (!syscall_user_ptr_ok(vec_ptr + (uint64_t)n * 8u, 8u)) {
            return -1;
        }
        s = *(const uint64_t *)(uintptr_t)(vec_ptr + (uint64_t)n * 8u);
        if (s == 0u) {
            break;
        }
        if (!syscall_user_ptr_ok(s, 1u)) {
            return -1;
        }
        for (j = 0u; j < LX_EXEC_ARG_MAX; ++j) {
            if (!syscall_user_ptr_ok(s + j, 1u)) {
                return -1;
            }
            buf[n][j] = *((const char *)(uintptr_t)(s + j));
            if (buf[n][j] == '\0') {
                break;
            }
        }
        buf[n][LX_EXEC_ARG_MAX] = '\0';
        out[n] = buf[n];
        ++n;
    }
    return (int)n;
}

static uint64_t linux_execve(struct regs *r, uint64_t path_ptr,
                             uint64_t argv_ptr, uint64_t envp_ptr)
{
    char path[128];
    uint64_t len = 0u;
    elf_image_t img;
    int argn;
    int envn;
    uint64_t kfl_ev;
    /* [N6 b73] execve 全程关中断：g_execve_buf/argv/envp 是全局暂存，
     * 两个任务同时 execve 会互踩 argv（chrome 报 "Multiple targets"）。
     * 提前 return 漏配对没关系，返回用户态的 iretq 帧会把 IF 还原。 */
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(kfl_ev));

    if (copy_user_path(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-1;
    }
    if (argn = copy_user_vec(argv_ptr, g_execve_argv_buf,
                             g_execve_argv, LX_EXEC_MAX_ARGS),
        argn < 0) {
        return (uint64_t)-1;
    }
    if (envn = copy_user_vec(envp_ptr, g_execve_envp_buf,
                             g_execve_envp, LX_EXEC_MAX_ARGS),
        envn < 0) {
        return (uint64_t)-1;
    }
    {
        /* [N6] execve 的镜像来自 pakfs（磁盘镜像），node->data 是空的；
         * ramfs_read_file 逐字节 memcpy(node->data)，对 pak 节点只会读到垃圾。
         * chrome 的 zygote 因此报 "not an ELF file (bad magic)"。
         * chrome 又有 216MB，64KB 的 execve 缓冲装不下 —— 直接把节点交给
         * task 层走 elf_load_node 懒映射，一个字节都不用预读。 */
        ramfs_node_t *xn = ramfs_lookup(path);

        if (xn == (ramfs_node_t *)0 || xn->type != RAMFS_FILE) {
            return (uint64_t)-1;
        }
        if (task_exec_verbose_enabled()) {
            sh_print(SH_PLAIN, "[kernel] execve path=");
            sh_print(SH_PLAIN, path);
            sh_print(SH_PLAIN, " size=");
            sh_print_u32(SH_PLAIN, (uint32_t)xn->size);
            sh_print(SH_PLAIN, " argc=");
            sh_print_u32(SH_PLAIN, (uint32_t)argn);
            sh_print(SH_PLAIN, " argv0=");
            sh_print(SH_PLAIN, (argn > 0) ? g_execve_argv[0] : "(none)");
            sh_newline();
        }
        if (task_exec_current_linux(r, (const uint8_t *)0, 0u, xn, &img,
                                    g_execve_argv, (uint32_t)argn,
                                    g_execve_envp, (uint32_t)envn) != 0) {
            return (uint64_t)-1;
        }
        return 0u;
    }
}

/* [N5.4a] BSD socket 一组。底层是 drivers/http.c 的同步 TCP，单链路，
 * 语义取舍见 kernel/socket.c 顶部注释。 */
static int lx_sock_id_from_fd(uint64_t fd)
{
    zfile_t *tab = task_current_fds();
    void *node = (void *)0;
    int id;

    if (file_fd_kind(tab, ZH_MAX_FDS, (int)fd, &node) != ZH_FD_SOCKET) {
        return -1;
    }
    id = socket_id_of(node);
    return id;
}

/* [N7] AF_UNIX connect 被回 ECONNREFUSED 的次数：>0 说明 chrome 确实摸了 dbus
 * （或者 ProcessSingleton 的实例探测），这是我们"拒绝得对"的证据。 */
static uint32_t g_unix_refused;

static uint64_t linux_socket(uint64_t domain, uint64_t type, uint64_t protocol)
{
    zfile_t *tab = task_current_fds();
    int sid;
    int fd;
    int base = (int)(type & 0xFu);     /* 低 4 位是真正的 type，其余是 SOCK_CLOEXEC 等标志 */

    (void)protocol;
    /* [N7] AF_UNIX 命名套接字。以前 domain != 2 一律 EAFNOSUPPORT，
     * 结果 dbus::Bus::Connect() 在 socket() 这一步就失败，Chromium 走的
     * 是非 Linux 的分支，最后在 dbus/object_proxy.cc:124 CHECK 把自己打死。
     * 真 Linux 上没有 dbus-daemon 时 socket() 是成功的、connect() 才回
     * ECONNREFUSED，Chrome 在容器里天天这么跑也没事。所以这里必须让
     * socket() 成功，把失败推到 connect()。 */
    if (domain == 1u) {
        if (base != 1 && base != 2) {
            return (uint64_t)-94;
        }
        fd = file_alloc_kind(tab, ZH_MAX_FDS, ZH_FD_UNIX, (void *)(uintptr_t)1u, 0u);
        if (fd < 0) {
            return (uint64_t)-24;
        }
        return (uint64_t)(uint32_t)fd;
    }
    if (domain != 2u) {
        return (uint64_t)-97;          /* EAFNOSUPPORT：只支持 AF_INET / AF_UNIX */
    }
    /* glibc 的 DNS 解析器实际传的是 SOCK_DGRAM|SOCK_CLOEXEC(0x80000)，
     * 早期版本只认 type==2，socket() 直接 EPROTONOSUPPORT，
     * 表现是 getaddrinfo 返回 -2 且内核侧连一个 socket 都没建。 */
    if (base != 1 && base != 2) {
        return (uint64_t)-94;          /* EPROTONOSUPPORT：只支持 STREAM/DGRAM */
    }
    sid = socket_alloc((base == 1) ? ZH_SOCK_STREAM : ZH_SOCK_DGRAM);
    if (sid < 0) {
        return (uint64_t)-24;          /* EMFILE */
    }
    fd = file_alloc_socket(tab, ZH_MAX_FDS, socket_at(sid));
    if (fd < 0) {
        socket_close(sid);
        return (uint64_t)-24;
    }
    return (uint64_t)(uint32_t)fd;
}

/* [N5.4b] 从用户态 sockaddr_in 里取 IPv4 + 端口。 */
static int lx_sockaddr_in(uint64_t addr, uint64_t len, uint8_t ip[4],
                          uint16_t *port)
{
    uint16_t be;

    if (addr == 0u || len < 16u || !syscall_user_ptr_ok(addr, 16u)) {
        return -1;
    }
    be = (uint16_t)((uint16_t)(*(uint8_t *)(uintptr_t)(addr + 2u)) |
                    ((uint16_t)(*(uint8_t *)(uintptr_t)(addr + 3u)) << 8));
    *port = (uint16_t)((be >> 8) | (be << 8));   /* 网络序 -> 主机序 */
    ip[0] = *(uint8_t *)(uintptr_t)(addr + 4u);
    ip[1] = *(uint8_t *)(uintptr_t)(addr + 5u);
    ip[2] = *(uint8_t *)(uintptr_t)(addr + 6u);
    ip[3] = *(uint8_t *)(uintptr_t)(addr + 7u);
    return 0;
}

static uint64_t linux_connect(uint64_t fd, uint64_t addr, uint64_t len)
{
    int id = lx_sock_id_from_fd(fd);
    uint8_t ip[4];
    uint16_t port;
    void *n = (void *)0;

    /* [N7] AF_UNIX：没有 dbus-daemon、也没有任何 unix 监听者，
     * 按 Linux 语义回 ECONNREFUSED(-111)。 */
    if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, (int)fd, &n) == ZH_FD_UNIX) {
        (void)addr;
        (void)len;
        ++g_unix_refused;
        return (uint64_t)-111;
    }
    if (id < 0) {
        return (uint64_t)-9;           /* EBADF */
    }
    if (lx_sockaddr_in(addr, len, ip, &port) != 0) {
        return (uint64_t)-22;          /* EINVAL */
    }
    return (uint64_t)(int64_t)socket_connect(id, ip, port);
}

static uint64_t linux_bind(uint64_t fd, uint64_t addr, uint64_t len)
{
    int id = lx_sock_id_from_fd(fd);
    uint8_t ip[4];
    uint16_t port;
    void *n = (void *)0;

    /* [N7] AF_UNIX 的 bind：真出个目录项也没意义，直接认下来。
     * （ProcessSingleton 会 bind 一个 profile 目录下的路径，然后 connect 自己，
     *  拿到 ECONNREFUSED 就认为"只有我一个实例"，正是想要的行为。） */
    if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, (int)fd, &n) == ZH_FD_UNIX) {
        (void)addr;
        (void)len;
        return 0u;
    }
    if (id < 0) {
        return (uint64_t)-9;
    }
    if (lx_sockaddr_in(addr, len, ip, &port) != 0) {
        return (uint64_t)-22;
    }
    return (uint64_t)(int64_t)socket_bind(id, ip, port);
}

static uint64_t linux_sendto(uint64_t fd, uint64_t buf, uint64_t len,
                             uint64_t flags, uint64_t addr, uint64_t alen)
{
    int id = lx_sock_id_from_fd(fd);
    zh_sock_t *s;

    (void)flags;
    if (id < 0) {
        return (uint64_t)-9;
    }
    if (buf == 0u || len == 0u || !syscall_user_ptr_ok(buf, len)) {
        return (uint64_t)-14;          /* EFAULT */
    }
    s = socket_at(id);
    if (s == (zh_sock_t *)0) {
        return (uint64_t)-9;
    }
    if (s->type == ZH_SOCK_DGRAM) {
        uint8_t ip[4];
        uint16_t port;
        if (lx_sockaddr_in(addr, alen, ip, &port) == 0) {
            return (uint64_t)(int64_t)socket_send_dgram(
                id, ip, port, (const uint8_t *)(uintptr_t)buf, (uint32_t)len);
        }
        if (addr != 0u) {
            return (uint64_t)-22;
        }
        return (uint64_t)(int64_t)socket_send(id, (const uint8_t *)(uintptr_t)buf,
                                              (uint32_t)len);
    }
    return (uint64_t)(int64_t)socket_send(id, (const uint8_t *)(uintptr_t)buf,
                                          (uint32_t)len);
}

static uint64_t linux_recvfrom(uint64_t fd, uint64_t buf, uint64_t len,
                               uint64_t flags, uint64_t addr, uint64_t alen_ptr)
{
    int id = lx_sock_id_from_fd(fd);
    zh_sock_t *s;
    int n;
    uint8_t src[4];
    uint16_t sport = 0u;

    (void)flags;
    if (id < 0) {
        return (uint64_t)-9;
    }
    if (buf == 0u || len == 0u || !syscall_user_ptr_ok(buf, len)) {
        return (uint64_t)-14;
    }
    s = socket_at(id);
    if (s == (zh_sock_t *)0) {
        return (uint64_t)-9;
    }
    if (s->type == ZH_SOCK_DGRAM) {
        uint16_t be;
        n = socket_recv_dgram(id, (uint8_t *)(uintptr_t)buf, (uint32_t)len, 1500u,
                              src, &sport);
        if (n < 0) {
            return (uint64_t)-11;      /* EAGAIN：这次没收到 */
        }
        if (addr != 0u && syscall_user_ptr_ok(addr, 16u)) {
            *(uint16_t *)(uintptr_t)addr = 2u;                 /* AF_INET */
            be = (uint16_t)((sport >> 8) | (sport << 8));
            *(uint16_t *)(uintptr_t)(addr + 2u) = be;
            *(uint8_t *)(uintptr_t)(addr + 4u) = src[0];
            *(uint8_t *)(uintptr_t)(addr + 5u) = src[1];
            *(uint8_t *)(uintptr_t)(addr + 6u) = src[2];
            *(uint8_t *)(uintptr_t)(addr + 7u) = src[3];
        }
        if (alen_ptr != 0u && syscall_user_ptr_ok(alen_ptr, 4u)) {
            *(uint32_t *)(uintptr_t)alen_ptr = 16u;
        }
        return (uint64_t)(uint32_t)n;
    }
    n = socket_recv(id, (uint8_t *)(uintptr_t)buf, (uint32_t)len, 1500u);
    if (n < 0) {
        return (uint64_t)-11;          /* EAGAIN：这次没收到 */
    }
    if (alen_ptr != 0u && syscall_user_ptr_ok(alen_ptr, 4u)) {
        *(uint32_t *)(uintptr_t)alen_ptr = 0u;
    }
    return (uint64_t)(uint32_t)n;
}

/* [N6] socketpair 的实现在文件后段，shutdown 要提前用到这两个。 */
static int lx_sp_idx(zfile_t *tab, int fd, int *ep);
static void lx_sp_shutdown(int slot, int ep, int how);

static uint64_t linux_shutdown(uint64_t fd, uint64_t how)
{
    int id;
    int ep = 0;
    int slot;

    slot = lx_sp_idx(task_current_fds(), (int)fd, &ep);
    if (slot >= 0) {
        lx_sp_shutdown(slot, ep, (int)how);
        return 0u;
    }
    id = lx_sock_id_from_fd(fd);
    if (id < 0) {
        return (uint64_t)-9;
    }
    return (uint64_t)(int64_t)socket_shutdown(id);
}

/* [N5.4b] poll/select：glibc 的 DNS 解析器在 send_dg 里必须能等“可读”，
 * 没有这两个调用会直接 ENOSYS 失败。
 * 只处理 socket fd：DGRAM 靠 socket_ready() 真收一个报文进槽内缓冲，
 * STREAM 一律报可读（recv 自己会等）。其它 fd 按“文件可读、可写”处理。
 */

#define LX_POLLIN  0x001u
#define LX_POLLOUT 0x004u
#define LX_POLLERR 0x008u

/* [N5.4c] epoll 实例与 eventfd 表。
 * Linux 里 epoll fd / eventfd fd 都是普通 fd；这里没有真正的 fd 表槽，
 * 用高位编号区分：真实 fd 都是小整数，不会撞。 */
#define LX_EPOLL_FD_BASE   0x5e000000u
#define LX_EVENTFD_FD_BASE 0x5f000000u
#define LX_MAX_EPOLL       32
#define LX_MAX_EPOLL_ITEMS 128
#define LX_MAX_EVENTFD     64

typedef struct {
    int used;
    int n;
    int fd[LX_MAX_EPOLL_ITEMS];
    uint32_t ev[LX_MAX_EPOLL_ITEMS];
    uint64_t data[LX_MAX_EPOLL_ITEMS];
} lx_epoll_t;

static lx_epoll_t g_epolls[LX_MAX_EPOLL];

typedef struct {
    int used;
    uint64_t count;
} lx_eventfd_t;

static lx_eventfd_t g_efds[LX_MAX_EVENTFD];

/* [N5.4d] timerfd：Chromium 的 base::Timer / DeadlineTimer 靠它在 epoll 里等超时。
 * 语义按 Linux：settime 布防，到点累加 expirations，read 取走计数。 */
#define LX_TIMERFD_FD_BASE 0x5d000000u
#define LX_MAX_TIMERFD     32

typedef struct {
    int used;
    uint64_t expire_tick;    /* 0 = 已解除 */
    uint64_t interval_tick;  /* 0 = 单次 */
    uint64_t expirations;
} lx_timerfd_t;

static lx_timerfd_t g_tfds[LX_MAX_TIMERFD];

static int lx_timerfd_idx(uint64_t fd)
{
    uint64_t off;

    if (fd < (uint64_t)LX_TIMERFD_FD_BASE) {
        return -1;
    }
    off = fd - (uint64_t)LX_TIMERFD_FD_BASE;
    if (off >= (uint64_t)LX_MAX_TIMERFD || g_tfds[off].used == 0) {
        return -1;
    }
    return (int)off;
}

/* 把已经到点的次数折算进 expirations；单次定时器到点后自动解除。 */
static void lx_timerfd_refresh(int idx)
{
    lx_timerfd_t *t = &g_tfds[idx];
    uint64_t now;

    if (t->used == 0 || t->expire_tick == 0u) {
        return;
    }
    now = pit_get_ticks();
    if (now < t->expire_tick) {
        return;
    }
    if (t->interval_tick == 0u) {
        t->expirations += 1u;
        t->expire_tick = 0u;
        return;
    }
    {
        uint64_t n = (now - t->expire_tick) / t->interval_tick + 1u;
        t->expirations += n;
        t->expire_tick += n * t->interval_tick;
    }
}

static int lx_epoll_idx(uint64_t fd)
{
    uint64_t off;

    if (fd < (uint64_t)LX_EPOLL_FD_BASE) {
        return -1;
    }
    off = fd - (uint64_t)LX_EPOLL_FD_BASE;
    if (off >= (uint64_t)LX_MAX_EPOLL || g_epolls[off].used == 0) {
        return -1;
    }
    return (int)off;
}

static int lx_eventfd_idx(uint64_t fd)
{
    uint64_t off;

    if (fd < (uint64_t)LX_EVENTFD_FD_BASE) {
        return -1;
    }
    off = fd - (uint64_t)LX_EVENTFD_FD_BASE;
    if (off >= (uint64_t)LX_MAX_EVENTFD || g_efds[off].used == 0) {
        return -1;
    }
    return (int)off;
}

static void lx_idle_tick(void);   /* [N5.5] 定义在 revents 之后，pipe 等它 */

/* [N5.5] pipe：Chromium 的 zygote/IPC 全靠它；epoll 里也必须给出正确的
 * "可读/可写"，否则 4KB 小管道会把消息循环变成忙等。 */
#define LX_MAX_PIPE    4
#define LX_PIPE_BYTES  4096u

typedef struct {
    int used;
    int readers;
    int writers;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint8_t buf[LX_PIPE_BYTES];
} lx_pipe_t;

static lx_pipe_t g_pipes[LX_MAX_PIPE];

/* [N6] IPC 取证：pipe / socketpair 谁在写、谁在读、多少字节（声明要放在使用者前面）。 */
static uint32_t g_pipe_w, g_pipe_r, g_pipe_wb, g_pipe_rb;
/* [N6] 最近一次 pipe 写用的 fd（配合 [pipe wr] 打出来，判断"写进哪个槽、谁在读"）。 */
static uint32_t g_pipe_wr_fd;

static int lx_pipe_idx(zfile_t *tab, int fd, int *end)
{
    int slot;

    if (tab == (zfile_t *)0 || fd < 0 || fd >= ZH_MAX_FDS) {
        return -1;
    }
    if (tab[fd].used == 0u || tab[fd].kind != ZH_FD_PIPE) {
        return -1;
    }
    slot = (int)(uintptr_t)tab[fd].node;
    if (slot < 0 || slot >= LX_MAX_PIPE || g_pipes[slot].used == 0) {
        return -1;
    }
    if (end != (int *)0) {
        *end = (tab[fd].off == 0u) ? 0 : 1;
    }
    return slot;
}

static int lx_pipe_read(int slot, uint8_t *buf, uint32_t len)
{
    lx_pipe_t *p = &g_pipes[slot];

    for (;;) {
        if (p->used == 0 || p->readers == 0) {
            return -9;
        }
        if (p->count > 0u) {
            uint32_t n = (len < p->count) ? len : p->count;
            uint32_t i;
            for (i = 0u; i < n; ++i) {
                buf[i] = p->buf[p->tail];
                p->tail = (p->tail + 1u) % LX_PIPE_BYTES;
            }
            p->count -= n;
            ++g_pipe_r;
            g_pipe_rb += n;
            return (int)n;
        }
        if (p->writers == 0) {
            return 0;          /* 写端全关：EOF */
        }
        lx_idle_tick();
    }
}

static int lx_pipe_write(int slot, const uint8_t *buf, uint32_t len)
{
    lx_pipe_t *p = &g_pipes[slot];

    for (;;) {
        if (p->used == 0 || p->writers == 0) {
            return -32;        /* EPIPE */
        }
        if (p->count < LX_PIPE_BYTES) {
            uint32_t space = LX_PIPE_BYTES - p->count;
            uint32_t n = (len < space) ? len : space;
            uint32_t i;
            for (i = 0u; i < n; ++i) {
                p->buf[p->head] = buf[i];
                p->head = (p->head + 1u) % LX_PIPE_BYTES;
            }
            p->count += n;
            ++g_pipe_w;
            g_pipe_wb += n;
            if (g_pipe_w <= 4u) {
                /* [N6] 只写 1 次的 pipe 是谁写的：pid + 首字节。 */
                sh_print(SH_PLAIN, "  [pipe wr] pid=");
                sh_print_u32(SH_PLAIN, task_current_pid());
                sh_print(SH_PLAIN, " fd=");
                sh_print_u32(SH_PLAIN, g_pipe_wr_fd);
                sh_print(SH_PLAIN, " slot=");
                sh_print_u32(SH_PLAIN, (uint32_t)slot);
                sh_print(SH_PLAIN, " n=");
                sh_print_u32(SH_PLAIN, n);
                sh_print(SH_PLAIN, " b0=");
                sh_print_u32(SH_PLAIN, (uint32_t)buf[0]);
                sh_newline();
            }
            return (int)n;
        }
        lx_idle_tick();
    }
}

static void lx_pipe_close_one(int slot, int end)
{
    lx_pipe_t *p = &g_pipes[slot];

    if (end == 0) {
        p->readers = 0;
    } else {
        p->writers = 0;
    }
    if (p->readers == 0 && p->writers == 0) {
        p->used = 0;
        p->count = 0u;
    }
}

/* [N6] AF_UNIX socketpair：Chromium 的 IPC（Mojo）在启动阶段就要一对本地流套接字。
 * 用一对 4KB 环形缓冲做成双向流：buf[0] 是 ep0 -> ep1 方向，buf[1] 是 ep1 -> ep0。
 * 语义上和 Linux 的 SOCK_STREAM socketpair 足够接近：写满阻塞、写空阻塞、
 * 对端全关时读到 EOF，写返回 EPIPE。 */
#define LX_MAX_SP    8
#define LX_SP_BYTES  4096u
#define LX_SP_MSGS   16u
/* [N6] read() 返回 0 的取证计数器（收尾清理）。 */
static uint32_t g_rd0_dbg;
static uint32_t g_mm_lines_unused;  /* [N6 b67] 文件 mmap 取证行计数 */
static uint32_t g_rd_fail_lines;   /* [N6 b65] read 失败取证行上限 */
/* [N6] 每个任务最后一次进的 Linux 系统调用号，看门狗杀任务前打印。 */
static uint32_t g_task_last_nr[64];
static uint32_t g_task_nr_count[64];   /* [N7] 每个任务累计进过的 Linux 系统调用数 */
/* [N6] 每个任务最近 8 个系统调用号（环形）。崩溃时看门狗只打得出"最后停在哪个号"，
 * 有这一段就能看出"崩之前连续调了哪几个"，chrome 的 abort 现场全靠它。 */
static uint32_t g_task_nr_ring[64][8];
static uint32_t g_task_nr_pos[64];

/* [N6] 跨线程唤醒取证：eventfd 写了几次、epoll 被唤醒几次、futex 等/醒各几次。
 * chrome 卡住时如果"写有、醒没有"，问题就在 lx_fd_revents / epoll 集合。 */
static uint32_t g_evfd_writes;
static uint32_t g_evfd_reads;
static uint32_t g_evfd_bytes;
static uint32_t g_epoll_enters;
static uint32_t g_epoll_hits;
static uint32_t g_epoll_timeouts;
static uint32_t g_futex_waits;
static uint32_t g_futex_wakes;
static uint32_t g_tfd_creates;      /* timerfd_create 调用次数 */
static uint32_t g_ep_adds;          /* epoll_ctl(ADD) 次数 */
static uint32_t g_sp_w, g_sp_r, g_sp_wb, g_sp_rb;
static uint32_t g_scm_rx;      /* [N7] 成功交付过 fd 的 recvmsg 次数 */

/* [N7] futex 事件流水。
 * 早停模式（b41a / b43a）里 pid=1 卡在 futex 上、只被调度 6 次就再没醒过，
 * 而"谁该唤醒它"完全不可见 —— 用 g_futex_wakes 这种计数器只能看出总数，
 * 看不出那个地址到底有没有人来 WAKE。这里按时间顺序打前 48 次 futex 操作。 */
#if ZH_DIAG
static void lx_fx_note(const char *kind, uint64_t uaddr, uint32_t v)
{
    static uint32_t n;
    if (n >= 48u) {
        return;
    }
    ++n;
    sh_print(SH_PLAIN, "[fx] ");
    sh_print(SH_PLAIN, kind);
    sh_print(SH_PLAIN, " pid=");
    sh_print_u32(SH_PLAIN, task_current_pid());
    sh_print(SH_PLAIN, " a=");
    lx_wd_hex(uaddr);
    sh_print(SH_PLAIN, " v=");
    sh_print_u32(SH_PLAIN, v);
    sh_print(SH_PLAIN, "\n");
}
#else
static void lx_fx_note(const char *kind, uint64_t uaddr, uint32_t v)
{
    (void)kind;
    (void)uaddr;
    (void)v;
}
#endif

uint32_t syscall64_ring_get(uint32_t pid, uint32_t back)
{
    uint32_t pos;
    if (pid >= 64u || back >= 8u) {
        return 0xFFFFFFFFu;
    }
    pos = g_task_nr_pos[pid];
    return g_task_nr_ring[pid][(pos + 8u - 1u - back) & 7u];
}

void syscall64_event_stats(void)
{
    err("lx: eventfd/ epoll / futex counters");
    sh_print(SH_PLAIN, "  [ev] evfd_write=");
    sh_print_u32(SH_PLAIN, g_evfd_writes);
    sh_print(SH_PLAIN, " bytes=");
    sh_print_u32(SH_PLAIN, g_evfd_bytes);
    sh_print(SH_PLAIN, " evfd_read=");
    sh_print_u32(SH_PLAIN, g_evfd_reads);
    sh_newline();
    sh_print(SH_PLAIN, "  [ev] epoll_in=");
    sh_print_u32(SH_PLAIN, g_epoll_enters);
    sh_print(SH_PLAIN, " hit=");
    sh_print_u32(SH_PLAIN, g_epoll_hits);
    sh_print(SH_PLAIN, " timeout=");
    sh_print_u32(SH_PLAIN, g_epoll_timeouts);
    sh_print(SH_PLAIN, " futex_wait=");
    sh_print_u32(SH_PLAIN, g_futex_waits);
    sh_print(SH_PLAIN, " futex_wake=");
    sh_print_u32(SH_PLAIN, g_futex_wakes);
    sh_print(SH_PLAIN, " tfd_new=");
    sh_print_u32(SH_PLAIN, g_tfd_creates);
    sh_print(SH_PLAIN, " ep_add=");
    sh_print_u32(SH_PLAIN, g_ep_adds);
    sh_newline();
    sh_print(SH_PLAIN, "  [ipc] pipe w/r=");
    sh_print_u32(SH_PLAIN, g_pipe_w);
    sh_print(SH_PLAIN, "/");
    sh_print_u32(SH_PLAIN, g_pipe_r);
    sh_print(SH_PLAIN, " bytes=");
    sh_print_u32(SH_PLAIN, g_pipe_wb);
    sh_print(SH_PLAIN, "/");
    sh_print_u32(SH_PLAIN, g_pipe_rb);
    sh_print(SH_PLAIN, " sp w/r=");
    sh_print_u32(SH_PLAIN, g_sp_w);
    sh_print(SH_PLAIN, "/");
    sh_print_u32(SH_PLAIN, g_sp_r);
    sh_print(SH_PLAIN, " scm=");
    sh_print_u32(SH_PLAIN, g_scm_rx);
    sh_print(SH_PLAIN, " ux=");
    sh_print_u32(SH_PLAIN, g_unix_refused);
    sh_print(SH_PLAIN, " bytes=");
    sh_print_u32(SH_PLAIN, g_sp_wb);
    sh_print(SH_PLAIN, "/");
    sh_print_u32(SH_PLAIN, g_sp_rb);
    sh_newline();
    /* [N6] epoll 集合内容：卡死时最想知道的是"timerfd / eventfd 到底挂没挂进去"。 */
    /* [N6] timerfd 现状：整机睡死时最需要知道"有没有定时器、还差多久到期"。
     * expire 与 now 同一刻度（pit tick），left 大得离谱就说明设时刻算错了。 */
    {
        int t;
        int shown = 0;
        uint64_t now = pit_get_ticks();
        for (t = 0; t < LX_MAX_TIMERFD && shown < 6; ++t) {
            if (g_tfds[t].used == 0) {
                continue;
            }
            ++shown;
            sh_print(SH_PLAIN, "  [tfd] idx=");
            sh_print_u32(SH_PLAIN, (uint32_t)t);
            sh_print(SH_PLAIN, " exp=");
            sh_print_u32(SH_PLAIN, (uint32_t)g_tfds[t].expire_tick);
            sh_print(SH_PLAIN, " left=");
            sh_print_u32(SH_PLAIN, (uint32_t)((g_tfds[t].expire_tick > now)
                                                  ? (g_tfds[t].expire_tick - now) : 0u));
            sh_print(SH_PLAIN, " n=");
            sh_print_u32(SH_PLAIN, (uint32_t)g_tfds[t].expirations);
            sh_newline();
        }
    }

    {
        int e;
        int shown = 0;
        for (e = 0; e < LX_MAX_EPOLL && shown < 4; ++e) {
            int k;
            if (g_epolls[e].used == 0) {
                continue;
            }
            ++shown;
            sh_print(SH_PLAIN, "  [ep] idx=");
            sh_print_u32(SH_PLAIN, (uint32_t)e);
            sh_print(SH_PLAIN, " n=");
            sh_print_u32(SH_PLAIN, g_epolls[e].n);
            sh_print(SH_PLAIN, " fds=");
            for (k = 0; k < g_epolls[e].n && k < 8; ++k) {
                sh_print_u32(SH_PLAIN, (uint32_t)g_epolls[e].fd[k]);
                sh_print(SH_PLAIN, "/");
                sh_print_u32(SH_PLAIN, g_epolls[e].ev[k]);
                sh_print(SH_PLAIN, ",");
            }
            sh_newline();
        }
    }
}

/* [N7] 一条 socketpair 消息最多能带几个 fd。Chrome 的 zygote 传 sandbox fd 时
 * 一般 1～2 个，4 个足够；多了直接 EPIPE 掉整条消息也不划算。 */
#define LX_SP_MAXFDS 4

typedef struct {
    int used;
    int closed[2];
    int rd_shut[2];      /* [N6] shutdown(SHUT_RD)：本端不再收，read 直接 EOF */
    int nref[2];         /* [N6] 这个端点还被几个 fd 引用（dup/fork 后再 close 不能算 EOF） */
    uint32_t head[2];
    uint32_t tail[2];
    uint32_t count[2];
    /* [N6] SOCK_SEQPACKET 必须保消息边界：Chromium 的 Mojo/ipcz 通道就是靠它，
     * 之前当纯字节流处理，一次 read 会把两条消息拼在一起或者把一条切成两半，
     * chrome 直接报 VALIDATION_ERROR_UNEXPECTED_STRUCT_HEADER 然后整条 IPC 断掉。 */
    uint8_t  seqpacket;
    uint32_t mhead[2];                 /* 每个方向的消息长度队列 */
    uint32_t mcount[2];
    uint32_t mlen[2][LX_SP_MSGS];
    /* [N7] SCM_RIGHTS：一条消息可以顺带几个 fd。存的是发送方那一侧 fd 表项的
     * 快照（kind/node/off/flags），接收方 recvmsg 时再在自己的表里分一个新号。
     * 消息是成对入队出队的，所以这两个队列跟 mlen 用同一套下标。 */
    int8_t   nfd[2][LX_SP_MSGS];
    zfile_t  fdq[2][LX_SP_MSGS][LX_SP_MAXFDS];
    uint8_t buf[2][LX_SP_BYTES];
} lx_sp_t;

static lx_sp_t g_sps[LX_MAX_SP];

static int lx_sp_idx(zfile_t *tab, int fd, int *ep)
{
    int slot;

    if (tab == (zfile_t *)0 || fd < 0 || fd >= ZH_MAX_FDS) {
        return -1;
    }
    if (tab[fd].used == 0u || tab[fd].kind != ZH_FD_SP) {
        return -1;
    }
    slot = (int)(uintptr_t)tab[fd].node;
    if (slot < 0 || slot >= LX_MAX_SP || g_sps[slot].used == 0) {
        return -1;
    }
    if (ep != (int *)0) {
        *ep = (tab[fd].off == 0u) ? 0 : 1;
    }
    return slot;
}

/* 从端点 ep 收：数据来自对端写进来的 buf[ep ^ 1]。 */
static int lx_sp_read_ex(int slot, int ep, uint8_t *buf, uint32_t len,
                         zfile_t *out_fds, int *out_n)
{
    lx_sp_t *s = &g_sps[slot];
    int dir = ep ^ 1;

    if (out_n != (int *)0) {
        *out_n = 0;
    }
    for (;;) {
        if (s->used == 0) {
            return -9;
        }
        if (s->count[dir] > 0u) {
            uint32_t msg = s->count[dir];
            uint32_t n;
            uint32_t i;
            if (s->seqpacket != 0u && s->mcount[dir] > 0u) {
                /* 只取一条消息；调用方缓冲小就把这条消息剩下的字节丢掉
                 * （Linux 上等价于 MSG_TRUNC 的"截断"语义）。 */
                msg = s->mlen[dir][s->mhead[dir]];
                /* [N7] 顺手把这条消息带的 fd 快照交出去，然后清空该槽，
                 * 免得下一条消息复用下标时把旧 fd 又发一遍。 */
                if (out_fds != (zfile_t *)0 && out_n != (int *)0) {
                    int k = s->nfd[dir][s->mhead[dir]];
                    if (k > LX_SP_MAXFDS) {
                        k = LX_SP_MAXFDS;
                    }
                    for (i = 0u; i < (uint32_t)k; ++i) {
                        out_fds[i] = s->fdq[dir][s->mhead[dir]][i];
                    }
                    *out_n = (int)k;
                }
                s->nfd[dir][s->mhead[dir]] = 0;
                s->mhead[dir] = (s->mhead[dir] + 1u) % LX_SP_MSGS;
                s->mcount[dir]--;
                if (msg > s->count[dir]) {
                    msg = s->count[dir];
                }
            }
            n = (len < msg) ? len : msg;
            for (i = 0u; i < n; ++i) {
                buf[i] = s->buf[dir][s->tail[dir]];
                s->tail[dir] = (s->tail[dir] + 1u) % LX_SP_BYTES;
            }
            /* SEQPACKET：消息没读完的部分整条丢弃，绝不留给下一次 read。 */
            for (i = n; i < msg; ++i) {
                s->tail[dir] = (s->tail[dir] + 1u) % LX_SP_BYTES;
            }
            s->count[dir] -= msg;
            ++g_sp_r;
            g_sp_rb += n;
            return (int)n;
        }
        if (s->rd_shut[ep] != 0) {
            return 0;                  /* shutdown(SHUT_RD)：本端不再收 */
        }
        if (s->closed[dir] != 0) {
            return 0;                  /* 对端关了：EOF */
        }
        lx_idle_tick();
    }
}

static int lx_sp_read(int slot, int ep, uint8_t *buf, uint32_t len)
{
    return lx_sp_read_ex(slot, ep, buf, len, (zfile_t *)0, (int *)0);
}

static int lx_sp_write_ex(int slot, int ep, const uint8_t *buf, uint32_t len,
                          const zfile_t *fds, int nfds)
{
    lx_sp_t *s = &g_sps[slot];

    for (;;) {
        if (s->used == 0 || s->closed[ep] != 0) {
            return -32;                /* EPIPE */
        }
        if (s->closed[ep ^ 1] != 0) {
            return -32;                /* 对端已关 */
        }
        if (s->count[ep] < LX_SP_BYTES && s->closed[ep ^ 1] == 0) {
            uint32_t space = LX_SP_BYTES - s->count[ep];
            uint32_t n = (len < space) ? len : space;
            uint32_t i;
            if (s->seqpacket != 0u) {
                /* 一条 sendmsg 就是一条消息：放不下就等，绝不切开放两次。 */
                if (len > LX_SP_BYTES) {
                    return -90;            /* EMSGSIZE */
                }
                if (len > space || s->mcount[ep] >= LX_SP_MSGS) {
                    lx_idle_tick();
                    continue;
                }
                n = len;
            }
            for (i = 0u; i < n; ++i) {
                s->buf[ep][s->head[ep]] = buf[i];
                s->head[ep] = (s->head[ep] + 1u) % LX_SP_BYTES;
            }
            s->count[ep] += n;
            if (s->seqpacket != 0u) {
                uint32_t slot2 = (s->mhead[ep] + s->mcount[ep]) % LX_SP_MSGS;
                s->mlen[ep][slot2] = n;
                /* [N7] fd 快照跟着这条消息一起入队。 */
                if (nfds > LX_SP_MAXFDS) {
                    nfds = LX_SP_MAXFDS;
                }
                s->nfd[ep][slot2] = (int8_t)nfds;
                for (i = 0u; i < (uint32_t)nfds; ++i) {
                    s->fdq[ep][slot2][i] = fds[i];
                }
                s->mcount[ep]++;
            }
            ++g_sp_w;
            g_sp_wb += n;
            return (int)n;
        }
        lx_idle_tick();
    }
}

static int lx_sp_write(int slot, int ep, const uint8_t *buf, uint32_t len)
{
    return lx_sp_write_ex(slot, ep, buf, len, (const zfile_t *)0, 0);
}

/* [N6] sendmsg / recvmsg：Chromium 的 zygote 通信全部走 SOCK_SEQPACKET socketpair，
 * 第一条就是 base::UnixDomainSocket::SendMsg()。以前这里一律 ENOSYS，浏览器当场
 * FATAL "Cannot communicate with zygote"。先把 iovec 收成连续缓冲再交给 lx_sp_*，
 * SCM_RIGHTS（fd 传递）暂不处理 —— 启动阶段的 getSandboxStatus 用不到。 */
static void lx_sp_retain_fd(zfile_t *tab, int fd);

struct lx_iovec {
    void    *iov_base;
    uint64_t iov_len;
};
struct lx_msghdr {
    void           *msg_name;
    uint32_t        msg_namelen;
    uint32_t        pad0;
    struct lx_iovec *msg_iov;
    uint64_t        msg_iovlen;
    void           *msg_control;
    uint64_t        msg_controllen;
    int32_t         msg_flags;
    uint32_t        pad1;
};

static uint64_t linux_sendmsg(uint64_t fd, uint64_t msg_ptr, uint64_t flags)
{
    zfile_t *tab = task_current_fds();
    struct lx_msghdr mh;
    uint8_t buf[LX_PIPE_BYTES + 8u];
    zfile_t cap_fds[LX_SP_MAXFDS];
    uint64_t total = 0u;
    uint32_t i;
    int slot;
    int ep = 0;
    int n;
    int nfds = 0;

    (void)flags;
    if (tab == (zfile_t *)0 ||
        syscall_copy_from_user(msg_ptr, (uint8_t *)(void *)&mh, sizeof(mh)) != 0) {
        return (uint64_t)-14;
    }
    if (mh.msg_iovlen > 16u) {
        return (uint64_t)-22;
    }
    for (i = 0u; i < (uint32_t)mh.msg_iovlen; ++i) {
        struct lx_iovec iov;

        if (syscall_copy_from_user((uint64_t)(uintptr_t)&mh.msg_iov[i],
                                   (uint8_t *)(void *)&iov, sizeof(iov)) != 0) {
            return (uint64_t)-14;
        }
        if (iov.iov_len == 0u) {
            continue;
        }
        if (total + iov.iov_len > (uint64_t)sizeof(buf)) {
            return (uint64_t)-22;
        }
        if (syscall_copy_from_user((uint64_t)(uintptr_t)iov.iov_base,
                                   buf + total, iov.iov_len) != 0) {
            return (uint64_t)-14;
        }
        total += iov.iov_len;
    }
    slot = lx_sp_idx(tab, (int)fd, &ep);
    if (slot < 0) {
        return (uint64_t)-38;          /* 不是 socketpair：维持 ENOSYS */
    }
    /* [N7] SCM_RIGHTS：把 msg_control 里的 fd 号换成 fd 表项快照。
     * x86_64 上 cmsghdr 是 {size_t cmsg_len; int cmsg_level; int cmsg_type;}
     * 共 16 字节，后面紧跟 4 字节的 fd 数组，下一段按 8 字节对齐。 */
    {
        uint64_t coff = 0u;

        while (coff + 16u <= mh.msg_controllen && nfds < LX_SP_MAXFDS) {
            struct { uint64_t len; int32_t level; int32_t type; } ch;
            uint64_t clen;

            if (syscall_copy_from_user((uint64_t)(uintptr_t)((uint8_t *)mh.msg_control + coff),
                                       (uint8_t *)(void *)&ch, sizeof(ch)) != 0) {
                break;
            }
            clen = ch.len;
            if (clen < 16u || coff + clen > mh.msg_controllen || clen > 512u) {
                break;
            }
            if (ch.level == 1 && ch.type == 1) {          /* SOL_SOCKET / SCM_RIGHTS */
                uint32_t k = (uint32_t)((clen - 16u) / 4u);
                uint32_t j;
                for (j = 0u; j < k && nfds < LX_SP_MAXFDS; ++j) {
                    int fdv = -1;
                    uint32_t raw = 0u;

                    if (syscall_copy_from_user((uint64_t)(uintptr_t)
                                                   ((uint8_t *)mh.msg_control + coff + 16u + j * 4u),
                                               (uint8_t *)(void *)&raw, 4u) != 0) {
                        break;
                    }
                    fdv = (int)raw;
                    if (fdv >= 0 && fdv < ZH_MAX_FDS && tab[fdv].used != 0u) {
                        cap_fds[nfds] = tab[fdv];
                        nfds += 1;
                    }
                }
            }
            coff += (clen + 7u) & ~(uint64_t)7u;
        }
    }
    n = lx_sp_write_ex(slot, ep, buf, (uint32_t)total, cap_fds, nfds);
    if (n < 0) {
        return (uint64_t)(int64_t)n;
    }
    return (uint64_t)(uint32_t)n;
}

static uint64_t linux_recvmsg(uint64_t fd, uint64_t msg_ptr, uint64_t flags)
{
    zfile_t *tab = task_current_fds();
    struct lx_msghdr mh;
    uint8_t buf[LX_PIPE_BYTES + 8u];
    zfile_t got_fds[LX_SP_MAXFDS];
    uint64_t cap = 0u;
    uint64_t done = 0u;
    uint32_t i;
    int slot;
    int ep = 0;
    int n;
    int ngot = 0;

    (void)flags;
    if (tab == (zfile_t *)0 ||
        syscall_copy_from_user(msg_ptr, (uint8_t *)(void *)&mh, sizeof(mh)) != 0) {
        return (uint64_t)-14;
    }
    if (mh.msg_iovlen > 16u) {
        return (uint64_t)-22;
    }
    for (i = 0u; i < (uint32_t)mh.msg_iovlen; ++i) {
        struct lx_iovec iov;

        if (syscall_copy_from_user((uint64_t)(uintptr_t)&mh.msg_iov[i],
                                   (uint8_t *)(void *)&iov, sizeof(iov)) != 0) {
            return (uint64_t)-14;
        }
        cap += iov.iov_len;
    }
    if (cap > (uint64_t)sizeof(buf)) {
        cap = (uint64_t)sizeof(buf);
    }
    slot = lx_sp_idx(tab, (int)fd, &ep);
    if (slot < 0) {
        return (uint64_t)-38;
    }
    n = lx_sp_read_ex(slot, ep, buf, (uint32_t)cap, got_fds, &ngot);
    if (n < 0) {
        return (uint64_t)(int64_t)n;
    }
    for (i = 0u; i < (uint32_t)mh.msg_iovlen && done < (uint64_t)n; ++i) {
        struct lx_iovec iov;
        uint64_t take;

        if (syscall_copy_from_user((uint64_t)(uintptr_t)&mh.msg_iov[i],
                                   (uint8_t *)(void *)&iov, sizeof(iov)) != 0) {
            return (uint64_t)-14;
        }
        take = (uint64_t)n - done;
        if (take > iov.iov_len) {
            take = iov.iov_len;
        }
        if (take == 0u) {
            continue;
        }
        if (syscall_copy_to_user((uint64_t)(uintptr_t)iov.iov_base, buf + done,
                                 take) != 0) {
            return (uint64_t)-14;
        }
        done += take;
    }
    mh.msg_flags = 0;
    /* [N7] SCM_RIGHTS：把收下来的 fd 快照在接收方表里分新号，再按 Linux 语义
     * 写回一个 cmsghdr + fd 数组到 msg_control（放不下就一个都不给，并置
     * MSG_CTRUNC(0x20)）。 */
    if (ngot > 0 && mh.msg_control != (void *)0 &&
        mh.msg_controllen >= 16u + (uint64_t)ngot * 4u) {
        uint8_t ctl[16 + LX_SP_MAXFDS * 4];
        int lvl = 1;                    /* SOL_SOCKET */
        int typ = 1;                    /* SCM_RIGHTS */
        uint64_t clen = 16u + (uint64_t)ngot * 4u;
        int k;
        int added = 0;
        uint32_t i2;

        for (i2 = 0u; i2 < 8u; ++i2) {
            ctl[i2] = (uint8_t)(clen >> (8u * i2));
        }
        for (i2 = 0u; i2 < 4u; ++i2) {
            ctl[8u + i2] = (uint8_t)((uint32_t)lvl >> (8u * i2));
            ctl[12u + i2] = (uint8_t)((uint32_t)typ >> (8u * i2));
        }
        for (k = 0; k < ngot; ++k) {
            int nfd = file_alloc_kind(tab, ZH_MAX_FDS, got_fds[k].kind,
                                      got_fds[k].node, got_fds[k].off);
            if (nfd < 0) {
                break;
            }
            tab[nfd].flags = got_fds[k].flags;
            if (got_fds[k].kind == ZH_FD_SP) {
                lx_sp_retain_fd(tab, nfd);
            }
            ctl[16 + k * 4] = (uint8_t)(uint32_t)nfd;
            ctl[17 + k * 4] = (uint8_t)((uint32_t)nfd >> 8);
            ctl[18 + k * 4] = (uint8_t)((uint32_t)nfd >> 16);
            ctl[19 + k * 4] = (uint8_t)((uint32_t)nfd >> 24);
            added += 1;
        }
        if (added > 0) {
            clen = 16u + (uint64_t)added * 4u;
            for (i2 = 0u; i2 < 8u; ++i2) {
                ctl[i2] = (uint8_t)(clen >> (8u * i2));
            }
            mh.msg_controllen = (clen + 7u) & ~(uint64_t)7u;
            (void)syscall_copy_to_user((uint64_t)(uintptr_t)mh.msg_control, ctl,
                                       (clen + 7u) & ~(uint64_t)7u);
            ++g_scm_rx;
        } else {
            mh.msg_controllen = 0u;
        }
    } else {
        mh.msg_controllen = 0u;
        if (ngot > 0) {
            mh.msg_flags = 0x20;        /* MSG_CTRUNC */
        }
    }
    (void)syscall_copy_to_user(msg_ptr, (const uint8_t *)(const void *)&mh,
                               sizeof(mh));
    return (uint64_t)(uint32_t)n;
}

static void lx_sp_close_one(int slot, int ep)
{
    lx_sp_t *s = &g_sps[slot];

    /* [N6] dup / fork 出来的每个副本都算一次引用；只有最后一个引用关掉，
     * 对端才真的看到 EOF。Chromium 会把 socketpair 的一端 dup 给子进程再关原件，
     * 之前一关就 EOF，SandboxIPCHandler 立刻 CHECK 0 != r 崩掉。 */
    if (s->nref[ep] > 1) {
        s->nref[ep] -= 1;
        return;
    }
    s->nref[ep] = 0;
    s->closed[ep] = 1;
    if (s->closed[0] != 0 && s->closed[1] != 0) {
        s->used = 0;
        s->count[0] = 0u;
        s->count[1] = 0u;
        s->rd_shut[0] = 0;
        s->rd_shut[1] = 0;
    }
}

/* [N6] 新 fd 也指向同一个端点：引用计数 +1（dup/dup2/dup3/fcntl(F_DUPFD)）。 */
static void lx_sp_retain_fd(zfile_t *tab, int fd)
{
    int ep = 0;
    int slot = lx_sp_idx(tab, fd, &ep);

    if (slot >= 0 && ep >= 0 && ep <= 1) {
        g_sps[slot].nref[ep] += 1;
    }
}

/* [N6] fork 把整张 fd 表复制给子进程：SP 端点引用数按实际数量重算一遍。
 * 子进程退出时不会走 lx_sp_close_one，靠这个函数在复制时补。 */
void lx_sp_retain_table(void *tabp, int n)
{
    zfile_t *tab = (zfile_t *)tabp;
    int fd;

    if (tab == (zfile_t *)0) {
        return;
    }
    for (fd = 0; fd < n; ++fd) {
        lx_sp_retain_fd(tab, fd);
    }
}

/* [N6] 覆盖/关闭某个 fd 前先放掉它占用的那份端点引用。 */
static void lx_sp_release_fd(zfile_t *tab, int fd)
{
    int ep = 0;
    int slot = lx_sp_idx(tab, fd, &ep);

    if (slot >= 0) {
        lx_sp_close_one(slot, ep);
    }
}

/* [N6] shutdown(2)：Chromium 的 SandboxHostLinux 会在启动末尾 shutdown 那对
 * socketpair（content/browser/sandbox_host_linux.cc:41 的 CHECK），之前只认
 * TCP socket，socketpair 的 fd 直接 EBADF 触发 IMMEDIATE_CRASH。
 * SHUT_WR/SHUT_RDWR 等价于"本端关闭"：对端读到 EOF、本端写 EPIPE。
 * SHUT_RD 只让自己不再收，read 立刻 EOF。 */
static void lx_sp_shutdown(int slot, int ep, int how)
{
    lx_sp_t *s = &g_sps[slot];

    if (how == 0) {                    /* SHUT_RD */
        s->rd_shut[ep] = 1;
    } else if (how == 1) {             /* SHUT_WR */
        s->closed[ep] = 1;
        s->nref[ep] = 0;
    } else {                           /* SHUT_RDWR */
        s->rd_shut[ep] = 1;
        s->closed[ep] = 1;
        s->nref[ep] = 0;
    }
}

/* poll/epoll 的可读可写位。 */
static uint32_t lx_sp_revents(int slot, int ep)
{
    lx_sp_t *s = &g_sps[slot];
    uint32_t rv = 0u;

    if (s->used == 0) {
        return 0x10u;                  /* POLLHUP */
    }
    if (s->count[ep ^ 1] > 0u || s->closed[ep ^ 1] != 0 || s->rd_shut[ep] != 0) {
        rv |= LX_POLLIN;
    }
    if (s->count[ep] < LX_SP_BYTES && s->closed[ep ^ 1] == 0) {
        rv |= LX_POLLOUT;
    }
    return rv;
}

static uint64_t linux_socketpair(uint64_t domain, uint64_t type, uint64_t proto,
                                 uint64_t sv_ptr)
{
    zfile_t *tab = task_current_fds();
    int slot = -1;
    int fd0;
    int fd1;
    int i;
    int base = (int)(type & 0xFu);

    (void)proto;
    if (domain != 1u) {
        return (uint64_t)-97;          /* AF_UNIX = 1；别的域不支持 */
    }
    if (base != 1 && base != 5) {
        return (uint64_t)-94;          /* 只认 SOCK_STREAM(1) / SOCK_SEQPACKET(5) */
    }
    if (tab == (zfile_t *)0 || sv_ptr == 0u || !syscall_user_ptr_ok(sv_ptr, 8u)) {
        return (uint64_t)-14;
    }
    for (i = 0; i < LX_MAX_SP; ++i) {
        if (g_sps[i].used == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return (uint64_t)-24;          /* EMFILE */
    }
    {
        lx_sp_t *s = &g_sps[slot];
        s->used = 1;
        s->closed[0] = 0;
        s->closed[1] = 0;
        s->rd_shut[0] = 0;
        s->rd_shut[1] = 0;
        s->nref[0] = 1;
        s->nref[1] = 1;
        s->head[0] = 0u; s->head[1] = 0u;
        s->tail[0] = 0u; s->tail[1] = 0u;
        s->count[0] = 0u; s->count[1] = 0u;
        s->seqpacket = (uint8_t)((base == 5) ? 1 : 0);
        s->mhead[0] = 0u; s->mhead[1] = 0u;
        s->mcount[0] = 0u; s->mcount[1] = 0u;
    }
    fd0 = file_alloc_kind(tab, ZH_MAX_FDS, ZH_FD_SP, (void *)(uintptr_t)slot, 0u);
    if (fd0 < 0) {
        g_sps[slot].used = 0;
        return (uint64_t)-24;
    }
    fd1 = file_alloc_kind(tab, ZH_MAX_FDS, ZH_FD_SP, (void *)(uintptr_t)slot, 1u);
    if (fd1 < 0) {
        tab[fd0].used = 0u;
        tab[fd0].kind = ZH_FD_FREE;
        g_sps[slot].used = 0;
        return (uint64_t)-24;
    }
    ((int32_t *)(uintptr_t)sv_ptr)[0] = (int32_t)fd0;
    ((int32_t *)(uintptr_t)sv_ptr)[1] = (int32_t)fd1;
    return 0u;
}

static uint64_t linux_pipe2(uint64_t fds_ptr, uint64_t flags)
{
    zfile_t *tab = task_current_fds();
    int slot = -1;
    int rfd = -1;
    int wfd = -1;
    int i;

    (void)flags;
    if (tab == (zfile_t *)0 || fds_ptr == 0u ||
        !syscall_user_ptr_ok(fds_ptr, 8u)) {
        return (uint64_t)-14;
    }
    for (i = 0; i < LX_MAX_PIPE; ++i) {
        if (g_pipes[i].used == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return (uint64_t)-24;
    }
    /* 从 3 起找：zh_OS 的 0/1/2 是控制台/键盘的隐式 fd，不在表里；
     * 被 pipe 抢走后 write(1) 会突然写进管道。真要重定向（Chromium 的 dup2）
     * 走 dup3 复制表项，console 语义自然被覆盖。 */
    for (i = 3; i < ZH_MAX_FDS; ++i) {
        if (tab[i].used == 0u) {
            rfd = i;
            break;
        }
    }
    if (rfd < 0) {
        return (uint64_t)-24;
    }
    for (i = rfd + 1; i < ZH_MAX_FDS; ++i) {
        if (tab[i].used == 0u) {
            wfd = i;
            break;
        }
    }
    if (wfd < 0) {
        return (uint64_t)-24;
    }
    g_pipes[slot].used = 1;
    g_pipes[slot].readers = 1;
    g_pipes[slot].writers = 1;
    g_pipes[slot].head = 0u;
    g_pipes[slot].tail = 0u;
    g_pipes[slot].count = 0u;
    tab[rfd].used = 1u;
    tab[rfd].kind = ZH_FD_PIPE;
    tab[rfd].node = (void *)(uintptr_t)slot;
    tab[rfd].off = 0u;
    tab[wfd].used = 1u;
    tab[wfd].kind = ZH_FD_PIPE;
    tab[wfd].node = (void *)(uintptr_t)slot;
    tab[wfd].off = 1u;
    *(uint32_t *)(uintptr_t)fds_ptr = (uint32_t)rfd;
    *(uint32_t *)(uintptr_t)(fds_ptr + 4u) = (uint32_t)wfd;
    return 0u;
}

/* 给一个 fd 算 poll 语义的 revents（poll / select / epoll 共用）。 */
static uint16_t lx_fd_revents(int fd, uint16_t events)
{
    uint16_t revents = 0u;
    int sid;
    int eid;
    int epid;

    if (fd < 0) {
        return 0u;
    }
    eid = lx_eventfd_idx((uint64_t)(uint32_t)fd);
    if (eid >= 0) {
        if ((events & LX_POLLIN) != 0u && g_efds[eid].count != 0u) {
            revents |= LX_POLLIN;
        }
        if ((events & LX_POLLOUT) != 0u) {
            revents |= LX_POLLOUT;
        }
        return revents;
    }
    {
        int tid = lx_timerfd_idx((uint64_t)(uint32_t)fd);
        if (tid >= 0) {
            lx_timerfd_refresh(tid);
            if ((events & LX_POLLIN) != 0u && g_tfds[tid].expirations != 0u) {
                revents |= LX_POLLIN;
            }
            return revents;
        }
    }
    epid = lx_epoll_idx((uint64_t)(uint32_t)fd);
    if (epid >= 0) {
        if ((events & LX_POLLIN) != 0u && g_epolls[epid].n > 0) {
            revents |= LX_POLLIN;
        }
        return revents;
    }
    {
        zfile_t *tab = task_current_fds();
        int end = 0;
        int slot = lx_pipe_idx(tab, fd, &end);
        if (slot >= 0) {
            lx_pipe_t *p = &g_pipes[slot];
            if (end == 0) {
                if ((events & LX_POLLIN) != 0u &&
                    (p->count > 0u || p->writers == 0)) {
                    revents |= LX_POLLIN;
                }
            } else {
                if ((events & LX_POLLOUT) != 0u &&
                    (p->count < LX_PIPE_BYTES || p->readers == 0)) {
                    revents |= LX_POLLOUT;
                }
            }
            return revents;
        }
        slot = lx_sp_idx(tab, fd, &end);
        if (slot >= 0) {
            return revents | (lx_sp_revents(slot, end) & events);
        }
    }
    sid = lx_sock_id_from_fd((uint64_t)(uint32_t)fd);
    if (sid >= 0) {
        if ((events & LX_POLLIN) != 0u && socket_ready(sid) != 0) {
            revents |= LX_POLLIN;
        }
        if ((events & LX_POLLOUT) != 0u) {
            revents |= LX_POLLOUT;
        }
        return revents;
    }
    if (fd <= 2) {
        if ((events & LX_POLLOUT) != 0u) {
            revents |= LX_POLLOUT;
        }
    } else {
        /* ramfs 文件：当成立即可读/可写 */
        revents |= (uint16_t)(events & (LX_POLLIN | LX_POLLOUT));
    }
    return revents;
}

/* [N6] 空闲看门狗。
 * 为什么不用 sched_tick 的 tick 计数：chrome 卡住的时候实测 IRQ0 并没有在
 * 抬 tick（90 秒里 g_watch_total 连 500 都没到，看门狗一行没打）。所以这里
 * 换成 rdtsc —— 它不需要任何中断，哪怕 PIC 那边 IRQ0 被关了也照样走。
 * 每约 4 秒打一次最近 20 条系统调用，累计 30 秒就把整批任务收掉回 shell。 */
static uint64_t g_idle_tsc0;
static uint64_t g_idle_tsc_last;
static int g_idle_dumps;
static int g_idle_wd_on;

#define LX_TSC_4S   12000000000ull     /* 按 ~3GHz 估，只做量级约束 */
#define LX_TSC_30S  1620000000000ull  /* [N6] 540s：chrome 自身时钟已经跑到 232s，先让它跑够 */

static uint64_t lx_tsc_now(void)
{
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* [N6] 中断卡死自愈。
 * 实测：chrome 跑到某一刻之后，CPU 停在 lx_idle_tick 的 hlt 上，IF=1、PIC 两片
 * 掩码都是 0x00（IRQ 全开），可 rdtsc 显示 8 秒过去 RIP 一动没动、tick 一个没涨。
 * 这种"中断全开却再也进不来"只剩一个解释：PIC 的 in-service 位被卡住了
 * （某次中断处理没发 EOI，同优先级及以下的 IRQ 就全被压住）。
 * 所以每 100ms 检查一次 tick 有没有涨；没涨就给两片 PIC 各补一个 EOI 并重装 PIT。 */
#define LX_TSC_100MS 300000000ull      /* ~100ms @3GHz，只做量级判断 */

static uint64_t g_irq_chk_tsc;
static uint64_t g_irq_chk_tick;
static int g_irq_fix_lines;

static void lx_irq_unstick(void)
{
    uint8_t v = 0x20u;    /* 非特定 EOI */
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"((uint16_t)0x20u));
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"((uint16_t)0xA0u));
    pit_init(100u);       /* 重新装一遍通道 0，防止 PIT 本身被改掉 */
}

void syscall64_idle_watchdog_set(int on)
{
    g_idle_wd_on = (on != 0) ? 1 : 0;
    g_idle_tsc0 = 0u;
    g_idle_tsc_last = 0u;
    g_idle_dumps = 0;
    g_irq_chk_tsc = 0u;
    g_irq_chk_tick = 0u;
    g_irq_fix_lines = 0;
}

/* [N7] 每 4 秒一行的"全任务定格"。
 * 以前这个块藏在 540 秒的杀任务分支里，跑 400 秒的实验永远看不到它 —— 而它恰恰是
 * 唯一能回答"247 秒以后到底谁在等谁"的东西。挪成常态输出，顺带把用户态 RIP 和
 * futex 等待地址一起带上：有了这两列，rcx/rax 里的野指针和"等一个永远不会来的
 * 消息"就能分开看。 */
static void lx_wd_hex(uint64_t v)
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

static void lx_wd_tasks(void)
{
    uint32_t pi;
    /* [N12] [neg] 表挂在 abort 路径上时，遇到"没走到 abort"的那几轮就永远看不到。
     * 改成看门狗第 3 次巡检时无条件打一次，不管最后死在哪一支都能拿到数据。 */
    {
        static uint32_t wd_calls;
        ++wd_calls;
        if (wd_calls == 3u) {
            lx_neg_dump();
        }
    }
    for (pi = 1u; pi < (uint32_t)TASK_MAX; ++pi) {
        const task_t *tt = task_lookup(pi);
        if (tt == (const task_t *)0 || tt->state == TASK_FREE) {
            continue;
        }
        sh_print(SH_PLAIN, "  [wd] pid=");
        sh_print_u32(SH_PLAIN, pi);
        sh_print(SH_PLAIN, " st=");
        sh_print_u32(SH_PLAIN, (uint32_t)tt->state);
        sh_print(SH_PLAIN, " last_nr=");
        sh_print_u32(SH_PLAIN, g_task_last_nr[pi]);
        sh_print(SH_PLAIN, " nrs=");
        sh_print_u32(SH_PLAIN, g_task_nr_count[pi]);
        sh_print(SH_PLAIN, " sw=");
        sh_print_u32(SH_PLAIN, (uint32_t)tt->switches);
        sh_print(SH_PLAIN, " urip=");
        lx_wd_hex((tt->syscall_rip != 0u) ? tt->syscall_rip : tt->dbg_rip);
        if (tt->state == TASK_FUTEX) {
            sh_print(SH_PLAIN, " futex=");
            lx_wd_hex(tt->futex_addr);
        }
        if (tt->state == TASK_DEAD) {
            sh_print(SH_PLAIN, " dead=");
            sh_print_u32(SH_PLAIN, (uint32_t)tt->exit_code);
        }
        sh_newline();
    }
}

/* 等下一个时间片：开中断 + hlt，把 CPU 真正让出去。
 * 纯自旋会把单核跑满，而 Chromium 的 epoll_wait 是常驻的，必须先解决这个。 */
static void lx_idle_tick(void)
{
    if (g_idle_wd_on != 0) {
        uint64_t now = lx_tsc_now();
        if (g_idle_tsc0 == 0u) {
            g_idle_tsc0 = now;
            g_idle_tsc_last = now;
        }
        if (now - g_idle_tsc_last > LX_TSC_4S) {
            g_idle_tsc_last = now;
            ++g_idle_dumps;
            if (g_idle_dumps <= 3) {
                err("idle 4s: last syscalls nr/rip:");
                syscall64_trace_dump();
            }
            lx_wd_tasks();
        }
        if (now - g_idle_tsc0 > LX_TSC_30S) {
            /* [N6] 杀之前把每个任务停在哪个系统调用上打出来：
             * 只剩"两个线程都在等事件"这种状态时，这是唯一能定位的线索。 */
            lx_wd_tasks();
            err("idle watchdog: 90s stuck, killing all tasks");
            task_dbg_take_snapshot();
            task_kill_all();
        }
    }

    /* 中断自愈：不管看门狗开没开都跑，这是整机的保命逻辑 */
    {
        uint64_t now2 = lx_tsc_now();
        if (g_irq_chk_tsc == 0u) {
            g_irq_chk_tsc = now2;
            g_irq_chk_tick = pit_get_ticks();
        }
        if (now2 - g_irq_chk_tsc > LX_TSC_100MS) {
            if (pit_get_ticks() == g_irq_chk_tick) {
                if (g_irq_fix_lines < 6) {
                    ++g_irq_fix_lines;
                    err("irq stuck: 100ms without tick, forcing EOI + pit_init");
                }
                lx_irq_unstick();
            }
            g_irq_chk_tsc = now2;
            g_irq_chk_tick = pit_get_ticks();
        }
    }
    /* [N6] 这里以前是无条件 `sti; hlt`。实测 PIT 停摆时（[pf] 停在 tick=17242
     * 之后再不动，整机 RIP 钉在 lx_idle_tick 的 hlt 上 150 秒），hlt 就再也醒不过来，
     * 上面那段"100ms 没有 tick 就强制 EOI + pit_init"的自愈逻辑根本没机会跑第二次。
     * 改法：只有"上一轮确实涨过 tick"才允许 hlt；否则用 pause 自旋一小会儿就返回，
     * 让调用方转一圈重新进自愈分支。正常情况仍然 hlt 省 CPU。 */
    {
        static uint32_t hlt_last_tick;
        uint32_t tk = pit_get_ticks();
        if (tk != hlt_last_tick) {
            hlt_last_tick = tk;
            __asm__ volatile("sti; hlt" ::: "memory");
        } else {
            int spin;
            __asm__ volatile("sti" ::: "memory");
            for (spin = 0; spin < 4000; ++spin) {
                __asm__ volatile("pause" ::: "memory");
            }
        }
    }
}

/* [N6] 把一个正被 poll 的 fd 归类打出来：pipe 的字节数/读写端计数、
 * eventfd 的计数、socketpair 的槽位。判断"唤醒 fd 一直 r=0"到底是
 * 根本没人写，还是我们 revents 算错。 */
static void lx_dbg_fd_dump(int fd)
{
    zfile_t *tab = task_current_fds();
    int end = 0;
    int slot;

    sh_print(SH_PLAIN, " fd=");
    sh_print_u32(SH_PLAIN, (uint32_t)fd);
    slot = lx_eventfd_idx((uint64_t)(uint32_t)fd);
    if (slot >= 0) {
        sh_print(SH_PLAIN, " ev cnt=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_efds[slot].count);
        return;
    }
    slot = lx_pipe_idx(tab, fd, &end);
    if (slot >= 0) {
        sh_print(SH_PLAIN, (end == 0) ? " pipeR slot=" : " pipeW slot=");
        sh_print_u32(SH_PLAIN, (uint32_t)slot);
        sh_print(SH_PLAIN, " n=");
        sh_print_u32(SH_PLAIN, g_pipes[slot].count);
        sh_print(SH_PLAIN, " rd=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_pipes[slot].readers);
        sh_print(SH_PLAIN, " wr=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_pipes[slot].writers);
        return;
    }
    slot = lx_sp_idx(tab, fd, &end);
    if (slot >= 0) {
        sh_print(SH_PLAIN, (end == 0) ? " spR slot=" : " spW slot=");
        sh_print_u32(SH_PLAIN, (uint32_t)slot);
        return;
    }
    slot = lx_timerfd_idx((uint64_t)(uint32_t)fd);
    if (slot >= 0) {
        sh_print(SH_PLAIN, " tfd exp=");
        sh_print_u32(SH_PLAIN, (uint32_t)g_tfds[slot].expirations);
        return;
    }
    sh_print(SH_PLAIN, " other");
}

static void lx_p16(uint64_t v)
{
    char b[17];
    int i;

    for (i = 0; i < 16; ++i) {
        uint8_t d = (uint8_t)((v >> ((15 - i) * 4)) & 0xFu);
        b[i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
    }
    b[16] = '\0';
    sh_print(SH_PLAIN, "0x");
    sh_print(SH_PLAIN, b);
}

/* [N6] 当前系统调用的 regs：poll 阻塞时用它拿用户态 rsp/rip 去扫栈。 */
static struct regs *g_lx_regs;
static uint32_t g_ustk_prints;

static void lx_dbg_user_stack(uint32_t want)
{
    uint64_t sp;
    uint64_t p;
    uint32_t i;
    uint32_t shown = 0u;

    if (g_lx_regs == (struct regs *)0 || (g_lx_regs->cs & 3u) != 3u) {
        return;
    }
    if (g_ustk_prints >= 4u) {
        return;
    }
    ++g_ustk_prints;
    sp = g_lx_regs->rsp;
    sh_newline();
    sh_print(SH_PLAIN, "  [u] rip=");
    lx_p16(g_lx_regs->rip);
    sh_print(SH_PLAIN, " rsp=");
    lx_p16(sp);
    for (i = 0u; i < 1024u && shown < want; ++i) {
        uint64_t va = sp + (uint64_t)i * 8u;
        vmm_space_t *vsp;
        uint64_t v;

        vsp = vmm_current_space_ptr();
        if (vsp == (vmm_space_t *)0) {
            break;
        }
        if (vmm_probe(vsp, va) == 0u || vmm_probe(vsp, va + 7u) == 0u) {
            continue;
        }
        v = *(volatile uint64_t *)(uintptr_t)va;
        if ((v >= 0x4202c000ull && v <= 0x4c7cc3fcu) ||
            (v >= 0x60000000ull && v <= 0x70000000ull) ||
            (v >= 0x04000000ull && v <= 0x10000000ull)) {
            sh_newline();
            sh_print(SH_PLAIN, "  [u] ");
            lx_p16(v);
            ++shown;
        }
    }
    sh_newline();
}

static uint64_t linux_poll(uint64_t fds, uint64_t nfds, uint64_t timeout_ms)
{
    uint64_t i;
    int infinite = ((int64_t)timeout_ms < 0);
    uint64_t deadline;

    if (nfds == 0u) {
        /* 纯 sleep（poll(NULL,0,ms) / base::Sleep 就走这条）。
         * [N6] 这里原来是个空转的 while(pit_get_ticks()<=wait_end){}，
         * 但系统调用入口已经 cli，PIT 中断根本进不来 → pit_get_ticks 永远不增长
         * → 死循环且 IF=0。chrome 在启动后第一次 Sleep 就卡死在这里，
         * 表现就是不输出、tick 不再走、看门狗一行也打不出来。
         * 必须用 lx_idle_tick()：它 sti; hlt，让出 CPU 又让 tick 继续。 */
        uint64_t wait_end;
        if (infinite) {
            return 0u;
        }
        wait_end = pit_get_ticks() + ((timeout_ms + 9u) / 10u) + 1u;
        while (pit_get_ticks() <= wait_end) {
            lx_idle_tick();
        }
        return 0u;
    }
    if (nfds > 256u) {
        nfds = 256u;
    }
    if (fds == 0u || !syscall_user_ptr_ok(fds, nfds * 8u)) {
        return (uint64_t)-14;          /* EFAULT */
    }
    if (socket_debug_on() != 0) {
        sh_print(SH_PLAIN, "[poll] nfds=");
        sh_print_u32(SH_PLAIN, (uint32_t)nfds);
        sh_print(SH_PLAIN, " timeout_ms=");
        sh_print_u32(SH_PLAIN, (uint32_t)(int64_t)timeout_ms);
        sh_newline();
    }
    /* [N6] 无限等待也要有上限：chrome 的 BrowserMain 用 poll(-1)/epoll_wait(-1)
     * 等事件，我们的 timerfd/socket 事件源还不全，等不到就永远醒不来（现象是
     * 整机停在 lx_idle_tick 的 hlt，shell 永远拿不回来）。给 10 秒上限，
     * 到点返回 0 让上层重新走一遍事件循环。 */
    deadline = infinite ? (pit_get_ticks() + 1000u)
                        : (pit_get_ticks() + ((timeout_ms + 9u) / 10u) + 1u);

    for (;;) {
        int ready = 0;

        {
            static uint32_t dbg_iters = 0u;
            if (socket_debug_on() != 0 && dbg_iters < 40u) {
                uint64_t fl;
                __asm__ volatile("pushfq; pop %0" : "=r"(fl));
                sh_print(SH_PLAIN, "[poll] iter=");
                sh_print_u32(SH_PLAIN, dbg_iters);
                sh_print(SH_PLAIN, " ticks=");
                sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
                sh_print(SH_PLAIN, " deadline=");
                sh_print_u32(SH_PLAIN, (uint32_t)deadline);
                sh_print(SH_PLAIN, " if=");
                sh_print_u32(SH_PLAIN, (uint32_t)((fl & 0x200u) ? 1u : 0u));
                sh_newline();
                ++dbg_iters;
            }
        }

        for (i = 0u; i < nfds; ++i) {
            uint8_t *p = (uint8_t *)(uintptr_t)(fds + i * 8u);
            int fd = *(int *)p;
            uint16_t events = *(uint16_t *)(p + 4u);
            uint16_t revents = lx_fd_revents(fd, events);

            *(uint16_t *)(p + 6u) = revents;
            if (revents != 0u) {
                ready++;
            }
        }
        /* [N6] 一个 poll 干等超过 3 秒还没事件时，把它盯的是哪几个 fd 打出来。
         * 主线程一整轮"clock_gettime + ppoll"地空转、别的线程全在 epoll/futex
         * 上，最可能就是某个唤醒 fd 的 revents 算错了（写有、醒没有）。 */
        {
            static uint32_t wait_dbg;
            static uint64_t wait_t0;
            if (ready == 0 && wait_dbg < 8u) {
                if (wait_t0 == 0u) {
                    wait_t0 = pit_get_ticks();
                } else if (pit_get_ticks() - wait_t0 > 300u) {
                    uint32_t k;
                    wait_t0 = pit_get_ticks();
                    ++wait_dbg;
                    sh_print(SH_PLAIN, "[pwait] nfds=");
                    sh_print_u32(SH_PLAIN, (uint32_t)nfds);
                    sh_print(SH_PLAIN, " inf=");
                    sh_print_u32(SH_PLAIN, (uint32_t)infinite);
                    for (k = 0u; k < nfds && k < 6u; ++k) {
                        uint8_t *pp = (uint8_t *)(uintptr_t)(fds + k * 8u);
                        sh_print(SH_PLAIN, " |");
                        lx_dbg_fd_dump(*(int *)pp);
                        sh_print(SH_PLAIN, " e=");
                        sh_print_u32(SH_PLAIN, (uint32_t)(*(uint16_t *)(pp + 4u)));
                        sh_print(SH_PLAIN, " r=");
                        sh_print_u32(SH_PLAIN, (uint32_t)(*(uint16_t *)(pp + 6u)));
                    }
                    sh_newline();
                    lx_dbg_user_stack(8u);
                }
            } else if (ready != 0) {
                wait_t0 = 0u;
            }
        }
        if (ready > 0) {
            if (socket_debug_on() != 0) {
                sh_print(SH_PLAIN, "[poll] ready=");
                sh_print_u32(SH_PLAIN, (uint32_t)ready);
                sh_newline();
            }
            return (uint64_t)(uint32_t)ready;
        }
        if (infinite) {
            /* [N6] Linux 语义：timeout=-1 的 poll 永远不会返回 0。
             * Chromium SandboxIPCHandler::Run() 第一行就是
             *   CHECK_NE(0, poll(pfds, 2, -1))    // '0' is not a possible return value
             * 之前这里"无限等待给 10 秒上限、到点返回 0"的兜底正好把它打死。
             * 现在真等：没事件就一直让出 CPU，卡死由全局看门狗回收任务。 */
            lx_idle_tick();
            continue;
        }
        if (pit_get_ticks() > deadline) {
            return 0u;
        }
        lx_idle_tick();
    }
}

/* [N5.4c] epoll_create1 / epoll_ctl / epoll_wait / epoll_pwait。
 * Chromium 的 MessageLoop 就是 epoll_wait 常驻，缺它整个浏览器起不来。 */
static uint64_t linux_epoll_create1(uint64_t flags)
{
    int i;

    (void)flags;
    for (i = 0; i < LX_MAX_EPOLL; ++i) {
        if (g_epolls[i].used == 0) {
            g_epolls[i].used = 1;
            g_epolls[i].n = 0;
            return (uint64_t)(LX_EPOLL_FD_BASE + (uint32_t)i);
        }
    }
    err("lx: epoll pool exhausted");
    return (uint64_t)-24;          /* EMFILE */
}

static uint64_t linux_epoll_ctl(uint64_t epfd, uint64_t op, uint64_t fd, uint64_t ev_ptr)
{
    int idx = lx_epoll_idx(epfd);
    lx_epoll_t *ep;
    uint32_t events = 0u;
    uint64_t data = 0u;
    int i;

    if (idx < 0) {
        return (uint64_t)-9;       /* EBADF */
    }
    ep = &g_epolls[idx];
    if (op != 2u && ev_ptr != 0u) {
        if (!syscall_user_ptr_ok(ev_ptr, 12u)) {
            return (uint64_t)-14;
        }
        events = *(uint32_t *)(uintptr_t)ev_ptr;
        data = *(uint64_t *)(uintptr_t)(ev_ptr + 4u);
    }
    for (i = 0; i < ep->n; ++i) {
        if (ep->fd[i] == (int)fd) {
            break;
        }
    }
    if (op == 1u) {                /* ADD */
        ++g_ep_adds;
        if (i == ep->n) {
            if (ep->n >= LX_MAX_EPOLL_ITEMS) {
                return (uint64_t)-28;   /* ENOSPC */
            }
            ep->n++;
        }
        ep->fd[i] = (int)fd;
        ep->ev[i] = events;
        ep->data[i] = data;
        return 0u;
    }
    if (op == 2u) {                /* DEL */
        if (i >= ep->n) {
            return (uint64_t)-2;    /* ENOENT */
        }
        ep->fd[i] = ep->fd[ep->n - 1];
        ep->ev[i] = ep->ev[ep->n - 1];
        ep->data[i] = ep->data[ep->n - 1];
        ep->n--;
        return 0u;
    }
    if (op == 3u) {                /* MOD */
        if (i >= ep->n) {
            return (uint64_t)-2;
        }
        ep->ev[i] = events;
        ep->data[i] = data;
        return 0u;
    }
    return (uint64_t)-22;
}

static uint64_t linux_epoll_wait(uint64_t epfd, uint64_t out, uint64_t maxev,
                                 uint64_t timeout_ms)
{
    int idx = lx_epoll_idx(epfd);
    lx_epoll_t *ep;
    int infinite = ((int64_t)timeout_ms < 0);
    uint64_t deadline;
    uint32_t cap;

    ++g_epoll_enters;

    if (idx < 0) {
        return (uint64_t)-9;
    }
    ep = &g_epolls[idx];
    if (maxev == 0u) {
        return (uint64_t)-22;
    }
    cap = (maxev > 64u) ? 64u : (uint32_t)maxev;
    if (out == 0u || !syscall_user_ptr_ok(out, (uint64_t)cap * 12u)) {
        return (uint64_t)-14;
    }
    /* [N6] 无限等待也要有上限：chrome 的 BrowserMain 用 poll(-1)/epoll_wait(-1)
     * 等事件，我们的 timerfd/socket 事件源还不全，等不到就永远醒不来（现象是
     * 整机停在 lx_idle_tick 的 hlt，shell 永远拿不回来）。给 10 秒上限，
     * 到点返回 0 让上层重新走一遍事件循环。 */
    /* [N6] 无限等待也必须有上限。之前给过 10 秒上限、后来为了凑
     * SandboxIPCHandler 的 CHECK_NE(0, poll(...)) 把它去掉了；但那条限制只该
     * 针对 poll，不该针对 epoll_wait：MessagePump 的 epoll_wait(-1) 返回 0 是
     * 完全合法的"这轮没事件"，回来重跑一遍反而能把漏掉的延迟任务/定时器重新
     * 武装起来。卡死现场里 7 个线程都钉在 epoll_wait(-1) 上，这里给个 2 秒兜底。 */
    deadline = infinite ? (pit_get_ticks() + 200u)
                        : (pit_get_ticks() + ((timeout_ms + 9u) / 10u) + 1u);
    for (;;) {
        int i;
        uint32_t cnt = 0u;

        for (i = 0; i < ep->n; ++i) {
            uint16_t rv = lx_fd_revents(ep->fd[i], (uint16_t)ep->ev[i]);
            if (rv == 0u) {
                continue;
            }
            {
                uint8_t *p = (uint8_t *)(uintptr_t)(out + (uint64_t)cnt * 12u);
                *(uint32_t *)p = (uint32_t)rv;
                *(uint64_t *)(p + 4u) = ep->data[i];
            }
            cnt++;
            if (cnt >= cap) {
                break;
            }
        }
        if (cnt > 0u) {
            ++g_epoll_hits;
            return (uint64_t)cnt;
        }
        if (deadline != 0u && pit_get_ticks() > deadline) {
            ++g_epoll_timeouts;
            return 0u;
        }
        lx_idle_tick();
    }
}

/* [N5.4c] eventfd：写是加计数，读是清零；poll 只在 count != 0 时可读。 */
static uint64_t linux_eventfd2(uint64_t initval, uint64_t flags)
{
    int i;

    (void)flags;
    for (i = 0; i < LX_MAX_EVENTFD; ++i) {
        if (g_efds[i].used == 0) {
            g_efds[i].used = 1;
            g_efds[i].count = initval;
            return (uint64_t)(LX_EVENTFD_FD_BASE + (uint32_t)i);
        }
    }
    err("lx: eventfd pool exhausted");
    return (uint64_t)-24;
}

static int lx_eventfd_read(int idx, uint8_t *buf, uint32_t len)
{
    if (len < 8u) {
        return -22;
    }
    *(uint64_t *)buf = g_efds[idx].count;
    g_efds[idx].count = 0u;
    ++g_evfd_reads;
    return 8;
}

static int lx_eventfd_write(int idx, const uint8_t *buf, uint32_t len)
{
    if (len < 8u) {
        return -22;
    }
    g_efds[idx].count += *(const uint64_t *)buf;
    ++g_evfd_writes;
    g_evfd_bytes += (uint32_t)*(const uint64_t *)buf;
    return 8;
}

/* [N5.4d] timerfd_create / settime / gettime。
 * 时间基是 pit 的 100Hz tick：1 tick = 10ms，所以 nsec 按 10^7 折算。 */
static uint64_t linux_timerfd_create(uint64_t clockid, uint64_t flags)
{
    int i;

    (void)flags;
    if (clockid != 0u && clockid != 1u) {   /* CLOCK_REALTIME / CLOCK_MONOTONIC */
        return (uint64_t)-22;
    }
    for (i = 0; i < LX_MAX_TIMERFD; ++i) {
        if (g_tfds[i].used == 0) {
            g_tfds[i].used = 1;
            g_tfds[i].expire_tick = 0u;
            g_tfds[i].interval_tick = 0u;
            g_tfds[i].expirations = 0u;
            ++g_tfd_creates;
            return (uint64_t)(LX_TIMERFD_FD_BASE + (uint32_t)i);
        }
    }
    return (uint64_t)-24;
}

static uint64_t lx_ns_to_ticks(uint64_t sec, uint64_t nsec)
{
    uint64_t t = sec * 100u + (nsec + 9999999u) / 10000000u;

    return t;
}

/* 往 itimerspec（32 字节：it_interval{sec,nsec} + it_value{sec,nsec}）里填值。 */
static void lx_fill_itimerspec(uint8_t *p, uint64_t interval_tick, uint64_t value_tick)
{
    *(uint64_t *)(p + 0u) = interval_tick / 100u;
    *(uint64_t *)(p + 8u) = (interval_tick % 100u) * 10000000u;
    *(uint64_t *)(p + 16u) = value_tick / 100u;
    *(uint64_t *)(p + 24u) = (value_tick % 100u) * 10000000u;
}

static uint64_t linux_timerfd_settime(uint64_t fd, uint64_t flags,
                                      uint64_t new_ptr, uint64_t old_ptr)
{
    int idx = lx_timerfd_idx(fd);
    lx_timerfd_t *t;
    const uint8_t *np;
    uint64_t now;

    (void)flags;
    if (idx < 0) {
        return (uint64_t)-9;
    }
    if (new_ptr == 0u || !syscall_user_ptr_ok(new_ptr, 32u)) {
        return (uint64_t)-14;
    }
    t = &g_tfds[idx];
    now = pit_get_ticks();
    if (old_ptr != 0u) {
        uint64_t left;
        if (!syscall_user_ptr_ok(old_ptr, 32u)) {
            return (uint64_t)-14;
        }
        lx_timerfd_refresh(idx);
        left = (t->expire_tick > now) ? (t->expire_tick - now) : 0u;
        lx_fill_itimerspec((uint8_t *)(uintptr_t)old_ptr, t->interval_tick, left);
    }
    np = (const uint8_t *)(uintptr_t)new_ptr;
    {
        uint64_t isec = *(const uint64_t *)(np + 0u);
        uint64_t insec = *(const uint64_t *)(np + 8u);
        uint64_t vsec = *(const uint64_t *)(np + 16u);
        uint64_t vnsec = *(const uint64_t *)(np + 24u);
        uint64_t it = lx_ns_to_ticks(isec, insec);
        uint64_t vt = lx_ns_to_ticks(vsec, vnsec);

        t->expirations = 0u;
        t->interval_tick = it;
        if (vt == 0u) {
            t->expire_tick = 0u;
        } else if ((flags & 1u) != 0u) {
            /* [N6] TFD_TIMER_ABSTIME：vt 是"绝对时刻"（和 clock_gettime 同一个
             * 刻度），以前一律当相对量再加上 now，等于把到期点推到 now+绝对时刻，
             * 几个小时才醒 —— 表现就是整机所有线程都睡死、看门狗收尸。
             * libevent / 部分 Chromium 组件就是按 ABSTIME 设的。 */
            t->expire_tick = (vt > now) ? vt : (now + 1u);
        } else {
            if (vt == 0u) {
                vt = 1u;
            }
            t->expire_tick = now + vt;
        }
    }
    return 0u;
}

static uint64_t linux_timerfd_gettime(uint64_t fd, uint64_t cur_ptr)
{
    int idx = lx_timerfd_idx(fd);
    uint64_t now;
    uint64_t left;

    if (idx < 0) {
        return (uint64_t)-9;
    }
    if (cur_ptr == 0u || !syscall_user_ptr_ok(cur_ptr, 32u)) {
        return (uint64_t)-14;
    }
    lx_timerfd_refresh(idx);
    now = pit_get_ticks();
    left = (g_tfds[idx].expire_tick > now) ? (g_tfds[idx].expire_tick - now) : 0u;
    lx_fill_itimerspec((uint8_t *)(uintptr_t)cur_ptr, g_tfds[idx].interval_tick, left);
    return 0u;
}

/* read(timerfd) 会阻塞到有到期计数为止（和 Linux 一样返回 uint64 次数）。 */
static int lx_timerfd_read(int idx, uint8_t *buf, uint32_t len)
{
    lx_timerfd_t *t = &g_tfds[idx];

    if (len < 8u) {
        return -22;
    }
    for (;;) {
        lx_timerfd_refresh(idx);
        if (t->expirations != 0u) {
            uint64_t n = t->expirations;
            t->expirations = 0u;
            *(uint64_t *)buf = n;
            return 8;
        }
        if (t->expire_tick == 0u) {
            return 0;
        }
        lx_idle_tick();
    }
}

/* [N5.4d] 信号：glibc 的 handler 走 Linux rt_sigframe。
 * 内核只存 handler/flags/restorer（task_t 里那张表），帧在 signal.c 的送达点构造；
 * 这里负责 rt_sigaction / rt_sigprocmask / kill / tgkill / sigaltstack / rt_sigreturn。
 * rt_sigreturn 必须按 Linux 的 ucontext+sigcontext 布局解析，glibc 的 __restore_rt
 * 只做 "mov $15,%rax; syscall"，剩下全在这。 */

#define LX_SIG_MAX        64u
#define LX_SA_RESTORER    0x04000000u
#define LX_SA_SIGINFO     0x00000004u
#define LX_SA_ONSTACK     0x08000000u
#define LX_SIG_BLOCK      0u
#define LX_SIG_UNBLOCK    1u
#define LX_SIG_SETMASK    2u

/* rt_sigframe 里 ucontext 的 mcontext（sigcontext）偏移，相对帧起点：
 * 8(pretcode) + 40(uc_flags/uc_link/uc_stack) = 48。 */
#define LX_SC_OFFSET      48u
#define LX_SC_R8          0u
#define LX_SC_R9          8u
#define LX_SC_R10         16u
#define LX_SC_R11         24u
#define LX_SC_R12         32u
#define LX_SC_R13         40u
#define LX_SC_R14         48u
#define LX_SC_R15         56u
#define LX_SC_RDI         64u
#define LX_SC_RSI         72u
#define LX_SC_RBP         80u
#define LX_SC_RBX         88u
#define LX_SC_RDX         96u
#define LX_SC_RAX         104u
#define LX_SC_RCX         112u
#define LX_SC_RSP         120u
#define LX_SC_RIP         128u
#define LX_SC_EFLAGS      136u
#define LX_SC_CS          144u
#define LX_SIGMASK_OFFSET 304u     /* 8 + 40 + 256 */

static uint64_t linux_rt_sigaction(uint64_t sig, uint64_t act, uint64_t oldact,
                                   uint64_t setsize)
{
    task_t *cur = task_current_slot();
    uint32_t s = (uint32_t)sig;

    if (cur == (task_t *)0) {
        return (uint64_t)-1;
    }
    if (s == 0u || setsize != 8u) {
        return (uint64_t)-22;          /* EINVAL */
    }
    /* [N6] 33..64 是实时信号（SIGRTMIN+）。本版没有 RT 队列，但 Chrome 会
     * 给 33/34 装空处理器，回 EINVAL 会让它认为"信号不可用"，所以这段要收下。
     * [N7 修] 但**只能收到 64 为止**。真 Linux 的 _NSIG 是 65，合法信号 1..64，
     * rt_sigaction(65) 必须回 EINVAL。Chromium 在 LaunchProcess 的子进程里
     * 有一段"逐个信号读旧处置再写回默认"的遍历，它的终止条件就是拿到 EINVAL；
     * 我们原来 s >= ZH_SIG_MAX(32) 一律 return 0，等于告诉它"信号号没有上限"，
     * 于是 fork 出来的 zygote 子进程陷在死循环里刷 rt_sigaction（实测 6600 万次、
     * 信号号一路涨过 73），永远走不到 execve，宿主那边就只能报
     * "Did not receive ping from zygote child"。 */
    if (s >= ZH_SIG_MAX) {
        return (s <= 64u) ? 0u : (uint64_t)-22;
    }
    if (oldact != 0u) {
        uint64_t *o;
        if (!syscall_user_ptr_ok(oldact, 32u)) {
            return (uint64_t)-14;
        }
        o = (uint64_t *)(uintptr_t)oldact;
        o[0] = cur->sig_handler[s];
        o[1] = cur->sig_flags[s];
        o[2] = cur->sig_restorer[s];
        o[3] = 0u;
    }
    if (act != 0u) {
        const uint64_t *a;
        if (!syscall_user_ptr_ok(act, 32u)) {
            return (uint64_t)-14;
        }
        a = (const uint64_t *)(uintptr_t)act;
        cur->sig_handler[s] = a[0];
        cur->sig_flags[s] = a[1];
        cur->sig_restorer[s] = a[2];
        if ((a[1] & LX_SA_RESTORER) != 0u && a[2] != 0u) {
            cur->sig_linux_frame = 1u;
        }
    }
    return 0u;
}

static uint64_t linux_rt_sigprocmask(uint64_t how, uint64_t set, uint64_t oldset,
                                     uint64_t setsize)
{
    task_t *cur = task_current_slot();

    if (cur == (task_t *)0) {
        return (uint64_t)-1;
    }
    if (setsize != 8u) {
        return (uint64_t)-22;
    }
    if (oldset != 0u) {
        if (!syscall_user_ptr_ok(oldset, 8u)) {
            return (uint64_t)-14;
        }
        *(uint64_t *)(uintptr_t)oldset =
            (uint64_t)(cur->sig_mask & ((1u << (ZH_SIG_MAX - 1u)) - 1u));
    }
    if (set != 0u) {
        uint64_t v;
        if (!syscall_user_ptr_ok(set, 8u)) {
            return (uint64_t)-14;
        }
        v = *(const uint64_t *)(uintptr_t)set;
        if (how == LX_SIG_BLOCK) {
            cur->sig_mask |= (uint32_t)v;
        } else if (how == LX_SIG_UNBLOCK) {
            cur->sig_mask &= ~(uint32_t)v;
        } else if (how == LX_SIG_SETMASK) {
            cur->sig_mask = (uint32_t)v;
        } else {
            return (uint64_t)-22;
        }
    }
    return 0u;
}

static uint64_t linux_kill(uint64_t pid, uint64_t sig)
{
    int64_t p = (int64_t)pid;

    if (sig >= (uint64_t)ZH_SIG_MAX) {
        return (uint64_t)-22;
    }
    if (p > 0) {
        return (task_signal((uint32_t)p, (uint32_t)sig) == 0) ? 0u : (uint64_t)-3;
    }
    /* pid == 0 / 负值（进程组）：单进程模型里等价于给自己发 */
    return (task_signal(task_current_pid(), (uint32_t)sig) == 0)
               ? 0u : (uint64_t)-3;
}

static uint64_t linux_tgkill(uint64_t tgid, uint64_t tid, uint64_t sig)
{
    (void)tgid;

    if (sig >= (uint64_t)ZH_SIG_MAX) {
        return (uint64_t)-22;
    }
    if (tid == 0u) {
        tid = (uint64_t)task_current_pid();
    }
    return (task_signal((uint32_t)tid, (uint32_t)sig) == 0) ? 0u : (uint64_t)-3;
}

/* stack_t {void *ss_sp; int ss_flags; size_t ss_size;} 在 x86_64 上是 24 字节。 */
static uint64_t linux_sigaltstack(uint64_t ss, uint64_t old_ss)
{
    task_t *cur = task_current_slot();

    if (cur == (task_t *)0) {
        return (uint64_t)-1;
    }
    if (old_ss != 0u) {
        if (!syscall_user_ptr_ok(old_ss, 24u)) {
            return (uint64_t)-14;
        }
        *(uint64_t *)(uintptr_t)(old_ss + 0u) = cur->sigalt_sp;
        *(uint32_t *)(uintptr_t)(old_ss + 8u) = cur->sigalt_flags;
        *(uint64_t *)(uintptr_t)(old_ss + 16u) = cur->sigalt_size;
    }
    if (ss != 0u) {
        if (!syscall_user_ptr_ok(ss, 24u)) {
            return (uint64_t)-14;
        }
        cur->sigalt_sp = *(const uint64_t *)(uintptr_t)(ss + 0u);
        cur->sigalt_flags = *(const uint32_t *)(uintptr_t)(ss + 8u);
        cur->sigalt_size = *(const uint64_t *)(uintptr_t)(ss + 16u);
    }
    return 0u;
}

/* rt_sigreturn：恢复 rip/rsp/rflags 和全部通用寄存器，顺带还原信号屏蔽字。
 * 之后 dispatch 直接返回，让 iretq 把用户现场接回去。 */
static void linux_rt_sigreturn(struct regs *r)
{
    uint8_t *f;
    task_t *cur = task_current_slot();

    if (cur == (task_t *)0 || r == (struct regs *)0) {
        return;
    }
    /* handler 的 ret 已经把 pretcode 弹掉了，进来时 rsp 指向 frame+8；
     * Linux 的 restore_sigcontext 也是按 sp-8 找回帧起点。 */
    if (r->rsp < 8u || !syscall_user_ptr_ok(r->rsp - 8u, 440u)) {
        r->rax = (uint64_t)-14;
        return;
    }
    f = (uint8_t *)(uintptr_t)(r->rsp - 8u);
    r->r8 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R8);
    r->r9 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R9);
    r->r10 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R10);
    r->r11 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R11);
    r->r12 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R12);
    r->r13 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R13);
    r->r14 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R14);
    r->r15 = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_R15);
    r->rdi = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RDI);
    r->rsi = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RSI);
    r->rbp = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RBP);
    r->rbx = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RBX);
    r->rdx = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RDX);
    r->rax = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RAX);
    r->rcx = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RCX);
    r->rsp = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RSP);
    r->rip = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_RIP);
    r->rflags = *(uint64_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_EFLAGS);
    r->cs = (uint64_t)(*(const uint16_t *)(uintptr_t)(f + LX_SC_OFFSET + LX_SC_CS));
    cur->sig_mask = (uint32_t)(*(const uint64_t *)(uintptr_t)(f + LX_SIGMASK_OFFSET) &
                               (uint64_t)0x7FFFFFFFu);
    cur->sig_in_handler = 0u;
    cur->sig_handling = 0u;
    /* syscall64_entry 在 dispatch 返回后会拿 syscall_user_rsp 强写 iret 帧的 rsp
     * （那是 execve 换栈的补丁）。信号恢复的是“被打断那一刻”的 rsp，必须同步过去，
     * 否则 iretq 会落到 frame+8，程序继续在 sigframe 上跑，main 的 canary 立刻被踩。 */
    syscall_user_rsp = r->rsp;
}

/* [N5.5] Chromium 启动前置的一批小 syscall。
 * 这些不是"能跑就行"：glibc 与 Chromium 在启动早期会拿它们的返回值决定路径，
 * 假成功（比如 getrandom 返回 0 字节）会让上层直接崩或者永远阻塞。 */

static uint64_t g_lx_rand_state = 0x9E3779B97F4A7C15ull;

static uint64_t lx_random64(void)
{
    /* 不要用 RDRAND：默认的 qemu64 CPU 没开这个特性，一条指令就把内核 #UD 打死
     * （实测 KERNEL PANIC: Invalid Opcode）。用 RDTSC 当时序熵 + xorshift64*。
     * 不是密码学强度，但足够让 getrandom 每次返回不同的非零字节。 */
    uint32_t lo = 0u;
    uint32_t hi = 0u;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    g_lx_rand_state ^= ((uint64_t)hi << 32) | (uint64_t)lo;
    g_lx_rand_state ^= g_lx_rand_state >> 12;
    g_lx_rand_state ^= g_lx_rand_state << 25;
    g_lx_rand_state ^= g_lx_rand_state >> 27;
    return g_lx_rand_state * 0x2545F4914F6CDD1Dull;
}

static uint64_t linux_getrandom(uint64_t buf, uint64_t len, uint64_t flags)
{
    uint64_t i;

    (void)flags;
    if (buf == 0u || !syscall_user_ptr_ok(buf, len)) {
        return (uint64_t)-14;
    }
    for (i = 0u; i < len; ++i) {
        ((uint8_t *)(uintptr_t)buf)[i] =
            (uint8_t)(lx_random64() >> ((i & 7u) * 8u));
    }
    return len;
}

/* prctl：名字、死亡信号这些先"接受并返回 0"，名字按 Linux 语义能读回。 */
static uint64_t linux_prctl(uint64_t op, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    if (op == 16u) {                    /* PR_GET_NAME */
        char *dst = (char *)(uintptr_t)a2;
        if (dst == (char *)0 || !syscall_user_ptr_ok(a2, 16u)) {
            return (uint64_t)-14;
        }
        dst[0] = 'z'; dst[1] = 'h'; dst[2] = '_'; dst[3] = 'o'; dst[4] = 's';
        dst[5] = '\0';
    }
    return 0u;
}

/*
 * [N5.5 修] prlimit64(302)。之前它被错并进 getrandom 的 case，glibc 的 getrlimit()
 * 拿到的是"写了 3 个随机字节"的返回值，RLIMIT_STACK 变成 3 字节，pthread 的默认栈
 * 就被 clamp 成最小值，栈顶算到 mmap 之外，#PF。这里按 Linux 语义填 struct rlimit64。
 */
static uint64_t linux_prlimit64(uint64_t pid, uint64_t resource,
                                uint64_t new_rl, uint64_t old_rl)
{
    uint64_t cur;
    uint64_t max;
    (void)pid;

    switch (resource) {
    case 3u:                            /* RLIMIT_STACK：8MB，glibc 的默认线程栈靠它 */
        cur = 8ull * 1024ull * 1024ull;
        max = (uint64_t)-1;
        break;
    case 4u:                            /* RLIMIT_CORE */
        cur = 1024ull * 1024ull;
        max = 1024ull * 1024ull;
        break;
    case 7u:                            /* RLIMIT_NOFILE：fd 表就 64 个 */
        cur = 64u;
        max = 64u;
        break;
    case 0u:                            /* RLIMIT_CPU */
    case 1u:                            /* RLIMIT_FSIZE */
    case 5u:                            /* RLIMIT_RSS */
    case 6u:                            /* RLIMIT_NPROC */
    case 8u:                            /* RLIMIT_AS */
        cur = (uint64_t)-1;
        max = (uint64_t)-1;
        break;
    default:
        cur = (uint64_t)-1;
        max = (uint64_t)-1;
        break;
    }

    if (new_rl != 0u && syscall_user_ptr_ok(new_rl, 16u)) {
        /* 接受写入但不真的改：本版所有资源都是固定的。 */
        cur = ((uint64_t *)(uintptr_t)new_rl)[0];
        max = ((uint64_t *)(uintptr_t)new_rl)[1];
    }
    if (old_rl != 0u) {
        if (!syscall_user_ptr_ok(old_rl, 16u)) {
            return (uint64_t)-14;
        }
        ((uint64_t *)(uintptr_t)old_rl)[0] = cur;
        ((uint64_t *)(uintptr_t)old_rl)[1] = max;
    }
    return 0u;
}

/* readlinkat(267)：ramfs 里没有真符号链接；只认 /proc/self/exe 等少数几个，其余 EINVAL。 */
static uint32_t g_rl_probe;     /* [N13] 只打前 16 条失败，带路径 */
static uint64_t linux_readlinkat(uint64_t dirfd, uint64_t path, uint64_t buf, uint64_t size)
{
    const char *target = (const char *)0;
    char q[64];
    uint32_t i;
    uint64_t n;

    (void)dirfd;
    if (path == 0u || buf == 0u || size == 0u ||
        !syscall_user_ptr_ok(buf, size)) {
        return (uint64_t)-14;
    }
    /* 逐字节校验地把路径抓进内核缓冲：用户态字符串可能跨页，也可能在最后一页截断。 */
    for (i = 0u; i < 63u; ++i) {
        if (!syscall_user_ptr_ok(path + i, 1u)) {
            return (uint64_t)-14;
        }
        q[i] = ((const char *)(uintptr_t)path)[i];
        if (q[i] == '\0') {
            break;
        }
    }
    q[63] = '\0';
    /* [N6] chrome 的 headless_shell 启动时会 readlink("/proc/self/exe") 找自己的路径
     * （进程名、崩溃上报、子进程 re-exec 都用它）。以前这里一律 EINVAL，
     * 结果 chrome 拿到空路径，往下走到一条未实现的分支上，最后 #GP(13) 崩在
     * 0x43a624b8。这里给出真实的 argv[0] 路径即可。 */
    if (lx_str_eq(q, "/proc/self/exe") || lx_str_eq(q, "/proc/thread-self/exe") ||
        lx_str_eq(q, "/proc/self/exe/") ) {
        target = "/chrome/chrome-headless-shell";
    } else if (lx_str_eq(q, "/proc/self/cwd") || lx_str_eq(q, "/proc/self/cwd/") ||
               lx_str_eq(q, "/proc/self/root") || lx_str_eq(q, "/proc/self/root/")) {
        /* 内核里所有路径都是绝对的，工作目录就是根。 */
        target = "/";
    }
    if (target == (const char *)0) {
        if (g_rl_probe < 16u) {
            ++g_rl_probe;
            sh_print(SH_PLAIN, "[rl] EINVAL ");
            sh_print(SH_PLAIN, q);
            sh_print(SH_PLAIN, " size=");
            sh_print_u32(SH_PLAIN, (uint32_t)size);
            sh_print(SH_PLAIN, "\n");
        }
        return (uint64_t)-22;   /* 不是符号链接：和 Linux 一致返回 EINVAL */
    }
    n = 0u;
    while (target[n] != '\0' && n < size) {
        ((uint8_t *)(uintptr_t)buf)[n] = (uint8_t)target[n];
        ++n;
    }
    return n;                   /* readlink 不写结尾 0 */
}

/* sched_getaffinity：Chromium 会按 CPU 数开 worker，这里老实报 1 个核。 */
static uint64_t linux_sched_getaffinity(uint64_t pid, uint64_t len, uint64_t mask)
{
    (void)pid;
    if (mask == 0u || len < 8u || !syscall_user_ptr_ok(mask, len)) {
        return (uint64_t)-22;
    }
    {
        uint64_t i;
        for (i = 0u; i < len; ++i) {
            ((uint8_t *)(uintptr_t)mask)[i] = 0u;
        }
    }
    *(uint64_t *)(uintptr_t)mask = 1u;
    return 8u;
}

/* sysinfo：V8/Chromium 用它判断物理内存，totalram 太小会直接拒绝启动。 */
static uint64_t linux_sysinfo(uint64_t p)
{
    uint8_t *s;
    uint64_t total;
    uint32_t i;

    if (p == 0u || !syscall_user_ptr_ok(p, 112u)) {
        return (uint64_t)-14;
    }
    s = (uint8_t *)(uintptr_t)p;
    for (i = 0u; i < 112u; ++i) {
        s[i] = 0u;
    }
    total = phys_total_bytes();
    if (total < (256ull * 1024ull * 1024ull)) {
        total = 256ull * 1024ull * 1024ull;
    }
    *(uint64_t *)(void *)(s + 0u) = pit_get_ticks() / 100u;   /* uptime 秒 */
    *(uint64_t *)(void *)(s + 32u) = total;                   /* totalram */
    *(uint64_t *)(void *)(s + 40u) = total / 2u;              /* freeram */
    *(uint64_t *)(void *)(s + 48u) = 0u;
    *(uint64_t *)(void *)(s + 56u) = 0u;
    *(uint64_t *)(void *)(s + 64u) = 0u;
    *(uint64_t *)(void *)(s + 72u) = 0u;
    *(uint16_t *)(void *)(s + 80u) = (uint16_t)TASK_MAX;      /* procs */
    *(uint32_t *)(void *)(s + 104u) = 1u;                     /* mem_unit */
    return 0u;
}

static uint64_t linux_clock_getres(uint64_t clock_id, uint64_t res)
{
    (void)clock_id;
    if (res != 0u) {
        if (!syscall_user_ptr_ok(res, 16u)) {
            return (uint64_t)-14;
        }
        *(uint64_t *)(uintptr_t)(res + 0u) = 0u;
        *(uint64_t *)(uintptr_t)(res + 8u) = 10000000u;   /* 10ms */
    }
    return 0u;
}

static uint64_t linux_sleep_ticks(uint64_t sec, uint64_t nsec)
{
    uint64_t wait = sec * 100u + (nsec + 9999999u) / 10000000u;
    uint64_t end = pit_get_ticks() + wait;

    while (pit_get_ticks() < end) {
        lx_idle_tick();
    }
    return 0u;
}

static uint64_t linux_nanosleep(uint64_t req, uint64_t rem)
{
    (void)rem;
    if (req == 0u || !syscall_user_ptr_ok(req, 16u)) {
        return (uint64_t)-14;
    }
    return linux_sleep_ticks(*(const uint64_t *)(uintptr_t)(req + 0u),
                             *(const uint64_t *)(uintptr_t)(req + 8u));
}

static uint64_t linux_clock_nanosleep(uint64_t clock_id, uint64_t flags,
                                      uint64_t req, uint64_t rem)
{
    (void)clock_id; (void)rem;
    if (req == 0u || !syscall_user_ptr_ok(req, 16u)) {
        return (uint64_t)-14;
    }
    /* 只有相对时间：TIMER_ABSTIME 的调用在 zh_OS 里还不存在（没有统一的 realtime 起点）。 */
    if ((flags & 1u) != 0u) {
        return 0u;
    }
    return linux_sleep_ticks(*(const uint64_t *)(uintptr_t)(req + 0u),
                             *(const uint64_t *)(uintptr_t)(req + 8u));
}

/* faccessat：只回答"路径在不在"，权限位一律放行（ramfs 没有 uid/gid）。 */
static uint64_t linux_faccessat(uint64_t dirfd, uint64_t path_ptr,
                                uint64_t mode, uint64_t flags)
{
    char path[128];

    (void)dirfd; (void)mode; (void)flags;
    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-14;
    }
    return (ramfs_lookup(path) != (ramfs_node_t *)0) ? 0u : (uint64_t)-2;
}

/* dup3：把 oldfd 的表项复制到 newfd。Chromium 的启动管道全靠它。 */
static uint64_t linux_dup3(uint64_t oldfd, uint64_t newfd, uint64_t flags)
{
    zfile_t *tab = task_current_fds();

    (void)flags;
    if (tab == (zfile_t *)0 || oldfd >= (uint64_t)ZH_MAX_FDS ||
        newfd >= (uint64_t)ZH_MAX_FDS) {
        return (uint64_t)-22;
    }
    if (oldfd == newfd) {
        return (uint64_t)-22;
    }
    if (tab[oldfd].used == 0u) {
        return (uint64_t)-9;
    }
    if (tab[newfd].used != 0u) {
        lx_sp_release_fd(tab, (int)newfd);
    }
    tab[newfd] = tab[oldfd];
    tab[newfd].used = 1u;
    lx_sp_retain_fd(tab, (int)newfd);
    return newfd;
}

/* 这两个开关定义在本文件靠后（网络那一段），先声明再在这里用。 */
static void lx_irq_enable(void);
static void lx_irq_disable(void);

/* ===== [N6] 第二批：Chromium 启动面的语义补齐 =====
 * 这一批不碰地址空间，也不碰文件系统布局，全是"让 glibc / libevent / NSS 拿到的
 * 返回值符合 Linux 语义"。用 user/n6sys.c 一条一条打表验收。 */

/* 单段读：pipe / socket / eventfd / timerfd / 普通文件，按 fd 类型分流。 */
static uint64_t lx_read_one_seg(uint64_t fd, uint64_t buf, uint64_t len)
{
    int end = 0;
    int slot;

    if (buf == 0u || len == 0u) {
        return (uint64_t)-14;
    }
    /* [N6] 伪设备也要能被 readv 读到 */
    {
        void *nd = (void *)0;
        if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, (int)fd, &nd) == ZH_FD_DEV) {
            uint32_t id = (uint32_t)(uintptr_t)nd;
            uint64_t i;
            if (id == ZH_DEV_NULL) {
                return 0u;
            }
            for (i = 0u; i < len; ++i) {
                ((uint8_t *)(uintptr_t)buf)[i] =
                    (id == ZH_DEV_ZERO)
                        ? 0u
                        : (uint8_t)(lx_random64() >> ((i & 7u) * 8u));
            }
            return len;
        }
    }
    slot = lx_pipe_idx(task_current_fds(), (int)fd, &end);
    if (slot >= 0) {
        int n;
        if (end != 0) {
            return (uint64_t)-22;      /* 写端不能读 */
        }
        lx_irq_enable();
        n = lx_pipe_read(slot, (uint8_t *)(uintptr_t)buf, (uint32_t)len);
        lx_irq_disable();
        return (n < 0) ? (uint64_t)(int64_t)n : (uint64_t)(uint32_t)n;
    }
    slot = lx_sp_idx(task_current_fds(), (int)fd, &end);
    if (slot >= 0) {
        int n;
        lx_irq_enable();
        n = lx_sp_read(slot, end, (uint8_t *)(uintptr_t)buf, (uint32_t)len);
        lx_irq_disable();
        return (n < 0) ? (uint64_t)(int64_t)n : (uint64_t)(uint32_t)n;
    }
    {
        int sid = lx_sock_id_from_fd(fd);
        if (sid >= 0) {
            int n;
            lx_irq_enable();
            n = socket_recv(sid, (uint8_t *)(uintptr_t)buf, (uint32_t)len, 1500u);
            lx_irq_disable();
            return (n < 0) ? (uint64_t)-11 : (uint64_t)(uint32_t)n;
        }
    }
    {
        int eid = lx_eventfd_idx(fd);
        if (eid >= 0) {
            return (uint64_t)(uint32_t)lx_eventfd_read(
                eid, (uint8_t *)(uintptr_t)buf, (uint32_t)len);
        }
    }
    {
        int tid = lx_timerfd_idx(fd);
        if (tid >= 0) {
            uint64_t v;
            lx_irq_enable();
            v = (uint64_t)(uint32_t)lx_timerfd_read(
                tid, (uint8_t *)(uintptr_t)buf, (uint32_t)len);
            lx_irq_disable();
            return v;
        }
    }
    {
        int64_t got;
        zfile_t *tab = task_current_fds();
        if (tab == (zfile_t *)0) {
            return (uint64_t)-9;
        }
        got = file_read(tab, ZH_MAX_FDS, (int)fd, (uint8_t *)(uintptr_t)buf, len);
        if (got < 0) {
            return (uint64_t)-9;       /* EBADF：不是可读 fd */
        }
        return (uint64_t)(uint32_t)got;
    }
}

/* readv(19)：Linux 语义是"要么读满第一个能读的段，要么 0 就停"，
 * 中间任何一段失败时把已经读到的字节数返回，而不是报错。 */
static uint64_t linux_readv(uint64_t fd, uint64_t vec, uint64_t cnt)
{
    uint64_t i;
    uint64_t total = 0u;

    if (cnt > 1024u) {
        return (uint64_t)-22;
    }
    if (cnt == 0u) {
        return 0u;
    }
    if (vec == 0u || !syscall_user_ptr_ok(vec, cnt * 16u)) {
        return (uint64_t)-14;
    }
    for (i = 0u; i < cnt; ++i) {
        uint64_t base = *(const uint64_t *)(uintptr_t)(vec + i * 16u);
        uint64_t blen = *(const uint64_t *)(uintptr_t)(vec + i * 16u + 8u);
        uint64_t got;
        if (blen == 0u) {
            continue;
        }
        if (base == 0u || !syscall_user_ptr_ok(base, blen)) {
            return (total != 0u) ? total : (uint64_t)-14;
        }
        got = lx_read_one_seg(fd, base, blen);
        if ((int64_t)got < 0) {
            return (total != 0u) ? total : got;
        }
        total += got;
        if (got == 0u || got < blen) {
            break;                     /* 文件尾或短读：readv 到此为止 */
        }
    }
    return total;
}

/* dup(32)：找最小的空闲 fd 复制一份表项。 */
static uint64_t linux_dup(uint64_t oldfd)
{
    zfile_t *tab = task_current_fds();
    int i;

    if (tab == (zfile_t *)0 || oldfd >= (uint64_t)ZH_MAX_FDS) {
        return (uint64_t)-22;
    }
    if (tab[oldfd].used == 0u) {
        return (uint64_t)-9;
    }
    /* 0/1/2 是隐式控制台，不在 fd 表里；dup 必须从 3 起，否则会把 stdout 抢掉。 */
    for (i = 3; i < ZH_MAX_FDS; ++i) {
        if (tab[i].used == 0u) {
            tab[i] = tab[oldfd];
            tab[i].used = 1u;
            lx_sp_retain_fd(tab, i);
            return (uint64_t)(uint32_t)i;
        }
    }
    return (uint64_t)-24;              /* EMFILE */
}

/* dup2(33)：指定目标 fd，目标已占用时先关掉再覆盖（Linux 语义）。 */
static uint64_t linux_dup2(uint64_t oldfd, uint64_t newfd)
{
    zfile_t *tab = task_current_fds();

    if (tab == (zfile_t *)0 || oldfd >= (uint64_t)ZH_MAX_FDS ||
        newfd >= (uint64_t)ZH_MAX_FDS) {
        return (uint64_t)-22;
    }
    if (tab[oldfd].used == 0u) {
        return (uint64_t)-9;
    }
    if (oldfd == newfd) {
        return newfd;                  /* 合法且不做事 */
    }
    /* 目标位置原来若是 socketpair 端点，先放掉它那份引用 */
    if (tab[newfd].used != 0u) {
        lx_sp_release_fd(tab, (int)newfd);
    }
    tab[newfd] = tab[oldfd];
    tab[newfd].used = 1u;
    lx_sp_retain_fd(tab, (int)newfd);
    return newfd;
}

/* ioctl(16)：Chromium 只关心"这是不是一个 80x25 的终端"和几个查询。
 * 真设备（DRM/evdev）留给 N7，这里一律 ENOTTY。 */
static uint64_t linux_ioctl(uint64_t fd, uint64_t req, uint64_t arg)
{
    zfile_t *tab = task_current_fds();

    if (tab == (zfile_t *)0 || fd >= (uint64_t)ZH_MAX_FDS || tab[fd].used == 0u) {
        return (uint64_t)-9;
    }
    switch (req & 0xFFFFFFFFu) {
    case 0x5413u:                      /* TIOCGWINSZ */
        if (arg != 0u && syscall_user_ptr_ok(arg, 8u)) {
            uint16_t *ws = (uint16_t *)(uintptr_t)arg;
            ws[0] = 25u;                   /* rows */
            ws[1] = 80u;                   /* cols */
            ws[2] = 0u;                    /* xpixel */
            ws[3] = 0u;                    /* ypixel */
            return 0u;
        }
        return (uint64_t)-14;
    case 0x541Bu:                      /* FIONREAD */
        if (arg != 0u && syscall_user_ptr_ok(arg, 4u)) {
            *(uint32_t *)(uintptr_t)arg = 0u;
            return 0u;
        }
        return (uint64_t)-14;
    case 0x540Fu:                      /* TIOCGPGRP */
        if (arg != 0u && syscall_user_ptr_ok(arg, 4u)) {
            *(uint32_t *)(uintptr_t)arg = 0u;
            return 0u;
        }
        return (uint64_t)-14;
    case 0x5401u:                      /* TCGETS */
        if (arg != 0u && syscall_user_ptr_ok(arg, 36u)) {
            uint8_t *p = (uint8_t *)(uintptr_t)arg;
            uint32_t i;
            for (i = 0u; i < 36u; ++i) {
                p[i] = 0u;
            }
            return 0u;
        }
        return (uint64_t)-14;
    case 0x5402u:                      /* TCSETS */
    case 0x5410u:                      /* TIOCSPGRP */
        return 0u;
    default:
        return (uint64_t)-25;          /* ENOTTY */
    }
}

/* fcntl(72)：Chromium 靠 F_DUPFD_CLOEXEC 给子进程传管道，
 * libevent 靠 F_GETFL / F_SETFL 判断阻塞位。 */
static uint64_t linux_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg)
{
    zfile_t *tab = task_current_fds();

    if (tab == (zfile_t *)0 || fd >= (uint64_t)ZH_MAX_FDS) {
        return (uint64_t)-22;
    }
    if (tab[fd].used == 0u) {
        return (uint64_t)-9;
    }
    switch (cmd & 0xFFFFFFFFu) {
    case 0u:                           /* F_DUPFD */
    case 1030u:                        /* F_DUPFD_CLOEXEC（本版没有 exec 时的 fd 清理） */
        {
            int i;
            uint64_t start = arg;
            if (start < 3u) {
                start = 3u;            /* 同样跳过 0/1/2 的隐式控制台 */
            }
            if (start >= (uint64_t)ZH_MAX_FDS) {
                return (uint64_t)-22;
            }
            for (i = (int)start; i < ZH_MAX_FDS; ++i) {
                if (tab[i].used == 0u) {
                    tab[i] = tab[fd];
                    tab[i].used = 1u;
                    lx_sp_retain_fd(tab, i);
                    return (uint64_t)(uint32_t)i;
                }
            }
            return (uint64_t)-24;
        }
    case 1u:                           /* F_GETFD */
        return 0u;                     /* 没有 close-on-exec 位 */
    case 2u:                           /* F_SETFD */
        return 0u;
    case 3u:                           /* F_GETFL */
        /* [N6] 必须回 fd 真实的访问模式：Chrome 建共享内存时会
         * fcntl(fd, F_GETFL) & 3 跟期望值比对，回错了它直接判失败。 */
        if (fd == 1u || fd == 2u) {
            return 1u;                 /* 控制台标准输出：O_WRONLY */
        }
        return (uint64_t)(tab[fd].flags & 3u);
    case 4u:                           /* F_SETFL */
        tab[fd].flags = (tab[fd].flags & 3u) | (uint32_t)(arg & 0x800u);
        return 0u;
    case 5u:                           /* F_GETLK */
        if (arg != 0u && syscall_user_ptr_ok(arg, 16u)) {
            *(int32_t *)(uintptr_t)arg = 2;    /* F_UNLCK，结构前 4 字节 */
            return 0u;
        }
        return (uint64_t)-14;
    case 6u:                           /* F_SETLK */
    case 7u:                           /* F_SETLKW */
        return 0u;
    case 1031u:                        /* F_SETPIPE_SZ */
        return 4096u;
    case 1032u:                        /* F_GETPIPE_SZ */
        return 4096u;
    default:
        return (uint64_t)-22;
    }
}

/* getcwd(79)：ramfs 是扁平命名空间，进程没有"当前目录"概念，
 * 统一回 "/"，长度按 Linux 语义只算 strlen（不含尾 NUL）。 */
static uint64_t linux_getcwd(uint64_t buf, uint64_t size)
{
    if (buf == 0u) {
        return (uint64_t)-14;
    }
    if (size < 2u) {
        return (uint64_t)-34;          /* ERANGE */
    }
    if (!syscall_user_ptr_ok(buf, 2u)) {
        return (uint64_t)-14;
    }
    ((char *)(uintptr_t)buf)[0] = '/';
    ((char *)(uintptr_t)buf)[1] = '\0';
    return 1u;
}

/* statfs(137) / fstatfs(138)：返回一份"看起来像 ext2 的 16MB 盘"。
 * Chromium 只用它算可用磁盘，不给真值也不影响启动。 */
struct lx_statfs {
    int64_t  f_type;
    int64_t  f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
};

static uint64_t linux_statfs_emit(uint64_t out_ptr)
{
    struct lx_statfs st;

    if (out_ptr == 0u || !syscall_user_ptr_ok(out_ptr, sizeof(st))) {
        return (uint64_t)-14;
    }
    st.f_type    = 0xEF53;             /* EXT2_SUPER_MAGIC */
    st.f_bsize   = 4096;
    st.f_blocks  = 4096u;              /* 16MB */
    st.f_bfree   = 2048u;
    st.f_bavail  = 2048u;
    st.f_files   = 1024u;
    st.f_ffree   = 512u;
    st.f_fsid[0] = 0x5A485F53;
    st.f_fsid[1] = 0;
    st.f_namelen = 255;
    st.f_frsize  = 4096;
    st.f_flags   = 0;
    st.f_spare[0] = 0;
    st.f_spare[1] = 0;
    st.f_spare[2] = 0;
    st.f_spare[3] = 0;
    return syscall_copy_to_user(out_ptr, (const uint8_t *)&st, sizeof(st)) == 0
               ? 0u : (uint64_t)-14;
}

static uint64_t linux_statfs(uint64_t path_ptr, uint64_t out_ptr)
{
    char path[128];

    if (syscall_copy_path_from_user(path_ptr, path, (uint32_t)sizeof(path)) != 0) {
        return (uint64_t)-14;
    }
    if (path[0] != '/' || path[1] != '\0') {
        if (ramfs_lookup(path) == (ramfs_node_t *)0) {
            return (uint64_t)-2;
        }
    }
    return linux_statfs_emit(out_ptr);
}

static uint64_t linux_fstatfs(uint64_t fd, uint64_t out_ptr)
{
    zfile_t *tab = task_current_fds();

    if (tab == (zfile_t *)0 || fd >= (uint64_t)ZH_MAX_FDS || tab[fd].used == 0u) {
        return (uint64_t)-9;
    }
    return linux_statfs_emit(out_ptr);
}

/* mincore(27)：只回答"这一页有没有映射"，vec 一位一页。 */
static uint64_t linux_mincore(uint64_t addr, uint64_t len, uint64_t vec)
{
    vmm_space_t *sp = vmm_current_space_ptr();
    uint64_t pages;
    uint64_t i;

    if (sp == (vmm_space_t *)0) {
        return (uint64_t)-14;
    }
    if (addr == 0u || (addr & 0xFFFu) != 0u) {
        return (uint64_t)-22;
    }
    pages = (len + 4095u) / 4096u;
    if (pages == 0u) {
        return 0u;
    }
    if (vec == 0u || !syscall_user_ptr_ok(vec, (pages + 7u) / 8u)) {
        return (uint64_t)-14;
    }
    for (i = 0u; i < pages; ++i) {
        uint8_t *p = (uint8_t *)(uintptr_t)vec;
        if (vmm_probe(sp, addr + i * 4096u) != 0u) {
            p[i >> 3] |= (uint8_t)(1u << (i & 7u));
        } else {
            p[i >> 3] &= (uint8_t)~(1u << (i & 7u));
        }
    }
    return 0u;
}

/* capget / capset：Chromium 启动时查一次"我有没有 CAP_SYS_ADMIN"，
 * 查不到就当普通用户跑；返回空能力集比报错安全。 */
static uint64_t linux_capget(uint64_t hdr, uint64_t data)
{
    if (hdr == 0u || !syscall_user_ptr_ok(hdr, 8u)) {
        return (uint64_t)-14;
    }
    if (*(const uint32_t *)(uintptr_t)hdr != 0x20080522u) {
        return (uint64_t)-22;          /* _LINUX_CAPABILITY_VERSION_3 */
    }
    if (data == 0u) {
        return 0u;
    }
    if (!syscall_user_ptr_ok(data, 24u)) {
        return (uint64_t)-14;
    }
    {
        uint8_t *p = (uint8_t *)(uintptr_t)data;
        uint32_t i;
        for (i = 0u; i < 24u; ++i) {
            p[i] = 0u;                 /* 两个 12 字节的 data 结构全零 */
        }
    }
    return 0u;
}

static uint64_t linux_getppid(void)
{
    task_t *t = task_current_slot();

    if (t == (task_t *)0 || t->parent_pid == 0xFFFFFFFFu) {
        return 0u;
    }
    return (uint64_t)t->parent_pid;
}

/* time(201) / gettimeofday(96)：都用 PIT 100Hz 的 uptime，跟 clock_gettime 同源。 */
static uint64_t linux_time(uint64_t tloc)
{
    uint64_t sec = pit_get_ticks() / 100u;

    if (tloc != 0u) {
        if (!syscall_user_ptr_ok(tloc, 8u)) {
            return (uint64_t)-14;
        }
        *(uint64_t *)(uintptr_t)tloc = sec;
    }
    return sec;
}

static uint64_t linux_gettimeofday(uint64_t tv, uint64_t tz)
{
    int64_t point[2];
    uint64_t ticks = pit_get_ticks();

    (void)tz;
    point[0] = (int64_t)(ticks / 100u);
    point[1] = (int64_t)((ticks % 100u) * 10000u);
    if (tv != 0u && syscall_copy_to_user(tv, (const uint8_t *)point,
                                         sizeof(point)) != 0) {
        return (uint64_t)-14;
    }
    return 0u;
}

/* ppoll：poll + 一个临时屏蔽字。超时按毫秒算，跟 poll 完全同一条路。 */
static uint64_t linux_ppoll(uint64_t fds, uint64_t nfds, uint64_t ts,
                            uint64_t mask, uint64_t setsize)
{
    int64_t ms = -1;

    (void)mask; (void)setsize;
    if (ts != 0u) {
        if (!syscall_user_ptr_ok(ts, 16u)) {
            return (uint64_t)-14;
        }
        ms = (int64_t)(*(const uint64_t *)(uintptr_t)(ts + 0u) * 1000u +
                       *(const uint64_t *)(uintptr_t)(ts + 8u) / 1000000u);
    }
    return linux_poll(fds, nfds, (uint64_t)ms);
}

/* [N5.4b] SYSCALL 的 FMASK 清了 IF（0x44700），所以内核态默认是关中断的：
 * pit_get_ticks() 不推进，任何“等包到/等超时”的忙等都会变成死循环。
 * 网络相关的 syscall 必须临时开中断，让 IRQ0 推进时钟。
 * 返回前 cli 不影响用户态——sysret/iretq 会按帧里的 RFLAGS 把 IF=1 还回去。 */
static void lx_irq_enable(void)
{
    __asm__ volatile("sti" ::: "memory");
}

static void lx_irq_disable(void)
{
    __asm__ volatile("cli" ::: "memory");
}

/* [N5.4b] uname：glibc 的 getaddrinfo 在 2.34+ 里会读 _UTSNAME_DOMAIN_LENGTH，
 * 没有这个调用就直接 EAI_NONAME（实测 unknown syscall: 63 -> rc=-2）。 */
static void put_cstr(char *dst, const char *src, uint32_t cap)
{
    uint32_t i = 0u;

    while (i + 1u < cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

static uint64_t linux_uname(uint64_t buf)
{
    char *u = (char *)(uintptr_t)buf;
    const uint32_t field = 65u;

    if (buf == 0u || !syscall_user_ptr_ok(buf, field * 6u)) {
        return (uint64_t)-14;
    }
    put_cstr(u + field * 0u, "Linux", field);
    put_cstr(u + field * 1u, "zh-os.local", field);
    put_cstr(u + field * 2u, "6.1.0-zhos", field);
    put_cstr(u + field * 3u, "#1 zh_OS N5.4b", field);
    put_cstr(u + field * 4u, "x86_64", field);
    put_cstr(u + field * 5u, "(none)", field);
    return 0u;
}

/* select 的 fd_set 是 1024 位图；这里只做到“任何 socket 可读就算可读”。 */
static uint64_t linux_select(uint64_t nfds, uint64_t readfds, uint64_t writefds,
                             uint64_t exceptfds, uint64_t timeout_ptr)
{
    uint64_t fd;
    uint64_t deadline = 0u;
    int infinite = 1;

    if (nfds > 1024u) {
        nfds = 1024u;
    }
    if (readfds != 0u && !syscall_user_ptr_ok(readfds, (nfds + 7u) / 8u)) {
        return (uint64_t)-14;
    }
    if (writefds != 0u && !syscall_user_ptr_ok(writefds, (nfds + 7u) / 8u)) {
        return (uint64_t)-14;
    }
    if (timeout_ptr != 0u && syscall_user_ptr_ok(timeout_ptr, 16u)) {
        long sec = *(long *)(uintptr_t)timeout_ptr;
        long usec = *(long *)(uintptr_t)(timeout_ptr + 8u);
        if (sec >= 0 && usec >= 0) {
            infinite = 0;
            deadline = pit_get_ticks() + (uint64_t)sec * 100u +
                       (uint64_t)((usec + 9999) / 10000) + 1u;
        }
    }
    for (;;) {
        int ready = 0;

        for (fd = 0u; fd < nfds; ++fd) {
            int sid;
            uint64_t byte = fd / 8u;
            uint8_t bit = (uint8_t)(1u << (fd % 8u));

            if (sid = lx_sock_id_from_fd(fd), sid >= 0) {
                if (readfds != 0u &&
                    (*(uint8_t *)(uintptr_t)(readfds + byte) & bit) != 0u &&
                    socket_ready(sid) != 0) {
                    ready++;
                }
                continue;
            }
            /* 普通文件：可读可写，直接算就绪 */
            if (readfds != 0u &&
                (*(uint8_t *)(uintptr_t)(readfds + byte) & bit) != 0u) {
                ready++;
            }
            if (writefds != 0u &&
                (*(uint8_t *)(uintptr_t)(writefds + byte) & bit) != 0u) {
                ready++;
            }
        }
        if (ready > 0) {
            return (uint64_t)(uint32_t)ready;
        }
        if (!infinite && pit_get_ticks() > deadline) {
            return 0u;
        }
    }
    (void)exceptfds;
}

static uint64_t linux_getsockname(uint64_t fd, uint64_t addr, uint64_t alen_ptr)
{
    int id = lx_sock_id_from_fd(fd);
    zh_sock_t *s;
    uint16_t be;
    void *un = (void *)0;

    /* [N7] AF_UNIX：回一个 family=AF_UNIX、path 全 0 的 sockaddr_un。
     * 长度按 sun_family(2) + 108 报，符合 Linux 的 sizeof(sockaddr_un)。 */
    if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, (int)fd, &un) == ZH_FD_UNIX) {
        uint8_t sa[110];
        uint64_t i;

        if (addr == 0u || alen_ptr == 0u || !syscall_user_ptr_ok(addr, 110u) ||
            !syscall_user_ptr_ok(alen_ptr, 4u)) {
            return (uint64_t)-22;
        }
        for (i = 0u; i < sizeof(sa); ++i) {
            sa[i] = 0u;
        }
        sa[0] = 1u;                    /* AF_UNIX */
        if (syscall_copy_to_user(addr, sa, sizeof(sa)) != 0) {
            return (uint64_t)-14;
        }
        *(uint32_t *)(uintptr_t)alen_ptr = 110u;
        return 0u;
    }
    if (id < 0) {
        return (uint64_t)-9;
    }
    s = socket_at(id);
    if (s == (zh_sock_t *)0 || addr == 0u || alen_ptr == 0u ||
        !syscall_user_ptr_ok(addr, 16u) || !syscall_user_ptr_ok(alen_ptr, 4u)) {
        return (uint64_t)-22;
    }
    *(uint16_t *)(uintptr_t)addr = 2u;                 /* AF_INET */
    be = (uint16_t)((s->port >> 8) | (s->port << 8));
    *(uint16_t *)(uintptr_t)(addr + 2u) = be;
    *(uint8_t *)(uintptr_t)(addr + 4u) = s->ip[0];
    *(uint8_t *)(uintptr_t)(addr + 5u) = s->ip[1];
    *(uint8_t *)(uintptr_t)(addr + 6u) = s->ip[2];
    *(uint8_t *)(uintptr_t)(addr + 7u) = s->ip[3];
    *(uint32_t *)(uintptr_t)alen_ptr = 16u;
    return 0u;
}

static uint64_t linux_getsockopt(uint64_t fd, uint64_t level, uint64_t optname,
                                 uint64_t optval, uint64_t optlen_ptr)
{
    int id;
    int ep = 0;

    /* [N6] socketpair 端点：SO_SNDBUF / SO_RCVBUF 给个合理值，其它 0。 */
    if (lx_sp_idx(task_current_fds(), (int)fd, &ep) >= 0) {
        if (optval != 0u && optlen_ptr != 0u &&
            syscall_user_ptr_ok(optval, 4u) && syscall_user_ptr_ok(optlen_ptr, 4u)) {
            uint32_t want = 0u;
            if (level == 1u && (optname == 7u || optname == 8u)) {
                want = 65536u;
            }
            *(uint32_t *)(uintptr_t)optval = want;
            *(uint32_t *)(uintptr_t)optlen_ptr = 4u;
        }
        return 0u;
    }
    id = lx_sock_id_from_fd(fd);
    if (id < 0) {
        return (uint64_t)-9;
    }
    /* 只认真回答 SO_ERROR：已连接就是 0。其余一律 0，不假装有选项。 */
    if (level == 1u && optname == 4u && optval != 0u &&
        syscall_user_ptr_ok(optval, 4u)) {
        *(uint32_t *)(uintptr_t)optval = 0u;
        if (optlen_ptr != 0u && syscall_user_ptr_ok(optlen_ptr, 4u)) {
            *(uint32_t *)(uintptr_t)optlen_ptr = 4u;
        }
    }
    return 0u;
}

static uint64_t linux_setsockopt(uint64_t fd, uint64_t level, uint64_t optname,
                                 uint64_t optval, uint64_t optlen)
{
    int ep = 0;

    (void)level;
    (void)optname;
    (void)optval;
    (void)optlen;
    /* [N6] socketpair 端点也要能 setsockopt：
     * Chromium 建完 SOCK_SEQPACKET 的 socketpair 会立刻
     *   CHECK_EQ(0, setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, 4))
     * （反汇编 0x4b32f64 附近），之前这里只认 TCP socket，SP fd 直接 EBADF
     * 撞到 0x4b334d4 的 int3，还是不带任何日志的那种死法。 */
    if (lx_sp_idx(task_current_fds(), (int)fd, &ep) >= 0) {
        return 0u;
    }
    if (lx_sock_id_from_fd(fd) < 0) {
        return (uint64_t)-9;
    }
    return 0u;
}

static uint64_t linux_mprotect(uint64_t va, uint64_t len, uint64_t prot)
{
    vmm_space_t *sp = vmm_current_space_ptr();
    uint64_t end;
    uint32_t p;
    {
        lx_mmap_log_t *ml = &g_mmap_log[g_mmap_log_pos % 40u];
        ++g_mmap_log_pos;
        ml->addr = va; ml->len = len; ml->prot = prot; ml->flags = 0xDEADu;
        ml->fd = 0u; ml->off = 0u; ml->ret = 0u; ml->htop = 0u;
    }
    (void)sp;
    /* [N6] mprotect 语义：PROT_NONE 只当"提示"，其它权限必须真生效。
     *
     * 为什么要分两种：chrome / PartitionAlloc 的 decommit 是 mprotect(PROT_NONE)，
     * 我们的页表不真按页区分 R/W，照做的代价是写保护缺页一串、内容还可能丢，
     * 所以这一边继续按"超集"吞掉（页还在、还能写，语义对用户态只会更宽松）。
     *
     * 但 recompose 那半边不能吞：glibc / PartitionAlloc 会先用 PROT_NONE 预留一大段
     * （高区懒映射只登记 VMA、prot=0），随后再 mprotect(PROT_READ|WRITE) 打开子区间。
     * 如果这里什么都不做，VMA 的 prot 永远停在 0，第一次访问就是
     *   [hf miss] cr2=0x1029000f2000 vma=prot0
     * 用户态写一页预留区 -> 缺页 -> vmm_high_fault 看到 prot==0 直接放弃 -> 任务被
     * vector=14 打死。所以高区必须真的把 prot 记到 VMA 上（vmm_high_protect 会
     * 在 VMA 链头插一个覆盖节点，并顺手同步已存在页的 W 位）。 */
    if (prot == 0u) {
        return 0u;
    }
    end = va + len;
    if (len == 0u || end < va || sp == (vmm_space_t *)0) {
        return (uint64_t)-22;
    }
    p = 0u;
    if ((prot & 0x1u) != 0u) {
        p |= VMM_PROT_READ;
    }
    if ((prot & 0x2u) != 0u) {
        p |= VMM_PROT_WRITE;
    }
    if ((prot & 0x4u) != 0u) {
        p |= VMM_PROT_EXEC;
    }
    if (p == 0u) {
        return 0u;
    }
    if (va >= VMM_HIGH_BASE) {
        if (vmm_high_protect(sp, va, len, p) != 0) {
            return (uint64_t)-22;
        }
    }
    /* 低区（用户 arena / 文件 VMA / 堆）继续按超集处理：只记录，不改页表。 */
    return 0u;
}

/* [N5.3] wait4(pid, status, options, rusage)：glibc fork()/waitpid() 的必需项。
 * 返回值是子进程 pid，不是退出码；status 写成 Linux 的 (code << 8)。
 * 阻塞路径由 task.c 的 notify_parent() 在子进程退出时唤醒并写 status。 */
static uint64_t linux_wait4(struct regs *r, int32_t pid, uint64_t status_ptr,
                            uint64_t options, uint64_t rusage)
{
    task_t *cur = task_current_slot();
    int rc;

    (void)rusage;
    if (cur == (task_t *)0) {
        return (uint64_t)-1;
    }
    if (status_ptr != 0u && !syscall_user_ptr_ok(status_ptr, 4u)) {
        return (uint64_t)-1;
    }
    cur->linux_wait_status = status_ptr;
    cur->linux_wait_pid = (pid > 0) ? (uint32_t)pid : 0u;
    cur->linux_wait_active = 1u;

    rc = task_waitpid_current(r, pid, (uint32_t)options);
    cur->linux_wait_active = 0u;
    cur->linux_wait_status = 0u;
    if (rc < 0) {
        return (uint64_t)-1;
    }
    if (rc == 0) {
        return 0u;                  /* WNOHANG：没有可收的状态 */
    }
    if ((rc & ZH_WSTOPPED) != 0) {
        if (status_ptr != 0u) {
            *((uint32_t *)(uintptr_t)status_ptr) =
                (uint32_t)(rc & 0xFF) | 0x7Fu;   /* stopped: sig | 0x7f */
        }
        return (uint64_t)task_last_wait_pid();
    }
    if (status_ptr != 0u) {
        *((uint32_t *)(uintptr_t)status_ptr) = ((uint32_t)rc & 0xFFu) << 8;
    }
    return (uint64_t)task_last_wait_pid();
}

static uint64_t linux_brk(uint64_t new_break)
{
    vmm_space_t *sp = vmm_current_space_ptr();
    if (sp == (vmm_space_t *)0) {
        /* 老路径没有堆区，返回窗口尾部，至少 brk(0) 能自洽。 */
        uint64_t base = task_user_window_current();
        return base + VMM_USER_SPAN;
    }
    return vmm_heap_brk(sp, new_break);
}

/* [N6] 卡死取证用的"当前系统调用"快照。系统调用入口写、出口清。
 * 为什么还要这个：chrome 卡住时 PIT 不响、看门狗一行都打不出来，屏幕上什么都没有；
 * 但 QEMU monitor 可以直接 xp 这几个全局量，读出它最后进的是哪个 syscall。
 * 加 ~0 表示"当前不在任何 syscall 里"（也就是卡在内核别的地方）。 */
uint64_t g_cur_sys_nr = 0xFFFFFFFFFFFFFFFFull;
uint64_t g_cur_sys_rip;
uint64_t g_cur_sys_a;
uint64_t g_cur_sys_b;
uint64_t g_cur_sys_seq;

/* Linux ABI 分发：只覆盖 N1.3 需要的五个号，其余仍回落到 zh_OS 私有号。 */
/* [N9] writev 才是 Chrome 写 stderr 真正走的路。
 * 它把每个 iovec 拆成一次 ZH_SYS_WRITE 丢给 syscall_dispatch，所以
 * linux_write() 里的钩子永远不会响 —— 这就解释了 b45 里"文字打出来了
 * 但钩子没触发"。这里在转交之前扫一遍缓冲区，命中就抓调用栈。
 * 关键字可能跨 iovec，用 19 字节的尾巴带过去。
 * [N13] 这活儿在写路径上，要按块把用户内存再拷一遍，默认不编入。 */
#if ZH_DIAG
/* [N6 b66] 把进程写到 fd 2 的原始字节按 pid 累积起来。
 * 之前一边写一边打，被 shell 自己的输出穿插成一团乱码，
 * 只知道 zygote 在打 LD_DEBUG 的 "search path"，看不到它到底哪一行放弃。
 * 改成退出时一次性倾倒，能拿到 ld.so 最后那几行原文。 */
#define LX_ERRBUF_MAX 8192u
#define LX_ERRBUF_SLOTS 4u
/* [N6 b69] 每个 pid 一份缓冲：zygote 父子是同时在往 stderr 写的，
 * 共用一份的话后写的会把先写的整段清掉，上一批就只剩 111 字节的断言。 */
typedef struct {
    uint32_t pid;
    uint32_t n;
    uint32_t used;
    char buf[LX_ERRBUF_MAX];
} lx_eb_t;
static lx_eb_t g_ebs[LX_ERRBUF_SLOTS];
static uint32_t g_eb_rr;

static lx_eb_t *lx_eb_slot(uint32_t pid, int create)
{
    uint32_t i;

    for (i = 0u; i < LX_ERRBUF_SLOTS; ++i) {
        if (g_ebs[i].used != 0u && g_ebs[i].pid == pid) {
            return &g_ebs[i];
        }
    }
    if (create == 0) {
        return (lx_eb_t *)0;
    }
    for (i = 0u; i < LX_ERRBUF_SLOTS; ++i) {
        if (g_ebs[i].used == 0u) {
            g_ebs[i].used = 1u;
            g_ebs[i].pid = pid;
            g_ebs[i].n = 0u;
            return &g_ebs[i];
        }
    }
    ++g_eb_rr;
    i = g_eb_rr % LX_ERRBUF_SLOTS;
    g_ebs[i].pid = pid;
    g_ebs[i].n = 0u;
    return &g_ebs[i];
}

static void lx_errbuf_add(uint32_t pid, uint64_t base, uint64_t blen)
{
    uint8_t tmp[64];
    uint64_t off = 0u;
    lx_eb_t *e = lx_eb_slot(pid, 1);

    if (e == (lx_eb_t *)0) {
        return;
    }
    while (off < blen && e->n < LX_ERRBUF_MAX) {
        uint32_t n = (uint32_t)(blen - off);
        uint32_t i;

        if (n > (uint32_t)sizeof(tmp)) {
            n = (uint32_t)sizeof(tmp);
        }
        if (syscall_copy_from_user(base + off, tmp, n) != 0) {
            if (e->n + 4u < LX_ERRBUF_MAX) {
                e->buf[e->n++] = (char)0x3c;   /* '<' */
                e->buf[e->n++] = (char)0x21;   /* '!' */
                e->buf[e->n++] = (char)0x3e;   /* '>' */
            }
            return;
        }
        for (i = 0u; i < n && e->n < LX_ERRBUF_MAX; ++i) {
            e->buf[e->n++] = (char)tmp[i];
        }
        off += n;
    }
}

/* 退出码非 0 时把该 pid 的 stderr 打出来（只留最后 3000 字节）。 */
static void lx_errbuf_dump(uint32_t pid)
{
    lx_eb_t *e = lx_eb_slot(pid, 0);
    uint32_t start_n;
    uint32_t i;
    char one[2];

    if (e == (lx_eb_t *)0 || e->n == 0u) {
        return;
    }
    start_n = 0u;
    sh_print(SH_PLAIN, "[err] pid=");
    sh_print_u32(SH_PLAIN, pid);
    sh_print(SH_PLAIN, " bytes=");
    sh_print_u32(SH_PLAIN, e->n);
    sh_print(SH_PLAIN, " >>> ");
    one[1] = 0;
    for (i = start_n; i < e->n; ++i) {
        char c = e->buf[i];

        if (c == '\n') {
            c = '|';
        }
        if (c < 32 || c > 126) {
            c = '.';
        }
        one[0] = c;
        sh_print(SH_PLAIN, one);
    }
    sh_newline();
    e->n = 0u;
}

static void lx_wv_probe(uint64_t base, uint64_t blen, struct regs *r)
{
    static const char key[] = "bad_array_new_length";
    static char carry[19];
    static uint32_t carry_n;
    uint8_t buf[256];
    uint32_t off = 0u;

    if (carry_n >= 20u) {
        carry_n = 0u;
    }
    while (off < (uint32_t)blen) {
        uint32_t n = (uint32_t)blen - off;
        uint32_t i;
        uint32_t tl = 0u;
        char tmp[19 + 256];

        if (n > (uint32_t)sizeof(buf)) {
            n = (uint32_t)sizeof(buf);
        }
        if (syscall_copy_from_user(base + off, buf, n) != 0) {
            return;
        }
        for (i = 0u; i < carry_n; ++i) {
            tmp[tl++] = carry[i];
        }
        for (i = 0u; i < n; ++i) {
            tmp[tl++] = (char)buf[i];
        }
        for (i = 0u; i + 20u <= tl; ++i) {
            uint32_t j = 0u;
            while (j < 20u && tmp[i + j] == key[j]) {
                ++j;
            }
            if (j == 20u) {
                task_abort_backtrace(r);
                return;
            }
        }
        carry_n = (tl < 19u) ? tl : 19u;
        for (i = 0u; i < carry_n; ++i) {
            carry[i] = tmp[tl - carry_n + i];
        }
        off += n;
    }
}
#else
static void lx_errbuf_add(uint32_t pid, uint64_t base, uint64_t blen)
{
    (void)pid;
    (void)base;
    (void)blen;
}

static void lx_errbuf_dump(uint32_t pid)
{
    (void)pid;
}

static void lx_wv_probe(uint64_t base, uint64_t blen, struct regs *r)
{
    (void)base;
    (void)blen;
    (void)r;
}
#endif

static void syscall64_linux_dispatch(struct regs *r)
{
    g_cur_sys_nr = r->rax;
    g_cur_sys_rip = r->rip;
    g_cur_sys_a = r->rdi;
    g_cur_sys_b = r->rsi;
    ++g_cur_sys_seq;
    {
        uint32_t cur = task_current_pid();
        if (cur < (uint32_t)TASK_MAX) {
            g_task_last_nr[cur] = (uint32_t)r->rax;   /* [N6] 看门狗用：每个线程停在哪个号上 */
            ++g_task_nr_count[cur];                   /* [N7] 累计次数：区分"卡住"和"死循环" */
            task_dbg_set_nr((uint64_t)(uint32_t)r->rax);
            task_dbg_set_call((uint64_t)(uint32_t)r->rax, r->rdi, r->rsi);
            task_dbg_set_frame((uint64_t)(uintptr_t)r);
            g_lx_regs = r;
            g_task_nr_ring[cur][g_task_nr_pos[cur] & 7u] = (uint32_t)r->rax;
            g_task_nr_pos[cur] = (g_task_nr_pos[cur] + 1u) & 7u;
            /* [N7] 只在前 40 个系统调用内记录 rt_sigaction 的实参。
             * zygote 子进程实测在死循环里刷 6600 万次 nr=13，只要看它循环的
             * 是不是同一个信号、act 指针是不是一直在变，就能判断是它自己
             * 在遍历信号表还是被我们的返回值顶回去重试。 */
            if (r->rax == 13u && g_task_nr_count[cur] <= 3000u &&
                ((uint32_t)r->rdi == 1u || (uint32_t)r->rdi >= 60u)) {
                sh_print(SH_PLAIN, "  [sa] pid=");
                sh_print_u32(SH_PLAIN, cur);
                sh_print(SH_PLAIN, " n=");
                sh_print_u32(SH_PLAIN, g_task_nr_count[cur]);
                sh_print(SH_PLAIN, " sig=");
                sh_print_u32(SH_PLAIN, (uint32_t)r->rdi);
                sh_print(SH_PLAIN, " sz=");
                sh_print_u32(SH_PLAIN, (uint32_t)r->r10);
                sh_print(SH_PLAIN, " act=");
                sh_print_u32(SH_PLAIN, (uint32_t)r->rsi);
                sh_print(SH_PLAIN, " old=");
                sh_print_u32(SH_PLAIN, (uint32_t)r->rdx);
                sh_newline();
            }
        }
    }

    if (g_lx_trace_on != 0) {
        lx_trace_ent_t *e = &g_lx_trace[g_lx_trace_pos];
        e->nr = r->rax;
        e->rip = r->rip;
        e->a = r->rdi;
        e->b = r->rsi;
        e->c = r->rdx;
        e->ret = 0u;
        g_lx_trace_pos = (g_lx_trace_pos + 1u) % LX_TRACE_MAX;
        if (g_lx_trace_count < LX_TRACE_MAX) {
            ++g_lx_trace_count;        }
    }
    switch (r->rax) {
    case LX_SYS_WRITE:
        /* [N6] 伪设备写：/dev/null、/dev/zero 都"吃掉"数据，返回写入长度；
         * fd 0/1/2 是控制台，照样走 shell 打印。 */
        {
            void *nd = (void *)0;
            if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, (int)r->rdi, &nd) ==
                ZH_FD_DEV) {
                if (r->rsi != 0u && r->rdx != 0u &&
                    !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    if ((int)r->rdi == 2) {
                        sh_print(SH_PLAIN, "  [werr-bad] pid=");
                        sh_print_u32(SH_PLAIN, task_current_pid());
                        sh_print(SH_PLAIN, " base=");
                        lx_wd_hex(r->rsi);
                        sh_print(SH_PLAIN, " len=");
                        sh_print_u32(SH_PLAIN, (uint32_t)r->rdx);
                        sh_newline();
                    }
                    r->rax = (uint64_t)-14;
                    return;
                }
                if ((uint32_t)(uintptr_t)nd != ZH_DEV_CONSOLE) {
                    r->rax = r->rdx;
                    return;
                }
                if ((int)r->rdi == 2) {
                    lx_errbuf_add(task_current_pid(), r->rsi, r->rdx);
                }
                r->rdi = r->rsi;
                r->rsi = r->rdx;
                r->rax = ZH_SYS_WRITE;
                syscall_dispatch(r);
                return;
            }
        }
        /* [N5.5] pipe 写端 */
        {
            int end = 0;
            int slot = lx_pipe_idx(task_current_fds(), (int)r->rdi, &end);
            if (slot >= 0) {
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                if (end == 0) {
                    r->rax = (uint64_t)-22;     /* 读端不能写 */
                    return;
                }
                lx_irq_enable();
                {
                    int n;
                    g_pipe_wr_fd = (uint32_t)r->rdi;
                    n = lx_pipe_write(slot, (const uint8_t *)(uintptr_t)r->rsi,
                                      (uint32_t)r->rdx);
                    r->rax = (n < 0) ? (uint64_t)(int64_t)n : (uint64_t)(uint32_t)n;
                }
                lx_irq_disable();
                return;
            }
        }
        /* [N6] socketpair 端点写 */
        {
            int end = 0;
            int slot = lx_sp_idx(task_current_fds(), (int)r->rdi, &end);
            if (slot >= 0) {
                int n;
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                lx_irq_enable();
                n = lx_sp_write(slot, end, (const uint8_t *)(uintptr_t)r->rsi,
                                (uint32_t)r->rdx);
                lx_irq_disable();
                r->rax = (n < 0) ? (uint64_t)(int64_t)n : (uint64_t)(uint32_t)n;
                return;
            }
        }
        {
            int sid = lx_sock_id_from_fd(r->rdi);
            if (sid >= 0) {
                if (r->rsi == 0u || r->rdx == 0u ||
                    !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                lx_irq_enable();
                r->rax = (uint64_t)(int64_t)socket_send(
                    sid, (const uint8_t *)(uintptr_t)r->rsi, (uint32_t)r->rdx);
                lx_irq_disable();
                return;
            }
        }
        {
            int eid = lx_eventfd_idx(r->rdi);
            if (eid >= 0) {
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, 8u)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                r->rax = (uint64_t)(uint32_t)lx_eventfd_write(
                    eid, (const uint8_t *)(uintptr_t)r->rsi, (uint32_t)r->rdx);
                return;
            }
        }
        if (r->rdi != 1u && r->rdi != 2u) {
            r->rax = linux_write(r->rdi, r->rsi, r->rdx);
            return;
        }
        /* Linux write(fd, buf, len) -> zh_sys_write(buf, len) */
        r->rdi = r->rsi;
        r->rsi = r->rdx;
        r->rax = ZH_SYS_WRITE;
        syscall_dispatch(r);
        return;
    case LX_SYS_READ:
        /* [N6] stdin 直接 EOF，但只针对"fd 0 根本没被打开"这种情况。
         * 坑：chrome 的 fd 表里 0/1/2 是空的，它 open 出来的第一个文件会拿到 fd 0。
         * 上一版不看表项直接把 0 一律当 stdin 返回 0，结果 ld.so 读自己的 .so
         * 也拿到 0 字节，报 "file too short" —— 所以这里必须先查 fd 表。 */
        if (r->rdi == 0u) {
            void *n0 = (void *)0;
            if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, 0, &n0) == ZH_FD_FREE) {
                r->rax = 0u;
                return;
            }
        }
        /* [N6] 伪设备读：/dev/null 回 0，/dev/zero 回全零，/dev/urandom 回随机字节 */
        {
            void *nd = (void *)0;
            if (file_fd_kind(task_current_fds(), ZH_MAX_FDS, (int)r->rdi, &nd) ==
                ZH_FD_DEV) {
                uint32_t id = (uint32_t)(uintptr_t)nd;
                uint64_t len = r->rdx;
                uint64_t i;
                if (r->rsi == 0u || len == 0u ||
                    !syscall_user_ptr_ok(r->rsi, len)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                if (id == ZH_DEV_NULL || id == ZH_DEV_CONSOLE) {
                    r->rax = 0u;
                    return;
                }
                for (i = 0u; i < len; ++i) {
                    ((uint8_t *)(uintptr_t)r->rsi)[i] =
                        (id == ZH_DEV_ZERO)
                            ? 0u
                            : (uint8_t)(lx_random64() >> ((i & 7u) * 8u));
                }
                r->rax = len;
                return;
            }
        }
        /* [N5.5] pipe 读端：有数据就取，没有就睡到下一个 tick 再看 */
        {
            int end = 0;
            int slot = lx_pipe_idx(task_current_fds(), (int)r->rdi, &end);
            if (slot >= 0) {
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                if (end != 0) {
                    r->rax = (uint64_t)-22;     /* 写端不能读 */
                    return;
                }
                lx_irq_enable();
                {
                    int n = lx_pipe_read(slot, (uint8_t *)(uintptr_t)r->rsi,
                                         (uint32_t)r->rdx);
                    r->rax = (n < 0) ? (uint64_t)(int64_t)n : (uint64_t)(uint32_t)n;
                    if (n == 0 && g_rd0_dbg < 16u) {
                        ++g_rd0_dbg;
                        sh_print(SH_PLAIN, "  [rd0 pipe] fd=");
                        sh_print_u32(SH_PLAIN, (uint32_t)r->rdi);
                        sh_print(SH_PLAIN, " slot=");
                        sh_print_u32(SH_PLAIN, (uint32_t)slot);
                        sh_newline();
                    }
                }
                lx_irq_disable();
                return;
            }
        }
        /* [N6] socketpair 端点读：之前只有 readv 的 lx_read_one_seg 接了这条，
         * 而 Chromium 的 SandboxIPCHandler 用的是 read(2)，掉到内核通用读里
         * 拿到 0，被当成 EOF，CHECK 0 != r 直接 IMMEDIATE_CRASH。 */
        {
            int end = 0;
            int slot = lx_sp_idx(task_current_fds(), (int)r->rdi, &end);
            if (slot >= 0) {
                int n;
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                lx_irq_enable();
                n = lx_sp_read(slot, end, (uint8_t *)(uintptr_t)r->rsi,
                               (uint32_t)r->rdx);
                lx_irq_disable();
                r->rax = (n < 0) ? (uint64_t)(int64_t)n : (uint64_t)(uint32_t)n;
                if (n == 0 && g_rd0_dbg < 16u) {
                    ++g_rd0_dbg;
                    sh_print(SH_PLAIN, "  [rd0 sp] fd=");
                    sh_print_u32(SH_PLAIN, (uint32_t)r->rdi);
                    sh_print(SH_PLAIN, " slot=");
                    sh_print_u32(SH_PLAIN, (uint32_t)slot);
                    sh_print(SH_PLAIN, " ep=");
                    sh_print_u32(SH_PLAIN, (uint32_t)end);
                    sh_newline();
                }
                return;
            }
        }
        /* [N5.4a] socket fd 的 read 走 TCP 接收 */
        {
            int sid = lx_sock_id_from_fd(r->rdi);
            if (sid >= 0) {
                int n;
                if (r->rsi == 0u || r->rdx == 0u ||
                    !syscall_user_ptr_ok(r->rsi, r->rdx)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                lx_irq_enable();
                n = socket_recv(sid, (uint8_t *)(uintptr_t)r->rsi,
                                (uint32_t)r->rdx, 1500u);
                r->rax = (n < 0) ? (uint64_t)-11 : (uint64_t)(uint32_t)n;
                lx_irq_disable();
                return;
            }
        }
        {
            int eid = lx_eventfd_idx(r->rdi);
            if (eid >= 0) {
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, 8u)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                r->rax = (uint64_t)(uint32_t)lx_eventfd_read(
                    eid, (uint8_t *)(uintptr_t)r->rsi, (uint32_t)r->rdx);
                return;
            }
        }
        {
            int tid = lx_timerfd_idx(r->rdi);
            if (tid >= 0) {
                if (r->rsi == 0u || !syscall_user_ptr_ok(r->rsi, 8u)) {
                    r->rax = (uint64_t)-14;
                    return;
                }
                lx_irq_enable();
                r->rax = (uint64_t)(uint32_t)lx_timerfd_read(
                    tid, (uint8_t *)(uintptr_t)r->rsi, (uint32_t)r->rdx);
                lx_irq_disable();
                return;
            }
        }
        r->rax = ZH_SYS_READ;
        syscall_dispatch(r);
#if ZH_DIAG
        /* [N6 b65] 读失败要说清楚是哪个 fd：zygote 子进程 exit(127) 之前
         * 最后一次动作就是 read(fd=14) 返回 -1，但不知道 14 是谁。 */
        {
            int64_t rr = (int64_t)r->rax;

            if (rr < 0 && g_rd_fail_lines < 24u) {
                void *nd = (void *)0;
                uint32_t kind = file_fd_kind(task_current_fds(), ZH_MAX_FDS,
                                             (int)r->rdi, &nd);

                ++g_rd_fail_lines;
                sh_print(SH_PLAIN, "  [rd!] t=");
                sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
                sh_print(SH_PLAIN, " fd=");
                sh_print_u32(SH_PLAIN, (uint32_t)r->rdi);
                sh_print(SH_PLAIN, " kind=");
                sh_print_u32(SH_PLAIN, kind);
                sh_print(SH_PLAIN, " len=");
                sh_print_u32(SH_PLAIN, (uint32_t)r->rdx);
                sh_print(SH_PLAIN, " ret=");
                sh_print_u32(SH_PLAIN, (uint32_t)rr);
                if ((kind == ZH_FD_FILE || kind == ZH_FD_DIR) &&
                    nd != (void *)0) {
                    sh_print(SH_PLAIN, " path=");
                    sh_print(SH_PLAIN, ((ramfs_node_t *)nd)->name);
                }
                sh_newline();
            }
        }
#endif
        return;
    case LX_SYS_PREAD64:
        r->rax = linux_pread64(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_WRITEV:
        {
            uint64_t i = 0u;
            uint64_t cnt = r->rdx;
            uint64_t vec = r->rsi;
            /* [N6 b66] fd 必须在进循环前记下来：循环里 r->rdi 会被改成 iovec
             * 的 base 当"写缓冲"，第二次起的 iov 上就再也不是 2 了。 */
            int wv_fd = (int)r->rdi;

            for (i = 0u; i < cnt; ++i) {
                uint64_t base = *((uint64_t *)(uintptr_t)(vec + i * 16u));
                uint64_t blen = *((uint64_t *)(uintptr_t)(vec + i * 16u + 8u));
                if (base == 0u || blen == 0u) {
                    continue;
                }
                lx_wv_probe(base, blen, r);   /* [N9] stderr 真正走的这条路 */
                if (wv_fd == 2) {
                    lx_errbuf_add(task_current_pid(), base, blen);
                }
                r->rdi = base;
                r->rsi = blen;
                r->rax = ZH_SYS_WRITE;
                syscall_dispatch(r);
            }
            r->rax = 0u;
        }
        return;
    case LX_SYS_CLOSE:
        /* [N5.5] pipe 端：引用计数减一，两端都关才释放槽 */
        {
            int end = 0;
            int slot = lx_pipe_idx(task_current_fds(), (int)r->rdi, &end);
            if (slot >= 0) {
                lx_pipe_close_one(slot, end);
                (void)file_close(task_current_fds(), ZH_MAX_FDS, (int)r->rdi);
                r->rax = 0u;
                return;
            }
            slot = lx_sp_idx(task_current_fds(), (int)r->rdi, &end);
            if (slot >= 0) {
                lx_sp_close_one(slot, end);
                (void)file_close(task_current_fds(), ZH_MAX_FDS, (int)r->rdi);
                r->rax = 0u;
                return;
            }
        }
        /* [N5.4a] socket fd 关闭：先断 TCP，再释放 fd 表项 */
        {
            int sid = lx_sock_id_from_fd(r->rdi);
            if (sid >= 0) {
                socket_close(sid);
                (void)file_close(task_current_fds(), ZH_MAX_FDS, (int)r->rdi);
                r->rax = 0u;
                return;
            }
        }
        {
            int eid = lx_eventfd_idx(r->rdi);
            int epid = lx_epoll_idx(r->rdi);
            int tid = lx_timerfd_idx(r->rdi);
            if (eid >= 0) {
                g_efds[eid].used = 0;
                g_efds[eid].count = 0u;
                r->rax = 0u;
                return;
            }
            if (epid >= 0) {
                g_epolls[epid].used = 0;
                g_epolls[epid].n = 0;
                r->rax = 0u;
                return;
            }
            if (tid >= 0) {
                g_tfds[tid].used = 0;
                g_tfds[tid].expire_tick = 0u;
                g_tfds[tid].expirations = 0u;
                r->rax = 0u;
                return;
            }
        }
        r->rax = ZH_SYS_CLOSE;
        syscall_dispatch(r);
        return;
    /* [N5.4a] BSD socket */
    case LX_SYS_SOCKET:
        r->rax = linux_socket(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_CONNECT:
        lx_irq_enable();
        r->rax = linux_connect(r->rdi, r->rsi, r->rdx);
        lx_irq_disable();
        return;
    case LX_SYS_SENDTO:
        lx_irq_enable();
        r->rax = linux_sendto(r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9);
        lx_irq_disable();
        return;
    case LX_SYS_RECVFROM:
        lx_irq_enable();
        r->rax = linux_recvfrom(r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9);
        lx_irq_disable();
        return;
    case LX_SYS_SHUTDOWN:
        r->rax = linux_shutdown(r->rdi, r->rsi);
        return;
    case LX_SYS_GETSOCKNAME:
    case LX_SYS_GETPEERNAME:
        r->rax = linux_getsockname(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_SETSOCKOPT:
        r->rax = linux_setsockopt(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
        return;
    case LX_SYS_GETSOCKOPT:
        r->rax = linux_getsockopt(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
        return;
    case LX_SYS_BIND:
        r->rax = linux_bind(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_LISTEN:
    case LX_SYS_ACCEPT:
        r->rax = (uint64_t)-95;        /* EOPNOTSUPP：本版不做服务端 */
        return;
    case LX_SYS_SOCKETPAIR:
        r->rax = linux_socketpair(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_EPOLL_CREATE1:
        r->rax = linux_epoll_create1(r->rdi);
        return;
    case LX_SYS_EPOLL_CTL:
        r->rax = linux_epoll_ctl(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_EPOLL_WAIT:
    case LX_SYS_EPOLL_PWAIT:
        lx_irq_enable();
        r->rax = linux_epoll_wait(r->rdi, r->rsi, r->rdx, r->r10);
        lx_irq_disable();
        return;
    case LX_SYS_EVENTFD2:
        r->rax = linux_eventfd2(r->rdi, r->rsi);
        return;
    case LX_SYS_TIMERFD_CREATE:
        r->rax = linux_timerfd_create(r->rdi, r->rsi);
        return;
    case LX_SYS_TIMERFD_SETTIME:
        r->rax = linux_timerfd_settime(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_TIMERFD_GETTIME:
        r->rax = linux_timerfd_gettime(r->rdi, r->rsi);
        return;
    case LX_SYS_POLL:
        lx_irq_enable();
        r->rax = linux_poll(r->rdi, r->rsi, r->rdx);
        lx_irq_disable();
        return;
    case LX_SYS_SELECT:
        lx_irq_enable();
        r->rax = linux_select(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
        lx_irq_disable();
        return;
    case LX_SYS_UNAME:
        r->rax = linux_uname(r->rdi);
        return;
    case LX_SYS_GETUID:
    case LX_SYS_GETEUID:
        r->rax = 0u;                   /* root */
        return;
    case LX_SYS_GETGID:
    case LX_SYS_GETEGID:
        r->rax = 0u;                   /* root 组 */
        return;
    case LX_SYS_SENDMSG:
        r->rax = linux_sendmsg(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_RECVMSG:
        r->rax = linux_recvmsg(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_LSEEK:
        r->rax = linux_lseek(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_OPENAT:
        r->rax = linux_openat(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case 4u:   /* stat */
    case 6u:   /* lstat */
        r->rax = linux_stat_path(r->rdi, r->rsi);
        return;
    case 5u:   /* fstat */
        r->rax = linux_fstat_fd(r->rdi, r->rsi);
        return;
    case LX_SYS_STATX:
        r->rax = linux_statx(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
        return;
    case LX_SYS_NEWFSTATAT:
        r->rax = linux_newfstatat(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_GETDENTS64:
        r->rax = linux_getdents64(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_MEMFD_CREATE:
        r->rax = linux_memfd_create(r->rdi, r->rsi);
        return;
    case LX_SYS_GETPID:
        r->rax = ZH_SYS_GETPID;
        syscall_dispatch(r);
        return;
    case LX_SYS_MMAP:
        r->rax = linux_mmap(r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9);
        return;
    case LX_SYS_MPROTECT:
        r->rax = linux_mprotect(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_MUNMAP:
        r->rax = linux_munmap(r->rdi, r->rsi);
        return;
    case LX_SYS_BRK:
        r->rax = linux_brk(r->rdi);
        return;
    case LX_SYS_CLONE3:
        /* glibc 2.34+ 先试 clone3；明确 ENOSYS 才会回退到老 clone。 */
        r->rax = (uint64_t)-38;
        return;
    case LX_SYS_SCHED_YIELD:
        r->rax = 0u;
        return;
    case LX_SYS_MADVISE:
        /* glibc 线程栈会 madvise；当前页表没有回收语义，接受即可。 */
        r->rax = 0u;
        return;
    case LX_SYS_CLONE:
        /* Linux clone(flags, stack, ptid, ctid, tls) */
        r->rax = (uint64_t)(int64_t)task_clone_current(
            r, r->rdi, r->rsi, r->r8, r->r10);
        return;
    case LX_SYS_WAIT4:
        r->rax = linux_wait4(r, (int32_t)(int64_t)r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_EXECVE:
        r->rax = linux_execve(r, r->rdi, r->rsi, r->rdx);
        return;
    case 87u:                       /* unlink */
        r->rax = linux_unlink_path(r->rdi);
        return;
    case 263u:                      /* unlinkat(dirfd, path, flags) */
        r->rax = linux_unlink_path(r->rsi);
        return;
    case LX_SYS_FUTEX: {
        /* futex(uaddr, op, val, timeout, uaddr2, val3) */
        const uint64_t op = r->rsi & 0x7Fu;
        if (op == 0u || op == 9u) {      /* FUTEX_WAIT / FUTEX_WAIT_BITSET */
            ++g_futex_waits;
            lx_fx_note("W", r->rdi, (uint32_t)r->rdx);
            /* WAIT 的 timeout 是相对；WAIT_BITSET 的相对/绝对由 CLOCK_REALTIME
             * 标志位决定，这里按 Linux 默认（CLOCK_MONOTONIC 绝对）处理。 */
            r->rax = (uint64_t)(int64_t)task_futex_wait_current(
                r, r->rdi, r->rdx, r->r10, (uint32_t)(op == 9u), (uint32_t)r->r9);
        } else if (op == 1u || op == 10u) { /* FUTEX_WAKE / FUTEX_WAKE_BITSET */
            ++g_futex_wakes;
            lx_fx_note("K", r->rdi, (uint32_t)r->rdx);
            r->rax = (uint64_t)task_futex_wake_bits(r->rdi, (uint32_t)r->rdx,
                                                    (uint32_t)r->r9);
        } else if (op == 3u) {          /* FUTEX_REQUEUE(uaddr,3,nr_wake,val2,nr_requeue) */
            lx_fx_note("Q", r->rdi, (uint32_t)r->rdx);
            r->rax = (uint64_t)task_futex_requeue(r->rdi, (uint32_t)r->rdx,
                                                  r->r8, (uint32_t)r->r10);
        } else if (op == 4u) {          /* FUTEX_CMP_REQUEUE：先比对 uaddr 的值 */
            lx_fx_note("C", r->rdi, (uint32_t)r->rdx);

            if (syscall_user_ptr_ok(r->rdi, 4u) &&
                *(volatile uint32_t *)(uintptr_t)r->rdi != (uint32_t)r->rdx) {
                r->rax = (uint64_t)(int64_t)-11;   /* EAGAIN */
            } else {
                r->rax = (uint64_t)task_futex_requeue(r->rdi, (uint32_t)r->r10,
                                                      r->r8, (uint32_t)r->r9);
            }
        } else {
            /* [N6] 未知的 futex 操作（PI/REQUEUE 等）一律当成功：
             * 返回 -1 会被 glibc 当成 EPERM，紧接着
             * "The futex facility returned an unexpected error code." 直接 abort。 */
            r->rax = 0u;
        }
        return;
    }
    case LX_SYS_RT_SIGACTION:
        r->rax = linux_rt_sigaction(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_RT_SIGPROCMASK:
        r->rax = linux_rt_sigprocmask(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_RT_SIGRETURN:
        linux_rt_sigreturn(r);
        return;
    case LX_SYS_KILL:
        r->rax = linux_kill(r->rdi, r->rsi);
        return;
    case LX_SYS_SIGALTSTACK:
        r->rax = linux_sigaltstack(r->rdi, r->rsi);
        return;
    case LX_SYS_GETTID:
        r->rax = task_current_pid();
        return;
    case LX_SYS_SETPRIORITY:
        /* [N6] setpriority(which, who, prio)：单核无调度优先级可言，报成成功。
         * 之前掉进 default -> 打 "unknown syscall: 141" 并可能改变调用方状态。 */
        r->rax = 0u;
        return;
    case LX_SYS_TGKILL:
        r->rax = linux_tgkill(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_ARCH_PRCTL:
        r->rax = (uint64_t)(int64_t)task_arch_prctl_current(r, r->rdi, r->rsi);
        return;
    case LX_SYS_SET_TID_ADDRESS:
        /* glibc 启动会把 clear_child_tid 放这里；本版不实现 futex 唤醒，先返回 tid。 */
        r->rax = task_current_pid();
        return;
    case LX_SYS_SET_ROBUST_LIST:
        /* robust futex 链表：单线程程序暂时不需要，返回 0 表示接受。 */
        r->rax = 0u;
        return;
    case LX_SYS_CLOCK_GETTIME:
        r->rax = linux_clock_gettime(r->rdi, r->rsi);
        return;
    case LX_SYS_READLINK:
        r->rax = linux_readlinkat(LX_AT_FDCWD, r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_READLINKAT:
        r->rax = linux_readlinkat(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_PRLIMIT64:
        r->rax = linux_prlimit64(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_GETRANDOM:
        r->rax = linux_getrandom(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_PRCTL:
        r->rax = linux_prctl(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
        return;
    case LX_SYS_SYSINFO:
        r->rax = linux_sysinfo(r->rdi);
        return;
    case LX_SYS_SCHED_GETAFFINITY:
    case LX_SYS_SCHED_SETAFFINITY:
        r->rax = (r->rax == LX_SYS_SCHED_SETAFFINITY)
                     ? 0u
                     : linux_sched_getaffinity(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_CLOCK_GETRES:
        r->rax = linux_clock_getres(r->rdi, r->rsi);
        return;
    case LX_SYS_NANOSLEEP:
        lx_irq_enable();
        r->rax = linux_nanosleep(r->rdi, r->rsi);
        lx_irq_disable();
        return;
    case LX_SYS_CLOCK_NANOSLEEP:
        lx_irq_enable();
        r->rax = linux_clock_nanosleep(r->rdi, r->rsi, r->rdx, r->r10);
        lx_irq_disable();
        return;
    case 21u:                    /* access(path, mode)：glibc 的 __access 走这条 */
        r->rax = linux_faccessat((uint64_t)LX_AT_FDCWD, r->rdi, r->rsi, 0u);
        return;
    case LX_SYS_FACCESSAT:
    case LX_SYS_FACCESSAT2:
        /* glibc 2.35 先试 faccessat2(439)，没实现才回退 faccessat(269)。直接两条都接。 */
        r->rax = linux_faccessat(r->rdi, r->rsi, r->rdx, r->r10);
        return;
    case LX_SYS_DUP3:
        r->rax = linux_dup3(r->rdi, r->rsi, r->rdx);
        return;

    /* ===== [N6] 第二批 Chromium 启动面 ===== */
    case LX_SYS_READV:
        r->rax = linux_readv(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_DUP:
        r->rax = linux_dup(r->rdi);
        return;
    case LX_SYS_DUP2:
        r->rax = linux_dup2(r->rdi, r->rsi);
        return;
    case LX_SYS_IOCTL:
        r->rax = linux_ioctl(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_FCNTL:
        r->rax = linux_fcntl(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_GETCWD:
        r->rax = linux_getcwd(r->rdi, r->rsi);
        return;
    case LX_SYS_STATFS:
        r->rax = linux_statfs(r->rdi, r->rsi);
        return;
    case LX_SYS_FSTATFS:
        r->rax = linux_fstatfs(r->rdi, r->rsi);
        return;
    case LX_SYS_MINCORE:
        r->rax = linux_mincore(r->rdi, r->rsi, r->rdx);
        return;
    case LX_SYS_MSYNC:
        r->rax = 0u;                   /* 没有回写盘的文件页 */
        return;
    case LX_SYS_FLOCK:
        r->rax = 0u;                   /* 本版不加锁 */
        return;
    case LX_SYS_MEMBARRIER:
        r->rax = 0u;                   /* x86 的 cmpxchg 自带全部屏障 */
        return;
    case LX_SYS_MREMAP:
        r->rax = (uint64_t)-38;        /* ENOSYS：glibc realloc 会退回 malloc+copy */
        return;
    case LX_SYS_CAPGET:
        r->rax = linux_capget(r->rdi, r->rsi);
        return;
    case LX_SYS_CAPSET:
        r->rax = 0u;                   /* 能力集本来就不存在，改它等于成功 */
        return;
    case LX_SYS_GETPPID:
        r->rax = linux_getppid();
        return;
    case LX_SYS_GETRLIMIT:
        r->rax = linux_prlimit64(0u, r->rdi, 0u, r->rsi);
        return;
    case LX_SYS_SETRLIMIT:
        r->rax = linux_prlimit64(0u, r->rdi, r->rsi, 0u);
        return;
    case LX_SYS_SCHED_GETPARAM:
        if (r->rsi != 0u && syscall_user_ptr_ok(r->rsi, 4u)) {
            *(int32_t *)(uintptr_t)r->rsi = 0;
            r->rax = 0u;
        } else {
            r->rax = (uint64_t)-14;
        }
        return;
    case LX_SYS_SCHED_GETSCHEDULER:
        r->rax = 0u;                   /* SCHED_OTHER */
        return;
    case LX_SYS_SCHED_SETSCHEDULER:
        r->rax = 0u;                   /* 只有 SCHED_OTHER 一种策略，改它等于成功 */
        return;
    case LX_SYS_PERSONALITY:
        r->rax = 0u;
        return;
    case LX_SYS_TRUNCATE:
        r->rax = 0u;                   /* 假装成功，ramfs 不做尺寸收缩 */
        return;
    case LX_SYS_FTRUNCATE:
        r->rax = 0u;
        return;
    case LX_SYS_FALLOCATE:
        r->rax = 0u;
        return;
    case LX_SYS_TIME:
        r->rax = linux_time(r->rdi);
        return;
    case LX_SYS_GETTIMEOFDAY:
        r->rax = linux_gettimeofday(r->rdi, r->rsi);
        return;
    case LX_SYS_PIPE2:
        r->rax = linux_pipe2(r->rdi, r->rsi);
        return;
    case LX_SYS_PPOLL:
        lx_irq_enable();
        r->rax = linux_ppoll(r->rdi, r->rsi, r->rdx, r->r10, r->r8);
        lx_irq_disable();
        return;
    case LX_SYS_RSEQ:
        /* 明确说“没有 rseq”，让 glibc 走无 rseq 的回退路径，而不是假装支持却不在切换时修。 */
        r->rax = (uint64_t)-38;   /* -ENOSYS */
        return;
    case LX_SYS_EXIT:
        r->rax = ZH_SYS_EXIT;
        syscall_dispatch(r);
        return;
    case LX_SYS_EXIT_GROUP:
        /* [N6] 线程组退出：chrome 主线程结束时要连带收掉所有 worker，
         * 否则 task_run_all 会一直等那些还在 futex 上的线程。
         * [N6 b59] 顺带把 pid / 退出码 / 程序名打到串口：
         * zygote 子进程"悄悄退了、父进程等 ping 超时"时，这一行是唯一的凭据。 */
        {
            task_t *me = task_current_slot();
            sh_print(SH_PLAIN, "[lx] exit_group pid=");
            sh_print_u32(SH_PLAIN, task_current_pid());
            sh_print(SH_PLAIN, " code=");
            sh_print_u32(SH_PLAIN, (uint32_t)(int32_t)r->rdi);
            sh_print(SH_PLAIN, " name=");
            if (me != (task_t *)0) {
                sh_print(SH_PLAIN, me->name);
            }
            /* [N6 b64] 最后三条用户态 rip：静默退出时这是唯一线索。
             * 每条都带模块名+偏移，能直接拿去 objdump。 */
            {
                uint32_t k;

                for (k = 0u; k < 3u; ++k) {
                    uint64_t u = task_last_user_rip(k);
                    const char *nm = (const char *)0;
                    uint64_t mo = 0u;

                    if (u == 0u) {
                        break;
                    }
                    sh_print(SH_PLAIN, " r");
                    sh_print_u32(SH_PLAIN, k);
                    sh_print(SH_PLAIN, "=");
                    lx_wd_hex(u);
                    if (lx_mod_lookup(u, &nm, &mo) != 0) {
                        sh_print(SH_PLAIN, "(");
                        sh_print(SH_PLAIN, nm);
                        sh_print(SH_PLAIN, "+");
                        lx_wd_hex(mo);
                        sh_print(SH_PLAIN, ")");
                    }
                }
            }
            sh_newline();
            if ((int32_t)r->rdi != 0) {
                lx_errbuf_dump(task_current_pid());
            }
        }
        task_exit_group((int)r->rdi);
        return;
    default:
        /* [N6] 编号 >= 64 的一律是 Linux 侧还没实现的调用（landlock 444、
         * io_uring 425 之类都是探针），必须回 -ENOSYS：回 -1 会被当成 EPERM，
         * 上层会以为"这个功能存在但被拒绝"，行为比"没实现"糟得多。 */
        if (r->rax >= 64u) {
            r->rax = (uint64_t)-38;
            return;
        }
        /* 还没建 Linux 号表，未覆盖的号按 zh_OS 私有号处理 */
        syscall_dispatch(r);
        return;
    }
}

void syscall64_set_linux_abi(int on)
{
    g_linux_abi = (on != 0) ? 1 : 0;
}

/* [N11] 负返回值统计。
 * 目前的判断是：某个"返回长度/偏移"的系统调用返回 -1，调用方没查错，
 * 直接当成长度丢进容器 resize，于是 count >= 2^61，operator new[] 抛
 * bad_array_new_length。按 (pid, nr) 累计，abort 时一次性打出来。 */
#define LX_NEG_SLOTS 24u
static struct {
    uint32_t pid;
    uint32_t nr;
    uint32_t cnt;
} g_neg[LX_NEG_SLOTS];
static uint32_t g_neg_used;

void lx_neg_note(uint32_t pid, uint32_t nr)
{
    uint32_t i;

    if (nr > 400u) {
        return;
    }
    for (i = 0u; i < g_neg_used; ++i) {
        if (g_neg[i].pid == pid && g_neg[i].nr == nr) {
            ++g_neg[i].cnt;
            return;
        }
    }
    if (g_neg_used < LX_NEG_SLOTS) {
        g_neg[g_neg_used].pid = pid;
        g_neg[g_neg_used].nr = nr;
        g_neg[g_neg_used].cnt = 1u;
        ++g_neg_used;
    }
}

void lx_neg_dump(void)
{
    uint32_t i;

    for (i = 0u; i < g_neg_used; ++i) {
        sh_print(SH_PLAIN, "[neg] pid=");
        sh_print_u32(SH_PLAIN, g_neg[i].pid);
        sh_print(SH_PLAIN, " nr=");
        sh_print_u32(SH_PLAIN, g_neg[i].nr);
        sh_print(SH_PLAIN, " n=");
        sh_print_u32(SH_PLAIN, g_neg[i].cnt);
        sh_print(SH_PLAIN, "\n");
    }
}

void syscall64_dispatch(struct regs *r)
{
    if (g_linux_abi != 0) {
        uint32_t slot = g_lx_trace_pos;
        syscall64_linux_dispatch(r);
        if ((int64_t)r->rax < 0 && (int64_t)r->rax >= -4095) {
            lx_neg_note(task_current_pid(), (uint32_t)g_cur_sys_nr);
        }
        if ((int64_t)r->rax < 0 && (int64_t)r->rax >= -4095 &&
            g_lx_fail_lines < 40u) {
            ++g_lx_fail_lines;
            sh_print(SH_PLAIN, "  [lx fail] pid=");
            sh_print_u32(SH_PLAIN, task_current_pid());
            sh_print(SH_PLAIN, " nr=");
            sh_print_u32(SH_PLAIN, (uint32_t)g_cur_sys_nr);
            sh_print(SH_PLAIN, " ret=");
            sh_print_u32(SH_PLAIN, (uint32_t)r->rax);
            sh_print(SH_PLAIN, " a=");
            sh_print_u32(SH_PLAIN, (uint32_t)g_cur_sys_a);
            if (g_cur_sys_nr == 2u || g_cur_sys_nr == 4u ||
                g_cur_sys_nr == 257u || g_cur_sys_nr == 262u ||
                g_cur_sys_nr == 21u || g_cur_sys_nr == 137u ||
                g_cur_sys_nr == 89u || g_cur_sys_nr == 267u) {
                uint64_t pp = (g_cur_sys_nr == 2u || g_cur_sys_nr == 4u ||
                               g_cur_sys_nr == 21u || g_cur_sys_nr == 89u ||
                               g_cur_sys_nr == 137u)
                                  ? g_cur_sys_a
                                  : g_cur_sys_b;
                char pb[80];
                uint64_t k2;
                pb[0] = '\0';
                if (pp != 0u &&
                    syscall_copy_from_user(pp, (uint8_t *)pb, 79u) == 0) {
                    pb[79] = '\0';
                    for (k2 = 0u; k2 < 79u; ++k2) {
                        if (pb[k2] == '\0') {
                            break;
                        }
                    }
                    pb[k2] = '\0';
                    if (pb[0] != '\0') {
                        sh_print(SH_PLAIN, " path=");
                        sh_print(SH_PLAIN, pb);
                    }
                }
            }
            sh_newline();
        }
    if (g_lx_trace_on != 0) {
        g_lx_trace[slot].ret = r->rax;
    }
    g_cur_sys_nr = 0xFFFFFFFFFFFFFFFFull;   /* 出了 syscall，标记"不在 syscall 里" */
    return;
    }
    syscall_dispatch(r);
}

void syscall64_self_test(void)
{
    static const char message[] = "hello from RING 3 via syscall instruction\n";
    uint64_t i;
    volatile uint32_t *res;
    uint32_t msg_addr;
    uint32_t msg_len;
    uint32_t res_addr;

    g_linux_abi = 0;
    g_win = (uint8_t *)(uintptr_t)usermode_code_base();
    if (g_win == (uint8_t *)0) {
        err("syscall64: no user window available");
        plain("  run 'memmap' to see what the frame allocator has left");
        return;
    }
    syscall_set_user_window(g_win);

    msg_len = (uint32_t)(sizeof(message) - 1u);
    if (msg_len > USER_MSG_MAX) {
        err("syscall64: message too long");
        return;
    }
    for (i = 0u; i < msg_len; ++i) {
        g_win[USER_MSG_OFF + i] = (uint8_t)message[i];
    }

    msg_addr = (uint32_t)(uintptr_t)(g_win + USER_MSG_OFF);
    res_addr = (uint32_t)(uintptr_t)(g_win + USER_RES_OFF);
    build_program(msg_addr, msg_len, res_addr);

    for (i = 0u; i < USER_RES_COUNT; ++i) {
        *((volatile uint32_t *)(uintptr_t)(g_win + USER_RES_OFF + 4u * i)) = 0u;
    }

    task_allow_user_window(g_win);
    tss_set_rsp0(tss_kernel_stack_top());
    syscall64_set_kstack(tss_kernel_stack_top());

    info("x86_64 syscall self-test (N1.1):");
    plain("  ABI       : rax=number, args rdi/rsi/rdx/r10/r8/r9, return rax");
    warn("now dropping to ring 3: the next line is printed by the KERNEL");
    plain("   on behalf of ring 3 -> that is write via syscall working.");

    usermode_enter((uint64_t)(uintptr_t)g_win,
                   (uint64_t)(uintptr_t)(g_win + USER_WINDOW_BYTES - 16u),
                   0x202u,
                   GDT_USER_CODE_RPL3, GDT_USER_DATA_RPL3);

    ok("back in ring 0: sys_exit handed control back (no panic)");

    res = (volatile uint32_t *)(uintptr_t)(g_win + USER_RES_OFF);
    sh_print(SH_PLAIN, "  res[0] write ret  : ");
    sh_print_u32(SH_PLAIN, res[0]);
    plain(res[0] == msg_len ? "  (== len, ok)" : "  (unexpected)");

    sh_print(SH_PLAIN, "  res[1] pit ticks  : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();

    sh_print(SH_PLAIN, "  res[2] caller cpl : ");
    sh_print_u32(SH_PLAIN, res[2]);
    plain(res[2] == 3u ? "  <- 3 means syscall really came from ring 3"
                       : "  <- NOT 3: syscall entry is broken");

    if (res[0] == msg_len && res[2] == 3u) {
        ok("N1.1 PASS: ring 3 -> syscall -> kernel -> sys_exit -> shell");
    } else {
        err("N1.1 FAIL: see the values above");
    }
}

void syscall64_task_test(void)
{
    static const char message[] = "hello from a TASK via syscall instruction\n";
    uint8_t *win;
    volatile uint32_t *res;
    uint32_t msg_len;
    uint32_t msg_addr;
    uint32_t res_addr;
    uint64_t i;
    int pid;

    task_reset();

    win = task_user_window(0);
    if (win == (uint8_t *)0) {
        err("syscall64task: no 2MB user window available");
        return;
    }

    msg_len = (uint32_t)(sizeof(message) - 1u);
    for (i = 0u; i < msg_len; ++i) {
        win[USER_MSG_OFF + i] = (uint8_t)message[i];
    }

    g_win = win;
    msg_addr = (uint32_t)(uintptr_t)(win + USER_MSG_OFF);
    res_addr = (uint32_t)(uintptr_t)(win + USER_RES_OFF);
    build_program(msg_addr, msg_len, res_addr);
    for (i = 0u; i < USER_RES_COUNT; ++i) {
        *((volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF + 4u * i)) = 0u;
    }

    task_allow_user_window(win);

    pid = task_create("syscall64task",
                      (uint64_t)(uintptr_t)win,
                      (uint64_t)(uintptr_t)(win + USER_WINDOW_BYTES - 16u));
    if (pid < 0) {
        err("syscall64task: task_create failed");
        return;
    }

    info("x86_64 syscall task test (N1.2):");
    sh_print(SH_PLAIN, "  task pid  : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_newline();
    plain("  running one real TCB through syscall -> task_exit");

    task_run_all();

    res = (volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF);
    sh_print(SH_PLAIN, "  res[0] write ret  : ");
    sh_print_u32(SH_PLAIN, res[0]);
    plain(res[0] == msg_len ? "  (== len, ok)" : "  (unexpected)");
    sh_print(SH_PLAIN, "  res[2] caller cpl : ");
    sh_print_u32(SH_PLAIN, res[2]);
    sh_newline();

    if (res[0] == msg_len && res[2] == 3u) {
        ok("N1.2 PASS: task -> syscall -> task_exit -> shell");
    } else {
        err("N1.2 FAIL: see the values above");
    }
}

/* N1.3：真正用 Linux x86_64 调用号跑 write/getpid/mmap。
 * 仍然复用老 task_create 路径（2MB 窗口共享内核 CR3），先把 ABI 号表打通；
 * 任意地址 mmap、brk、mprotect 留给 N2。 */
void syscall64_linux_test(void)
{
    static const char message[] = "hello from Linux-ABI syscall (N1.3)\n";
    uint8_t *win;
    volatile uint32_t *res;
    uint32_t msg_len;
    uint32_t msg_addr;
    uint32_t res_addr;
    uint64_t i;
    int pid;

    task_reset();

    win = task_user_window(0);
    if (win == (uint8_t *)0) {
        err("syscall64linux: no 2MB user window available");
        return;
    }

    msg_len = (uint32_t)(sizeof(message) - 1u);
    for (i = 0u; i < msg_len; ++i) {
        win[USER_MSG_OFF + i] = (uint8_t)message[i];
    }

    g_win = win;
    msg_addr = (uint32_t)(uintptr_t)(win + USER_MSG_OFF);
    res_addr = (uint32_t)(uintptr_t)(win + USER_RES_OFF);
    g_pos = 0u;

    /* write(1, msg, len) */
    emit_mov_eax(LX_SYS_WRITE);
    emit_mov_edi(1u);
    emit_mov_esi(msg_addr);
    emit_mov_edx(msg_len);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(0u);

    /* getpid() */
    emit_mov_eax(LX_SYS_GETPID);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(4u);

    /* mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0) */
    emit_mov_eax(LX_SYS_MMAP);
    emit_xor_edi();
    emit_mov_esi(4096u);
    emit_mov_edx(3u);
    emit_mov_r10d(0x22u);
    emit_mov_r8d(0xFFFFFFFFu);
    emit_mov_r9d(0u);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(8u);

    /* 用户态往 mmap 回来的页里写一个标记，再读回来存进 res[3] */
    emit_store_at_eax(0x5A5A5A5Au);
    emit_load_ecx_at_eax();
    emit_store_ecx(12u);

    /* exit(0)：Linux 号 60 */
    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    for (i = 0u; i < USER_RES_COUNT; ++i) {
        *((volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF + 4u * i)) = 0u;
    }

    task_allow_user_window(win);

    pid = task_create("syscall64linux",
                      (uint64_t)(uintptr_t)win,
                      (uint64_t)(uintptr_t)(win + USER_WINDOW_BYTES - 16u));
    if (pid < 0) {
        err("syscall64linux: task_create failed");
        return;
    }

    info("Linux x86_64 ABI syscall test (N1.3):");
    plain("  numbers   : write=1 getpid=39 mmap=9 exit=60");
    sh_print(SH_PLAIN, "  task pid  : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_newline();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF);
    sh_print(SH_PLAIN, "  res[0] write ret  : ");
    sh_print_u32(SH_PLAIN, res[0]);
    plain(res[0] == msg_len ? "  (== len, ok)" : "  (unexpected)");
    sh_print(SH_PLAIN, "  res[1] getpid     : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[2] mmap ptr   : ");
    sh_print_u32(SH_PLAIN, res[2]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[3] mmap write : ");
    sh_print_u32(SH_PLAIN, res[3]);
    sh_newline();

    if (res[0] == msg_len && (int)res[1] == pid &&
        res[2] == (uint32_t)(uintptr_t)(win + USER_MMAP_OFF) &&
        res[3] == 0x5A5A5A5Au) {
        ok("N1.3 PASS: Linux ABI numbers -> write/getpid/mmap/exit");
    } else {
        err("N1.3 FAIL: see the values above");
    }
}

/* N3：独立地址空间里的匿名 mmap/brk/mprotect/munmap。
 * 用 task_create_va 建真正的四层页表进程，代码页物理地址拿来到里面铺机器码。
 * mmap 返回堆窗口地址，用户第一次写才由 #PF 分配物理帧。 */
void syscall64_mmap_test(void)
{
    uint8_t *code;
    volatile uint32_t *res;
    uint32_t res_addr;
    uint64_t i;
    int pid;

    task_reset();
    pid = task_create_va("syscall64mmap");
    if (pid < 0) {
        err("syscall64mmap: task_create_va failed");
        return;
    }
    code = task_code_phys((uint32_t)pid);
    if (code == (uint8_t *)0) {
        err("syscall64mmap: no code page");
        return;
    }
    for (i = 0u; i < 4096u; ++i) {
        code[i] = 0u;
    }
    res_addr = (uint32_t)(VMM_USER_BASE + USER_RES_OFF);

    g_win = code;
    g_pos = 0u;

    /* mmap(NULL, 8192, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0) */
    emit_mov_eax(LX_SYS_MMAP);
    emit_xor_edi();
    emit_mov_esi(8192u);
    emit_mov_edx(3u);
    emit_mov_r10d(0x22u);
    emit_mov_r8d(0xFFFFFFFFu);
    emit_mov_r9d(0u);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(0u);

    /* 写第一页标记，读回存 res[1] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_store_at_eax(0xDEADBEEFu);
    emit_load_ecx_at_eax();
    emit_store_ecx(4u);

    /* 写第二页标记（触发第二个按需页），读回存 res[2] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_add_eax(4096u);
    emit_store_at_eax(0xCAFEBABEu);
    emit_load_ecx_at_eax();
    emit_store_ecx(8u);

    /* brk(0)，返回当前堆顶存 res[3] */
    emit_mov_eax(LX_SYS_BRK);
    emit_xor_edi();
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(12u);

    /* mprotect(mmap, 4096, PROT_READ) -> res[4] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_esi(4096u);
    emit_mov_edx(1u);                 /* PROT_READ */
    emit_mov_eax(LX_SYS_MPROTECT);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(16u);

    /* 改成只读后仍然能读第一页，读回标记存 res[6] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_load_ecx_at_eax();
    emit_store_ecx(24u);

    /* munmap(mmap+4096, 4096) -> res[5] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_add_eax(4096u);
    emit_mov_edi_eax();
    emit_mov_esi(4096u);
    emit_mov_eax(LX_SYS_MUNMAP);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(20u);

    /* exit(0) */
    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(code + USER_RES_OFF);
    info("Linux mmap/brk/mprotect/munmap test (N3):");
    sh_print(SH_PLAIN, "  res[0] mmap ptr   : ");
    sh_print_u32(SH_PLAIN, res[0]);
    sh_print(SH_PLAIN, "  (expect ");
    sh_print_u32(SH_PLAIN, (uint32_t)VMM_USER_HEAP_BASE);
    plain(")");
    sh_print(SH_PLAIN, "  res[1] page0 mark : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[2] page1 mark : ");
    sh_print_u32(SH_PLAIN, res[2]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[3] brk(0)     : ");
    sh_print_u32(SH_PLAIN, res[3]);
    sh_print(SH_PLAIN, "  (expect ");
    sh_print_u32(SH_PLAIN, (uint32_t)(VMM_USER_HEAP_BASE + 8192u));
    plain(")");
    sh_print(SH_PLAIN, "  res[4] mprotect   : ");
    sh_print_u32(SH_PLAIN, res[4]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[5] munmap     : ");
    sh_print_u32(SH_PLAIN, res[5]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[6] after prot : ");
    sh_print_u32(SH_PLAIN, res[6]);
    sh_newline();

    if (res[0] == (uint32_t)VMM_USER_HEAP_BASE &&
        res[1] == 0xDEADBEEFu &&
        res[2] == 0xCAFEBABEu &&
        res[3] == (uint32_t)(VMM_USER_HEAP_BASE + 8192u) &&
        res[4] == 0u && res[5] == 0u && res[6] == 0xDEADBEEFu) {
        ok("N3 PASS: anonymous mmap/brk/mprotect/munmap on demand heap");
    } else {
        err("N3 FAIL: see the values above");
    }
}

/* N3 文件段：openat -> write -> lseek -> read -> close -> statx -> getdents64。
 * 全部走 Linux 号，落在现有 ramfs + fd 表；验证用户缓冲区、目录枚举和 statx 字段。 */
void syscall64_file_test(void)
{
    static const char path[] = "/home/zh/n3file.txt";
    static const char msg[] = "N3 file works\n";
    uint8_t *code;
    volatile uint32_t *res;
    uint32_t res_addr;
    uint32_t path_addr = (uint32_t)(VMM_USER_BASE + 0xF00u);
    uint32_t msg_addr = (uint32_t)(VMM_USER_BASE + 0x400u);
    uint32_t read_addr = (uint32_t)(VMM_USER_BASE + 0x500u);
    uint32_t st_addr = (uint32_t)(VMM_USER_BASE + 0x600u);
    uint32_t dir_addr = (uint32_t)(VMM_USER_BASE + 0x800u);
    uint32_t dir_path_addr = (uint32_t)(VMM_USER_BASE + 0xF40u);
    uint32_t proc_path_addr = (uint32_t)(VMM_USER_BASE + 0xF80u);
    uint64_t i;
    int pid;

    task_reset();
    pid = task_create_va("syscall64file");
    if (pid < 0) {
        err("syscall64file: task_create_va failed");
        return;
    }
    code = task_code_phys((uint32_t)pid);
    if (code == (uint8_t *)0) {
        err("syscall64file: no code page");
        return;
    }
    for (i = 0u; i < 4096u; ++i) {
        code[i] = 0u;
    }
    for (i = 0u; i < sizeof(path); ++i) {
        code[0xF00u + i] = (uint8_t)path[i];
    }
    for (i = 0u; i < sizeof(msg); ++i) {
        code[0x400u + i] = (uint8_t)msg[i];
    }
    code[0xF40u] = '/';
    code[0xF41u] = 'h';
    code[0xF42u] = 'o';
    code[0xF43u] = 'm';
    code[0xF44u] = 'e';
    code[0xF45u] = '/';
    code[0xF46u] = 'z';
    code[0xF47u] = 'h';
    code[0xF48u] = '\0';
    code[0xF80u] = '/';
    code[0xF81u] = 'p';
    code[0xF82u] = 'r';
    code[0xF83u] = 'o';
    code[0xF84u] = 'c';
    code[0xF85u] = '/';
    code[0xF86u] = 's';
    code[0xF87u] = 'e';
    code[0xF88u] = 'l';
    code[0xF89u] = 'f';
    code[0xF8Au] = '/';
    code[0xF8Bu] = 'm';
    code[0xF8Cu] = 'a';
    code[0xF8Du] = 'p';
    code[0xF8Eu] = 's';
    code[0xF8Fu] = '\0';
    res_addr = (uint32_t)(VMM_USER_BASE + USER_RES_OFF);

    g_win = code;
    g_pos = 0u;

    /* openat(AT_FDCWD, path, O_CREAT|O_RDWR|O_TRUNC, 0644) */
    emit_mov_eax(LX_SYS_OPENAT);
    emit_mov_rdi_signed(0xFFFFFF9Cu);   /* -100 = AT_FDCWD */
    emit_mov_esi(path_addr);
    emit_mov_edx(0x242u);               /* O_CREAT|O_RDWR|O_TRUNC */
    emit_mov_r10d(0644u);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(0u);

    /* write(fd, msg, strlen(msg)) -> res[1] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);           /* eax=fd，先搬到 edi */
    emit_mov_edi_eax();
    emit_mov_esi(msg_addr);
    emit_mov_edx((uint32_t)(sizeof(msg) - 1u));
    emit_mov_eax(LX_SYS_WRITE);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(4u);

    /* lseek(fd, 0, SEEK_SET) -> res[2] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_esi(0u);
    emit_xor_edx();
    emit_mov_eax(LX_SYS_LSEEK);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(8u);

    /* read(fd, read_addr, 32) -> res[3] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_esi(read_addr);
    emit_mov_edx(32u);
    emit_mov_eax(LX_SYS_READ);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(12u);

    /* mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) -> 文件映射 res[10] */
    emit_xor_edi();
    emit_mov_esi(4096u);
    emit_mov_edx(1u);                   /* PROT_READ */
    emit_mov_r10d(0x2u);                /* MAP_PRIVATE */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_r8d_eax();
    emit_mov_r9d(0u);
    emit_mov_eax(LX_SYS_MMAP);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(40u);

    /* 读映射页第一个 dword 存 res[11] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(40u);
    emit_load_ecx_at_eax();
    emit_mov_edi(res_addr);
    emit_store_ecx(44u);

    /* munmap(mmap_ptr, 4096) -> res[12] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(40u);
    emit_mov_edi_eax();
    emit_mov_esi(4096u);
    emit_mov_eax(LX_SYS_MUNMAP);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(48u);

    /* close(fd) -> res[4] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_eax(LX_SYS_CLOSE);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(16u);
    emit_mov_eax(LX_SYS_STATX);
    emit_mov_rdi_signed(0xFFFFFF9Cu);
    emit_mov_esi(path_addr);
    emit_xor_edx();
    emit_mov_r10d(0x7FFu);
    emit_mov_r8d(st_addr);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(20u);

    /* statx 的 stx_size 在偏移 40，读出来存 res[9] */
    emit_mov_eax(st_addr);
    emit_load_ecx_at_eax_disp(40u);
    emit_mov_edi(res_addr);
    emit_store_ecx(36u);

    /* openat(AT_FDCWD, "/home/zh", O_DIRECTORY, 0) -> res[6] */
    emit_mov_eax(LX_SYS_OPENAT);
    emit_mov_rdi_signed(0xFFFFFF9Cu);
    emit_mov_esi(dir_path_addr);
    emit_mov_edx(0x10000u);             /* O_DIRECTORY */
    emit_mov_r10d(0u);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(24u);

    /* getdents64(dirfd, dir_addr, 512) -> res[7] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(24u);
    emit_mov_edi_eax();
    emit_mov_esi(dir_addr);
    emit_mov_edx(512u);
    emit_mov_eax(LX_SYS_GETDENTS64);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(28u);

    /* close(dirfd) -> res[8] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(24u);
    emit_mov_edi_eax();
    emit_mov_eax(LX_SYS_CLOSE);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(32u);

    /* openat(AT_FDCWD, "/proc/self/maps", O_RDONLY, 0) -> res[13] */
    emit_mov_eax(LX_SYS_OPENAT);
    emit_mov_rdi_signed(0xFFFFFF9Cu);
    emit_mov_esi(proc_path_addr);
    emit_xor_edx();
    emit_mov_r10d(0u);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(52u);

    /* read(proc_fd, read_addr, 128) -> res[14] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(52u);
    emit_mov_edi_eax();
    emit_mov_esi(read_addr);
    emit_mov_edx(128u);
    emit_mov_eax(LX_SYS_READ);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(56u);

    /* close(proc_fd) -> res[15] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(52u);
    emit_mov_edi_eax();
    emit_mov_eax(LX_SYS_CLOSE);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(60u);

    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(code + USER_RES_OFF);
    info("Linux file syscall test (N3):");
    sh_print(SH_PLAIN, "  res[0] open fd    : ");
    sh_print_u32(SH_PLAIN, res[0]);
    sh_print(SH_PLAIN, "  res[1] write      : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_print(SH_PLAIN, "  res[2] lseek      : ");
    sh_print_u32(SH_PLAIN, res[2]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[3] read       : ");
    sh_print_u32(SH_PLAIN, res[3]);
    sh_print(SH_PLAIN, "  res[4] close      : ");
    sh_print_u32(SH_PLAIN, res[4]);
    sh_print(SH_PLAIN, "  res[5] statx      : ");
    sh_print_u32(SH_PLAIN, res[5]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[9] file size  : ");
    sh_print_u32(SH_PLAIN, res[9]);
    sh_print(SH_PLAIN, "  res[6] dir fd     : ");
    sh_print_u32(SH_PLAIN, res[6]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[7] getdents   : ");
    sh_print_u32(SH_PLAIN, res[7]);
    sh_print(SH_PLAIN, "  res[8] closedir   : ");
    sh_print_u32(SH_PLAIN, res[8]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[10] file mmap : ");
    sh_print_u32(SH_PLAIN, res[10]);
    sh_print(SH_PLAIN, "  res[11] mmap mark : ");
    sh_print_u32(SH_PLAIN, res[11]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[12] munmap    : ");
    sh_print_u32(SH_PLAIN, res[12]);
    sh_print(SH_PLAIN, "  res[13] proc fd   : ");
    sh_print_u32(SH_PLAIN, res[13]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[14] proc rd   : ");
    sh_print_u32(SH_PLAIN, res[14]);
    sh_print(SH_PLAIN, "  res[15] proc cls  : ");
    sh_print_u32(SH_PLAIN, res[15]);
    sh_newline();

    if (res[0] < ZH_MAX_FDS && res[1] == sizeof(msg) - 1u && res[2] == 0u &&
        res[3] == sizeof(msg) - 1u && res[4] == 0u && res[5] == 0u &&
        res[9] == sizeof(msg) - 1u && res[6] < ZH_MAX_FDS && res[7] >= 24u &&
        res[8] == 0u && res[10] != 0xFFFFFFFFu && res[10] >= VMM_USER_HEAP_BASE &&
        res[11] != 0u && res[12] == 0u && res[13] < ZH_MAX_FDS &&
        res[14] > 0u && res[15] == 0u) {
        ok("N3 FILE PASS: openat/write/lseek/read/close/statx/getdents64");
    } else {
        err("N3 FILE FAIL: see the values above");
    }
}

/* N3 memfd：匿名文件节点 + 标准 fd 读写，不需要目录路径。 */
void syscall64_memfd_test(void)
{
    static const char msg[] = "memfd";
    uint8_t *code;
    volatile uint32_t *res;
    uint32_t res_addr = (uint32_t)(VMM_USER_BASE + USER_RES_OFF);
    uint32_t msg_addr = (uint32_t)(VMM_USER_BASE + 0x400u);
    uint64_t i;
    int pid;

    task_reset();
    pid = task_create_va("syscall64memfd");
    if (pid < 0) {
        err("syscall64memfd: task_create_va failed");
        return;
    }
    code = task_code_phys((uint32_t)pid);
    if (code == (uint8_t *)0) {
        err("syscall64memfd: no code page");
        return;
    }
    for (i = 0u; i < 4096u; ++i) {
        code[i] = 0u;
    }
    for (i = 0u; i < sizeof(msg); ++i) {
        code[0x400u + i] = (uint8_t)msg[i];
    }

    g_win = code;
    g_pos = 0u;

    /* memfd_create(NULL, 0) -> res[0] */
    emit_mov_eax(LX_SYS_MEMFD_CREATE);
    emit_xor_edi();
    emit_xor_esi();
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(0u);

    /* write(fd, msg, 5) -> res[1] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_esi(msg_addr);
    emit_mov_edx((uint32_t)(sizeof(msg) - 1u));
    emit_mov_eax(LX_SYS_WRITE);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(4u);

    /* lseek(fd,0,SEEK_SET) -> res[2] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_esi(0u);
    emit_xor_edx();
    emit_mov_eax(LX_SYS_LSEEK);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(8u);

    /* read(fd, 0x500, 16) -> res[3] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_esi((uint32_t)(VMM_USER_BASE + 0x500u));
    emit_mov_edx(16u);
    emit_mov_eax(LX_SYS_READ);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(12u);

    /* close(fd) -> res[4] */
    emit_mov_edi(res_addr);
    emit_load_eax_at_edi(0u);
    emit_mov_edi_eax();
    emit_mov_eax(LX_SYS_CLOSE);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(16u);

    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(code + USER_RES_OFF);
    info("Linux memfd_create test (N3):");
    sh_print(SH_PLAIN, "  res[0] memfd fd   : ");
    sh_print_u32(SH_PLAIN, res[0]);
    sh_print(SH_PLAIN, "  res[1] write      : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[2] lseek      : ");
    sh_print_u32(SH_PLAIN, res[2]);
    sh_print(SH_PLAIN, "  res[3] read       : ");
    sh_print_u32(SH_PLAIN, res[3]);
    sh_print(SH_PLAIN, "  res[4] close      : ");
    sh_print_u32(SH_PLAIN, res[4]);
    sh_newline();

    if (res[0] < ZH_MAX_FDS && res[1] == sizeof(msg) - 1u && res[2] == 0u &&
        res[3] == sizeof(msg) - 1u && res[4] == 0u) {
        ok("N3 MEMFD PASS: memfd_create + write/lseek/read/close");
    } else {
        err("N3 MEMFD FAIL: see the values above");
    }
}

/* N2.1：Linux clone(CLONE_VM) 造线程。
 * 父子跑同一段用户代码，靠 clone 返回值分支：父线程拿 tid，子线程拿 0。
 * 子线程写共享窗口里的 flag 后 exit；父线程 sleep 等它，再读 flag。 */
void syscall64_thread_test(void)
{
    static const char child_msg[] = "hello from a CLONE_VM thread\n";
    static const char parent_msg[] = "parent thread sees the flag\n";
    const uint32_t flags = 0x01250F00u;   /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CLEARTID|SETTID */
    uint8_t *win;
    volatile uint32_t *res;
    uint32_t child_len;
    uint32_t parent_len;
    uint32_t child_msg_addr;
    uint32_t parent_msg_addr;
    uint32_t res_addr;
    uint32_t ctid_addr;
    uint32_t stack_addr;
    uint32_t jz_pos;
    uint32_t jmp_pos;
    uint32_t child_label;
    uint32_t parent_label;
    uint64_t i;
    int pid;

    task_reset();

    win = task_user_window(0);
    if (win == (uint8_t *)0) {
        err("syscall64thread: no 2MB user window available");
        return;
    }

    child_len = (uint32_t)(sizeof(child_msg) - 1u);
    parent_len = (uint32_t)(sizeof(parent_msg) - 1u);
    for (i = 0u; i < child_len; ++i) {
        win[USER_MSG_OFF + i] = (uint8_t)child_msg[i];
    }
    for (i = 0u; i < parent_len; ++i) {
        win[0x260u + i] = (uint8_t)parent_msg[i];
    }

    g_win = win;
    child_msg_addr = (uint32_t)(uintptr_t)(win + USER_MSG_OFF);
    parent_msg_addr = (uint32_t)(uintptr_t)(win + 0x260u);
    res_addr = (uint32_t)(uintptr_t)(win + USER_RES_OFF);
    ctid_addr = res_addr + 28u;
    stack_addr = (uint32_t)(uintptr_t)(win + 0x180000u);
    g_pos = 0u;

    /* clone(flags, child_stack, 0, ctid, 0) */
    emit_mov_eax(LX_SYS_CLONE);
    emit_mov_edi(flags);
    emit_mov_esi(stack_addr);
    emit_xor_edx();
    emit_mov_r10d(ctid_addr);
    emit_mov_r8d(0u);
    emit_syscall();

    /* 父/子都从这里返回：rax != 0 是父，== 0 是子 */
    emit_test_eax();
    jz_pos = emit_jz32_placeholder();
    jmp_pos = emit_jmp32_placeholder();

    child_label = g_pos;
    /* 子线程：在共享窗口的 res[4]（res+16）写 flag */
    emit_mov_eax(res_addr + 16u);
    emit_store_at_eax(0x600DF00Du);
    /* write(1, child_msg, child_len) */
    emit_mov_eax(LX_SYS_WRITE);
    emit_mov_edi(1u);
    emit_mov_esi(child_msg_addr);
    emit_mov_edx(child_len);
    emit_syscall();
    /* exit(0) */
    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    parent_label = g_pos;
    /* 父线程：先把 tid 存进 res[0] */
    emit_mov_edi(res_addr);
    emit_store_eax(0u);
    /* futex_wait(ctid, tid)：等子线程 exit 时的 CLEARTID + FUTEX_WAKE */
    emit_mov_eax(res_addr);
    emit_load_edx_at_eax();
    emit_mov_eax(LX_SYS_FUTEX);
    emit_mov_edi(ctid_addr);
    emit_xor_esi();
    emit_syscall();
    /* sleep 20 tick，等子线程先跑（Linux 号 6 在本内核仍回落到 zh sleep） */
    emit_mov_eax(6u);
    emit_mov_edi(20u);
    emit_syscall();
    /* res[1] = *(u32 *)(res + 16)：子线程写的 flag */
    emit_mov_eax(res_addr);
    emit_load_ecx_at_eax_disp(16u);
    emit_mov_edi(res_addr);
    emit_store_ecx(4u);
    /* write(1, parent_msg, parent_len) */
    emit_mov_eax(LX_SYS_WRITE);
    emit_mov_edi(1u);
    emit_mov_esi(parent_msg_addr);
    emit_mov_edx(parent_len);
    emit_syscall();
    /* exit(0) */
    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    patch_rel32(jz_pos, child_label);
    patch_rel32(jmp_pos, parent_label);

    for (i = 0u; i < USER_RES_COUNT; ++i) {
        *((volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF + 4u * i)) = 0u;
    }

    task_allow_user_window(win);

    pid = task_create("syscall64thread",
                      (uint64_t)(uintptr_t)win,
                      (uint64_t)(uintptr_t)(win + USER_WINDOW_BYTES - 16u));
    if (pid < 0) {
        err("syscall64thread: task_create failed");
        return;
    }

    info("Linux clone(CLONE_VM) thread test (N2.1):");
    plain("  flags     : CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM");
    sh_print(SH_PLAIN, "  main pid  : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_newline();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF);
    sh_print(SH_PLAIN, "  res[0] child tid  : ");
    sh_print_u32(SH_PLAIN, res[0]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[1] seen flag  : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();
    sh_print(SH_PLAIN, "  threads created   : ");
    sh_print_u32(SH_PLAIN, task_thread_count());
    sh_newline();
    sh_print(SH_PLAIN, "  res[7] ctid       : ");
    sh_print_u32(SH_PLAIN, res[7]);
    sh_newline();

    {
        const task_t *main_t = task_lookup((uint32_t)pid);
        const task_t *thread_t = task_lookup((uint32_t)pid + 1u);
        if (main_t != (const task_t *)0 && thread_t != (const task_t *)0) {
            plain(main_t->fds == thread_t->fds
                  ? "  shared fd table   : yes (CLONE_FILES)"
                  : "  shared fd table   : NO");
            plain(main_t->sig_handler == thread_t->sig_handler
                  ? "  shared sighand    : yes (CLONE_SIGHAND)"
                  : "  shared sighand    : NO");
        }
    }

    if (res[0] != 0u && res[0] != (uint32_t)-1 &&
        res[1] == 0x600DF00Du && task_thread_count() >= 1u &&
        res[7] == 0u) {
        ok("N2.1 PASS: clone(CLONE_VM) thread + CLONE_CHILD_CLEARTID join");
    } else {
        err("N2.1 FAIL: see the values above");
    }
}

/* N2.2：futex(FUTEX_WAIT/WAKE)。
 * 子线程把 ready 写 1，然后 futex_wait(var, 0) 阻塞；父线程 sleep 后把 var 写 1，
 * 再 futex_wake(var, 1)。子线程被唤醒后写 flag。 */
void syscall64_futex_test(void)
{
    static const char child_msg[] = "futex child woke up\n";
    static const char parent_msg[] = "parent woke the futex waiter\n";
    const uint32_t flags = 0x00050F00u;
    uint8_t *win;
    volatile uint32_t *res;
    uint32_t child_len;
    uint32_t parent_len;
    uint32_t child_msg_addr;
    uint32_t parent_msg_addr;
    uint32_t res_addr;
    uint32_t stack_addr;
    uint32_t jz_pos;
    uint32_t jmp_pos;
    uint32_t child_label;
    uint32_t parent_label;
    uint64_t i;
    int pid;

    task_reset();

    win = task_user_window(0);
    if (win == (uint8_t *)0) {
        err("syscall64futex: no 2MB user window available");
        return;
    }

    child_len = (uint32_t)(sizeof(child_msg) - 1u);
    parent_len = (uint32_t)(sizeof(parent_msg) - 1u);
    for (i = 0u; i < child_len; ++i) {
        win[USER_MSG_OFF + i] = (uint8_t)child_msg[i];
    }
    for (i = 0u; i < parent_len; ++i) {
        win[0x260u + i] = (uint8_t)parent_msg[i];
    }

    g_win = win;
    child_msg_addr = (uint32_t)(uintptr_t)(win + USER_MSG_OFF);
    parent_msg_addr = (uint32_t)(uintptr_t)(win + 0x260u);
    res_addr = (uint32_t)(uintptr_t)(win + USER_RES_OFF);
    stack_addr = (uint32_t)(uintptr_t)(win + 0x180000u);
    g_pos = 0u;

    emit_mov_eax(LX_SYS_CLONE);
    emit_mov_edi(flags);
    emit_mov_esi(stack_addr);
    emit_xor_edx();
    emit_mov_r10d(0u);
    emit_mov_r8d(0u);
    emit_syscall();

    emit_test_eax();
    jz_pos = emit_jz32_placeholder();
    jmp_pos = emit_jmp32_placeholder();

    child_label = g_pos;
    /* ready = 1 */
    emit_mov_eax(res_addr + 16u);
    emit_store_at_eax(1u);
    /* futex_wait(var, 0)：var 在 res+20 */
    emit_mov_eax(LX_SYS_FUTEX);
    emit_mov_edi(res_addr + 20u);
    emit_xor_esi();
    emit_xor_edx();
    emit_syscall();
    /* 被唤醒后写 flag = 0xF00DF00D */
    emit_mov_eax(res_addr + 24u);
    emit_store_at_eax(0xF00DF00Du);
    emit_mov_eax(LX_SYS_WRITE);
    emit_mov_edi(1u);
    emit_mov_esi(child_msg_addr);
    emit_mov_edx(child_len);
    emit_syscall();
    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    parent_label = g_pos;
    emit_mov_edi(res_addr);
    emit_store_eax(0u);
    /* 给子线程时间进入 FUTEX_WAIT */
    emit_mov_eax(6u);
    emit_mov_edi(30u);
    emit_syscall();
    /* var = 1 */
    emit_mov_eax(res_addr + 20u);
    emit_store_at_eax(1u);
    /* futex_wake(var, 1) */
    emit_mov_eax(LX_SYS_FUTEX);
    emit_mov_edi(res_addr + 20u);
    emit_mov_esi(1u);
    emit_mov_edx(1u);
    emit_syscall();
    /* 再睡一会儿，让子线程跑完 */
    emit_mov_eax(6u);
    emit_mov_edi(20u);
    emit_syscall();
    /* res[1] = flag */
    emit_mov_eax(res_addr);
    emit_load_ecx_at_eax_disp(24u);
    emit_mov_edi(res_addr);
    emit_store_ecx(4u);
    emit_mov_eax(LX_SYS_WRITE);
    emit_mov_edi(1u);
    emit_mov_esi(parent_msg_addr);
    emit_mov_edx(parent_len);
    emit_syscall();
    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    patch_rel32(jz_pos, child_label);
    patch_rel32(jmp_pos, parent_label);

    for (i = 0u; i < USER_RES_COUNT; ++i) {
        *((volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF + 4u * i)) = 0u;
    }

    task_allow_user_window(win);

    pid = task_create("syscall64futex",
                      (uint64_t)(uintptr_t)win,
                      (uint64_t)(uintptr_t)(win + USER_WINDOW_BYTES - 16u));
    if (pid < 0) {
        err("syscall64futex: task_create failed");
        return;
    }

    info("Linux futex wait/wake test (N2.2):");
    sh_print(SH_PLAIN, "  main pid  : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_newline();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF);
    sh_print(SH_PLAIN, "  res[0] child tid  : ");
    sh_print_u32(SH_PLAIN, res[0]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[1] woken flag : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();

    if (res[0] != 0u && res[0] != (uint32_t)-1 && res[1] == 0xF00DF00Du) {
        ok("N2.2 PASS: futex FUTEX_WAIT blocked, FUTEX_WAKE resumed the thread");
    } else {
        err("N2.2 FAIL: see the values above");
    }
}

/* N2.3：arch_prctl(ARCH_SET_FS/ARCH_GET_FS) + 用户态 fs:[0] 读取。
 * 这一条是 TLS 的地基：pthread 的 thread pointer 就是 FS 基址，
 * Chromium 的线程局部存储全挂在这上面。 */
void syscall64_tls_test(void)
{
    uint8_t *win;
    volatile uint32_t *res;
    uint64_t *got;
    uint32_t res_addr;
    uint32_t tls_addr;
    uint64_t i;
    int pid;

    task_reset();

    win = task_user_window(0);
    if (win == (uint8_t *)0) {
        err("syscall64tls: no 2MB user window available");
        return;
    }

    g_win = win;
    res_addr = (uint32_t)(uintptr_t)(win + USER_RES_OFF);
    tls_addr = (uint32_t)(uintptr_t)(win + 0x1A0000u);
    g_pos = 0u;

    /* arch_prctl(ARCH_SET_FS, tls_addr) */
    emit_mov_eax(LX_SYS_ARCH_PRCTL);
    emit_mov_edi(0x1002u);
    emit_mov_esi(tls_addr);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(0u);

    /* *(u64 *)tls_addr = 0x11223344，然后读 fs:[0] */
    emit_mov_eax(tls_addr);
    emit_store_at_eax(0x11223344u);
    emit_load_eax_fs0();
    emit_mov_edi(res_addr);
    emit_store_eax(4u);

    /* arch_prctl(ARCH_GET_FS, res+16) */
    emit_mov_eax(LX_SYS_ARCH_PRCTL);
    emit_mov_edi(0x1003u);
    emit_mov_esi(res_addr + 16u);
    emit_syscall();
    emit_mov_edi(res_addr);
    emit_store_eax(8u);

    emit_mov_eax(LX_SYS_EXIT);
    emit_xor_edi();
    emit_syscall();

    for (i = 0u; i < USER_RES_COUNT; ++i) {
        *((volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF + 4u * i)) = 0u;
    }

    task_allow_user_window(win);

    pid = task_create("syscall64tls",
                      (uint64_t)(uintptr_t)win,
                      (uint64_t)(uintptr_t)(win + USER_WINDOW_BYTES - 16u));
    if (pid < 0) {
        err("syscall64tls: task_create failed");
        return;
    }

    info("arch_prctl FS base / TLS test (N2.3):");
    sh_print(SH_PLAIN, "  task pid  : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_newline();

    g_linux_abi = 1;
    task_run_all();
    g_linux_abi = 0;

    res = (volatile uint32_t *)(uintptr_t)(win + USER_RES_OFF);
    got = (uint64_t *)(uintptr_t)(win + USER_RES_OFF + 16u);
    sh_print(SH_PLAIN, "  res[0] set_fs ret : ");
    sh_print_u32(SH_PLAIN, res[0]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[1] fs:[0]     : ");
    sh_print_u32(SH_PLAIN, res[1]);
    sh_newline();
    sh_print(SH_PLAIN, "  res[2] get_fs ret : ");
    sh_print_u32(SH_PLAIN, res[2]);
    sh_newline();
    sh_print(SH_PLAIN, "  get_fs value      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)(*got & 0xFFFFFFFFu));
    sh_newline();

    if (res[0] == 0u && res[1] == 0x11223344u && res[2] == 0u &&
        *got == (uint64_t)tls_addr) {
        ok("N2.3 PASS: arch_prctl FS base works, fs:[0] reads the TLS word");
    } else {
        err("N2.3 FAIL: see the values above");
    }
}

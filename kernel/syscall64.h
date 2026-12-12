/* syscall64.h - x86_64 syscall/sysret 入口（N1.1） */

#ifndef ZH_OS_SYSCALL64_H
#define ZH_OS_SYSCALL64_H

#include <stdint.h>

struct regs;

/* 配置 IA32_STAR/LSTAR/FMASK 与 EFER.SCE；必须在 tss_init() 之后调用。 */
void syscall64_init(void);

/* 当前任务切换时更新 syscall 入口使用的内核栈顶。 */
void syscall64_set_kstack(uint64_t top);

/* 汇编入口；真正的参数分发在 syscall64_dispatch()。 */
void syscall64_entry(void);

/* 复用现有 zh_OS 调用号分发器。 */
void syscall64_dispatch(struct regs *r);
void syscall64_set_linux_abi(int on);   /* [N4] 让普通 ELF 任务也走 Linux 号表 */

/* `syscall64` 命令：用 syscall 指令完成 write/ticks/cpl 自检。 */
void syscall64_self_test(void);

/* `syscall64task` 命令：在真实 TCB/任务栈里跑同一套 syscall 指令自检。 */
void syscall64_task_test(void);

/* `syscall64linux` 命令：按 Linux x86_64 调用号跑 write/getpid/mmap。 */
void syscall64_linux_test(void);

/* `syscall64thread` 命令：按 Linux clone(CLONE_VM) 造线程并验证共享地址空间。 */
void syscall64_thread_test(void);

/* `syscall64futex` 命令：FUTEX_WAIT/FUTEX_WAKE 最小同步。 */
void syscall64_futex_test(void);

/* `syscall64tls` 命令：arch_prctl FS 基址与用户态 fs:[0]。 */
void syscall64_tls_test(void);

/* [N4.2b2b2] 动态链接调试：最近 64 条 Linux syscall 的环形缓冲。 */
void syscall64_set_trace(int on);
void syscall64_set_verbose(int on);   /* [N6] 逐条打印 mmap/open，慢，默认关 */
int syscall64_verbose_on(void);
void syscall64_idle_watchdog_set(int on);   /* [N6] rdtsc 空闲看门狗 */
void syscall64_trace_dump(void);

/* [N6] 每线程最近 8 个 syscall 号；跨线程唤醒/等待计数器。 */
uint32_t syscall64_ring_get(uint32_t pid, uint32_t back);
void syscall64_event_stats(void);
void syscall64_mmap_log_reset(void);
void syscall64_mmap_dump(void);

/* `syscall64mmap` 命令：匿名 mmap/brk/mprotect/munmap + 按需堆页。 */
void syscall64_mmap_test(void);

/* `syscall64file` 命令：openat/write/lseek/read/close/statx/getdents64。 */
void syscall64_file_test(void);

/* `syscall64memfd` 命令：匿名文件 memfd_create + 标准 fd 读写。 */
void syscall64_memfd_test(void);

/* [N6] fork 后给复制过去的 socketpair fd 补引用计数（fs/file 层不管端点语义）。 */
void lx_sp_retain_table(void *tab, int n);

/* [N7] 崩溃诊断：查一个运行时地址落在哪个已加载模块（.so / 主程序）里，
 * 成功返回 1 并填模块名与文件内偏移，失败返回 0。 */
int lx_mod_lookup(uint64_t va, const char **name, uint64_t *off);
uint32_t lx_mod_drop_get(void);

/* [N7] 给 ELF 装载器登记它铺好的段（chrome 走 execve，不经过 mmap 文件分支）。 */
void lx_mod_add(const char *name, uint64_t va, uint64_t len, uint64_t off, uint64_t delta);
uint32_t lx_mod_count_get(void);

/* [N11] 按 (pid, syscall nr) 累计"返回 -1"的次数；abort 时一次性打出来，
 * 用来找"哪个返回长度的系统调用把 -1 喂成了容器长度"。 */
void lx_neg_note(uint32_t pid, uint32_t nr);
void lx_neg_dump(void);

#endif /* ZH_OS_SYSCALL64_H */

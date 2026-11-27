/* sigtest.c - [N5.4d] glibc 的信号：rt_sigaction + rt_sigreturn 一个来回。
 *
 * Chromium（以及整个 glibc 运行时）在 x86_64 上装 handler 时一定带 SA_RESTORER，
 * restorer 是 __restore_rt（mov $15,%rax; syscall）。所以内核必须：
 *   1) 认同 rt_sigaction 的三参数内核布局（handler/flags/restorer/mask）；
 *   2) 送 handler 时在用户栈上摆出 Linux 的 rt_sigframe（ucontext + siginfo）；
 *   3) rt_sigreturn 按 ucontext 里的 sigcontext 把 22 个寄存器还回去。
 * 任何一步错，handler 一 ret 就 #GP 或直接跑飞。
 */

#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <sys/syscall.h>

#define TAG "N5.4d sigtest:"

static volatile int g_count;
static volatile int g_last;
static volatile int g_info_count;
static volatile int g_info_sig;
static char g_altstack[16 * 1024];

static void h_usr1(int sig)
{
    g_count++;
    g_last = sig;
}

static void h_info(int sig, siginfo_t *info, void *uc)
{
    (void)uc;
    g_info_count++;
    g_info_sig = (info != (siginfo_t *)0) ? info->si_signo : sig;
}

int main(void)
{
    struct sigaction sa;
    sigset_t set;
    sigset_t old;
    stack_t ss;

    printf(TAG " rt_sigaction + rt_sigreturn\n");
    {
        long rp = syscall(SYS_getpid);
        long rt = syscall(SYS_gettid);
        printf(TAG " raw_getpid=%ld raw_gettid=%ld errno=%d\n", rp, rt, errno);
    }

    /* 1) 最普通的单参 handler：raise 一次，handler 里计数，返回后必须还在 main 里 */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = h_usr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, (struct sigaction *)0) != 0) {
        printf(TAG " FAIL sigaction errno=%d\n", errno);
        return 1;
    }
    {
        long rp = syscall(SYS_getpid);
        errno = 0;
        int kr = (int)kill((pid_t)rp, SIGUSR1);
        printf(TAG " kill(%ld, SIGUSR1) -> %d errno=%d count=%d\n",
               rp, kr, errno, g_count);
        if (kr != 0) {
            return 1;
        }
    }
    if (g_count != 1 || g_last != SIGUSR1) {
        printf(TAG " FAIL handler count=%d last=%d errno=%d\n",
               g_count, g_last, errno);
        return 1;
    }
    printf(TAG " handler ran once, back in main\n");

    /* 2) sigprocmask：屏蔽期间 raise 不能进来；解除后 pending 必须补送 */
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &set, &old) != 0) {
        printf(TAG " FAIL sigprocmask BLOCK errno=%d\n", errno);
        return 1;
    }
    if (kill(getpid(), SIGUSR1) != 0) {
        printf(TAG " FAIL kill(blocked) errno=%d\n", errno);
        return 1;
    }
    if (g_count != 1) {
        printf(TAG " FAIL blocked signal was delivered count=%d\n", g_count);
        return 1;
    }
    if (sigprocmask(SIG_SETMASK, &old, (sigset_t *)0) != 0) {
        printf(TAG " FAIL sigprocmask SETMASK errno=%d\n", errno);
        return 1;
    }
    if (g_count != 2) {
        printf(TAG " FAIL pending signal lost after unblock count=%d\n", g_count);
        return 1;
    }
    printf(TAG " blocked -> raise -> unblock -> delivered (count=2)\n");

    /* 3) SA_SIGINFO 三参 handler + SA_ONSTACK 备用栈 */
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = h_info;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, (struct sigaction *)0) != 0) {
        printf(TAG " FAIL sigaction SA_SIGINFO errno=%d\n", errno);
        return 1;
    }
    ss.ss_sp = g_altstack;
    ss.ss_size = sizeof(g_altstack);
    ss.ss_flags = 0;
    if (sigaltstack(&ss, (stack_t *)0) != 0) {
        printf(TAG " FAIL sigaltstack errno=%d\n", errno);
        return 1;
    }
    if (kill(getpid(), SIGUSR1) != 0) {
        printf(TAG " FAIL kill(SA_SIGINFO) errno=%d\n", errno);
        return 1;
    }
    if (g_info_count != 1 || g_info_sig != SIGUSR1) {
        printf(TAG " FAIL siginfo count=%d sig=%d\n", g_info_count, g_info_sig);
        return 1;
    }
    printf(TAG " SA_SIGINFO + SA_ONSTACK handler ok\n");

    printf(TAG " PASS sigaction + sigprocmask + sigaltstack + sigreturn\n");
    printf("N5.4d PASS: glibc signal delivery and rt_sigreturn round trip\n");
    return 0;
}

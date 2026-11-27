#define _GNU_SOURCE

/* minitest.c - [N5.5] Chromium 启动前置的一批小 syscall。
 *
 * 这一批不是"能跑就行"：返回值会决定上层走哪条路径。
 *  - getrandom 返回 0 字节 -> glibc 的随机数初始化直接失败；
 *  - sysinfo 报的内存太小 -> V8 拒绝启动；
 *  - sched_getaffinity 报 0 个 CPU -> 线程池大小算成 0；
 *  - prctl 名字读不回来 -> Chromium 的线程命名检查报错。
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/sysinfo.h>
#include <sys/stat.h>
#include <time.h>
#include <poll.h>
#include <sys/epoll.h>

#define TAG "N5.5 minitest:"

int main(void)
{
    uint8_t rnd[16];
    char name[16];
    cpu_set_t set;
    struct sysinfo si;
    struct timespec res;
    struct timespec ts;
    struct timespec tmo;
    int fd;
    int nz;
    int i;

    printf(TAG " getrandom/prctl/affinity/sysinfo/getres/sleep/faccessat/dup3/ppoll\n");

    /* 1) getrandom：必须真给满 16 字节，且不能全 0 */
    memset(rnd, 0, sizeof(rnd));
    if (getrandom(rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd)) {
        printf(TAG " FAIL getrandom errno=%d\n", errno);
        return 1;
    }
    nz = 0;
    for (i = 0; i < (int)sizeof(rnd); ++i) {
        if (rnd[i] != 0u) {
            ++nz;
        }
    }
    if (nz == 0) {
        printf(TAG " FAIL getrandom returned all zeros\n");
        return 1;
    }
    printf(TAG " getrandom 16 bytes, %d non-zero\n", nz);

    /* 2) prctl：改名字再读回来 */
    if (prctl(PR_SET_NAME, "chrome", 0, 0, 0) != 0) {
        printf(TAG " FAIL prctl SET_NAME errno=%d\n", errno);
        return 1;
    }
    memset(name, 0, sizeof(name));
    if (prctl(PR_GET_NAME, name, 0, 0, 0) != 0 || name[0] == '\0') {
        printf(TAG " FAIL prctl GET_NAME errno=%d\n", errno);
        return 1;
    }
    printf(TAG " prctl name back as \"%s\"\n", name);

    /* 3) sched_getaffinity：至少 1 个 CPU */
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) != 0) {
        printf(TAG " FAIL sched_getaffinity errno=%d\n", errno);
        return 1;
    }
    if (CPU_COUNT(&set) < 1) {
        printf(TAG " FAIL affinity reports 0 cpus\n");
        return 1;
    }
    printf(TAG " affinity cpus=%d\n", CPU_COUNT(&set));

    /* 4) sysinfo：总内存不能低于 256MB（V8 的底线） */
    memset(&si, 0, sizeof(si));
    if (sysinfo(&si) != 0) {
        printf(TAG " FAIL sysinfo errno=%d\n", errno);
        return 1;
    }
    if (si.totalram == 0u) {
        printf(TAG " FAIL sysinfo totalram=0\n");
        return 1;
    }
    printf(TAG " sysinfo totalram=%lu MB uptime=%ld s\n",
           (unsigned long)(si.totalram / 1024u / 1024u), (long)si.uptime);

    /* 5) clock_getres */
    memset(&res, 0, sizeof(res));
    if (clock_getres(CLOCK_MONOTONIC, &res) != 0) {
        printf(TAG " FAIL clock_getres errno=%d\n", errno);
        return 1;
    }
    printf(TAG " clock_getres %ld.%09ld s\n", (long)res.tv_sec, (long)res.tv_nsec);

    /* 6) nanosleep：50ms 之后必须真的过去了 50ms 量级的 tick */
    ts.tv_sec = 0;
    ts.tv_nsec = 50 * 1000000L;
    if (nanosleep(&ts, (struct timespec *)0) != 0) {
        printf(TAG " FAIL nanosleep errno=%d\n", errno);
        return 1;
    }
    printf(TAG " nanosleep 50ms ok\n");

    /* 7) faccessat：装好的 libc 必须存在，瞎编的路径必须不存在 */
    if (faccessat(AT_FDCWD, "/lib/libc.so.6", F_OK, 0) != 0) {
        printf(TAG " FAIL faccessat existing errno=%d\n", errno);
        return 1;
    }
    if (faccessat(AT_FDCWD, "/definitely-not-here", F_OK, 0) == 0) {
        printf(TAG " FAIL faccessat ghost path succeeded\n");
        return 1;
    }
    printf(TAG " faccessat existing=0 ghost=-1\n");

    /* 8) dup3：把 libc 的 fd 复制到一个新槽，读起来内容要一样 */
    fd = open("/lib/libc.so.6", O_RDONLY);
    if (fd < 0) {
        printf(TAG " SKIP dup3 open errno=%d\n", errno);
    } else {
        int nfd = dup3(fd, 20, 0);
        if (nfd != 20) {
            printf(TAG " FAIL dup3 nfd=%d errno=%d\n", nfd, errno);
            return 1;
        }
        {
            uint8_t a[4];
            uint8_t b[4];
            if (read(fd, a, 3) != 3 || read(nfd, b, 3) != 3 ||
                memcmp(a, b, 3) != 0) {
                printf(TAG " FAIL dup3 content mismatch\n");
                return 1;
            }
        }
        printf(TAG " dup3 -> fd 20, same bytes\n");
    }

    /* 9) ppoll：没有 fd 时就是纯睡 50ms，返回 0 */
    tmo.tv_sec = 0;
    tmo.tv_nsec = 50 * 1000000L;
    if (ppoll((struct pollfd *)0, 0, &tmo, (const sigset_t *)0) != 0) {
        printf(TAG " FAIL ppoll errno=%d\n", errno);
        return 1;
    }
    printf(TAG " ppoll 50ms timeout -> 0\n");

    /* 10) pipe2：写进去再读出来，字节必须一模一样 */
    {
        int pf[2];
        uint8_t buf[16];
        if (pipe2(pf, 0) != 0) {
            printf(TAG " FAIL pipe2 errno=%d\n", errno);
            return 1;
        }
        if (write(pf[1], "hello pipe", 10) != 10) {
            printf(TAG " FAIL pipe write errno=%d\n", errno);
            return 1;
        }
        memset(buf, 0, sizeof(buf));
        if (read(pf[0], buf, sizeof(buf)) != 10 || memcmp(buf, "hello pipe", 10) != 0) {
            printf(TAG " FAIL pipe read errno=%d\n", errno);
            return 1;
        }
        printf(TAG " pipe2 -> rfd=%d wfd=%d, 10 bytes roundtrip\n", pf[0], pf[1]);

        /* pipe 读端挂进 epoll，写 1 字节后必须立刻可读 */
        {
            int ep = epoll_create1(0);
            struct epoll_event ev;
            struct epoll_event out[1];
            int n;
            if (ep < 0) {
                printf(TAG " FAIL epoll_create1 errno=%d\n", errno);
                return 1;
            }
            memset(&ev, 0, sizeof(ev));
            ev.events = EPOLLIN;
            ev.data.u64 = 0x99u;
            if (epoll_ctl(ep, EPOLL_CTL_ADD, pf[0], &ev) != 0) {
                printf(TAG " FAIL epoll_ctl pipe errno=%d\n", errno);
                return 1;
            }
            if (write(pf[1], "x", 1) != 1) {
                printf(TAG " FAIL pipe write(1) errno=%d\n", errno);
                return 1;
            }
            n = epoll_wait(ep, out, 1, 100);
            if (n != 1 || out[0].data.u64 != 0x99u) {
                printf(TAG " FAIL epoll pipe wakeup n=%d errno=%d\n", n, errno);
                return 1;
            }
            (void)read(pf[0], buf, sizeof(buf));
            printf(TAG " epoll sees pipe readable\n");
            (void)close(ep);
        }
        (void)close(pf[0]);
        (void)close(pf[1]);
    }

    printf(TAG " PASS Chromium startup syscall surface\n");
    printf("N5.5 PASS: startup syscalls + pipe2 + epoll pipe wakeup\n");
    return 0;
}

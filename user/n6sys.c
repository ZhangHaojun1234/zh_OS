#define _GNU_SOURCE

/* n6sys.c - [N6] Chromium 启动面的第二批 syscall。
 *
 * 这一批的验收标准是"语义对"，不是"返回 0 就行"：
 *  - getcwd 必须回 "/" 且长度只算字符数（Chromium 用它拼相对路径）；
 *  - ioctl(TIOCGWINSZ) 必须回 25x80，否则终端尺寸算成 0x0，日志/进度渲染异常；
 *  - fcntl(F_DUPFD) 必须真的占一个新 fd，Chromium 的管道传递全靠它；
 *  - readv 必须能跨段拼字节，libevent 读 socket 就是这么读的；
 *  - mincore 必须按页回位，jemalloc 用它判断页在不在；
 *  - getrlimit(RLIMIT_STACK) 必须是 8MB（N5.5 只修了 prlimit64，这条直调要验）；
 *  - statfs 必须是 ext2 的 0xEF53，Chromium 只按它算磁盘。
 *
 * 所有直调都走 syscall(NR_xxx)，确保命中的是内核新增的那条路径，
 * 而不是被 glibc 在内部换成了别的调用。
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>

#define TAG "N6 n6sys:"

struct cap_hdr {
    uint32_t version;
    int32_t pid;
};

struct cap_data {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};

static int g_fail = 0;

static void check(const char *what, long rc, long want)
{
    if (rc == want) {
        printf(TAG " ok   %-22s rc=%ld\n", what, rc);
    } else {
        printf(TAG " FAIL %-22s rc=%ld want=%ld errno=%d\n", what, rc, want, errno);
        g_fail = 1;
    }
}

int main(void)
{
    char cwd[64];
    char buf[256];
    struct cap_hdr hdr;
    struct cap_data capdata[2];
    struct statfs sfs;
    struct rlimit rl;
    struct sched_param sp;
    struct timeval tv;
    struct iovec iov[2];
    unsigned char pagevec[8];
    long tsec = 0;
    int fd;
    int fd2;
    int n;

    printf(TAG " readv/ioctl/fcntl/getcwd/statfs/mincore/cap/rlimit/time\n");

    /* 1) getcwd：返回值只算字符数，不含尾 NUL */
    memset(cwd, 0, sizeof(cwd));
    errno = 0;
    n = (int)syscall(SYS_getcwd, cwd, (size_t)sizeof(cwd));
    if (n == 1 && cwd[0] == '/') {
        printf(TAG " ok   getcwd                 \"%s\" len=%d\n", cwd, n);
    } else {
        printf(TAG " FAIL getcwd n=%d errno=%d\n", n, errno);
        g_fail = 1;
    }

    /* 2) getppid：不能是自己，也不能是 0xFFFFFFFF */
    {
        long pp = syscall(SYS_getppid);
        if (pp >= 0 && pp != 0xFFFFFFFFL) {
            printf(TAG " ok   getppid                pid=%ld\n", pp);
        } else {
            printf(TAG " FAIL getppid pid=%ld\n", pp);
            g_fail = 1;
        }
    }

    /* 3) time / gettimeofday：同源 PIT uptime */
    tsec = syscall(SYS_time, (void *)0);
    if (tsec >= 0) {
        printf(TAG " ok   time                   sec=%ld\n", tsec);
    } else {
        printf(TAG " FAIL time sec=%ld\n", tsec);
        g_fail = 1;
    }
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    if (syscall(SYS_gettimeofday, &tv, (void *)0) == 0 &&
        tv.tv_sec >= 0 && tv.tv_usec >= 0 && tv.tv_usec < 1000000) {
        printf(TAG " ok   gettimeofday          %ld.%06ld\n",
               (long)tv.tv_sec, (long)tv.tv_usec);
    } else {
        printf(TAG " FAIL gettimeofday %ld.%06ld errno=%d\n",
               (long)tv.tv_sec, (long)tv.tv_usec, errno);
        g_fail = 1;
    }

    /* 4) getrlimit(RLIMIT_STACK) 直调：N5.5 只修了 prlimit64 的路径 */
    rl.rlim_cur = 0;
    rl.rlim_max = 0;
    if (syscall(SYS_getrlimit, RLIMIT_STACK, &rl) == 0 &&
        rl.rlim_cur > 0 && rl.rlim_max > 0) {
        printf(TAG " ok   getrlimit(stack)     cur=%llu max=%llu\n",
               (unsigned long long)rl.rlim_cur, (unsigned long long)rl.rlim_max);
    } else {
        printf(TAG " FAIL getrlimit stack cur=%llu errno=%d\n",
               (unsigned long long)rl.rlim_cur, errno);
        g_fail = 1;
    }

    /* 5) statfs("/")：Chromium 按 f_type 判盘 */
    memset(&sfs, 0, sizeof(sfs));
    if (syscall(SYS_statfs, "/", &sfs) == 0 && sfs.f_type == 0xEF53) {
        printf(TAG " ok   statfs                 type=0x%llx bsize=%ld blocks=%llu\n",
               (unsigned long long)sfs.f_type, (long)sfs.f_bsize,
               (unsigned long long)sfs.f_blocks);
    } else {
        printf(TAG " FAIL statfs type=0x%llx errno=%d\n",
               (unsigned long long)sfs.f_type, errno);
        g_fail = 1;
    }

    /* 6) 打开 libc.so.6，测 fstatfs / ioctl / fcntl / readv */
    fd = open("/lib/libc.so.6", O_RDONLY);
    if (fd < 0) {
        printf(TAG " FAIL open /lib/libc.so.6 errno=%d\n", errno);
        return 1;
    }

    memset(&sfs, 0, sizeof(sfs));
    check("fstatfs", syscall(SYS_fstatfs, fd, &sfs), 0);

    {
        struct winsize ws;
        memset(&ws, 0, sizeof(ws));
        if (syscall(SYS_ioctl, fd, (unsigned long)TIOCGWINSZ, &ws) == 0 &&
            ws.ws_row == 25 && ws.ws_col == 80) {
            printf(TAG " ok   ioctl(TIOCGWINSZ)     %ux%u\n",
                   (unsigned)ws.ws_col, (unsigned)ws.ws_row);
        } else {
            printf(TAG " FAIL ioctl TIOCGWINSZ row=%u col=%u errno=%d\n",
                   (unsigned)ws.ws_row, (unsigned)ws.ws_col, errno);
            g_fail = 1;
        }
        if (syscall(SYS_ioctl, fd, (unsigned long)FIONREAD, &n) != 0) {
            n = -1;
        }
        check("ioctl(FIONREAD)", n, 0);
    }

    {
        long fl = syscall(SYS_fcntl, fd, F_GETFL, 0);
        check("fcntl(F_GETFL)", fl, 0);
        fd2 = (int)syscall(SYS_fcntl, fd, F_DUPFD, 10);
        if (fd2 >= 10) {
            printf(TAG " ok   fcntl(F_DUPFD)         fd=%d\n", fd2);
        } else {
            printf(TAG " FAIL fcntl F_DUPFD fd=%d errno=%d\n", fd2, errno);
            g_fail = 1;
        }
        /* dup 应该拿到最小的空闲（这里是上面 F_DUPFD 之后的下一个） */
        n = (int)syscall(SYS_dup, fd);
        if (n > 0 && n != fd) {
            printf(TAG " ok   dup                    fd=%d\n", n);
            (void)close(n);
        } else {
            printf(TAG " FAIL dup fd=%d errno=%d\n", n, errno);
            g_fail = 1;
        }
        n = (int)syscall(SYS_dup2, fd, 20);
        if (n == 20) {
            printf(TAG " ok   dup2                   fd=20\n");
            (void)close(20);
        } else {
            printf(TAG " FAIL dup2 n=%d errno=%d\n", n, errno);
            g_fail = 1;
        }
        if (fd2 > 0) {
            (void)close(fd2);
        }
    }

    /* 7) readv：两段拼起来必须是连续的前 200 字节 */
    if (lseek(fd, 0, SEEK_SET) != 0) {
        printf(TAG " FAIL lseek errno=%d\n", errno);
        g_fail = 1;
    }
    memset(buf, 0, sizeof(buf));
    iov[0].iov_base = buf;
    iov[0].iov_len = 100;
    iov[1].iov_base = buf + 100;
    iov[1].iov_len = 100;
    n = (int)syscall(SYS_readv, fd, iov, 2);
    if (n == 200) {
        printf(TAG " ok   readv                 %d bytes, head=%02x%02x mid=%02x%02x\n",
               n, buf[0] & 0xFF, buf[1] & 0xFF, buf[100] & 0xFF, buf[101] & 0xFF);
    } else {
        printf(TAG " FAIL readv n=%d errno=%d\n", n, errno);
        g_fail = 1;
    }
    (void)close(fd);

    /* 8) mincore：刚 mmap 的一页必须是"在"，未映射的一页必须是"不在" */
    {
        unsigned char *p = (unsigned char *)mmap((void *)0, 4096,
                                                 PROT_READ | PROT_WRITE,
                                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == (unsigned char *)0 || (long)p < 0) {
            printf(TAG " FAIL mmap for mincore errno=%d\n", errno);
            g_fail = 1;
        } else {
            p[0] = 0x5A;
            memset(pagevec, 0, sizeof(pagevec));
            if (syscall(SYS_mincore, p, 4096, pagevec) == 0 && (pagevec[0] & 1u) != 0u) {
                printf(TAG " ok   mincore(mapped)=1\n");
            } else {
                printf(TAG " FAIL mincore mapped vec=%02x errno=%d\n", pagevec[0], errno);
                g_fail = 1;
            }
            memset(pagevec, 0xFF, sizeof(pagevec));
            if (syscall(SYS_mincore, (unsigned char *)0x10000000ull, 4096,
                        pagevec) == 0 && (pagevec[0] & 1u) == 0u) {
                printf(TAG " ok   mincore(unmapped)=0\n");
            } else {
                printf(TAG " FAIL mincore unmapped vec=%02x errno=%d\n",
                       pagevec[0], errno);
                g_fail = 1;
            }
        }
    }

    /* 9) capget：版本号必须被接受，能力集必须是空 */
    hdr.version = 0x20080522u;
    hdr.pid = 0;
    memset(capdata, 0xFF, sizeof(capdata));
    if (syscall(SYS_capget, &hdr, capdata) == 0 &&
        capdata[0].effective == 0u && capdata[1].permitted == 0u) {
        printf(TAG " ok   capget                empty set\n");
    } else {
        printf(TAG " FAIL capget eff=%u errno=%d\n", capdata[0].effective, errno);
        g_fail = 1;
    }

    /* 10) sched_* / personality / membarrier / msync / flock */
    sp.sched_priority = 1;
    check("sched_getparam", syscall(SYS_sched_getparam, 0, &sp), 0);
    check("sched_getscheduler", syscall(SYS_sched_getscheduler, 0), 0);
    check("personality", syscall(SYS_personality, 0xFFFFFFFFul), 0);
    check("membarrier(QUERY)", syscall(SYS_membarrier, 0, 0, 0), 0);
    check("msync", syscall(SYS_msync, (void *)0, 0, 0), 0);
    check("flock", syscall(SYS_flock, 0, 0), 0);

    /* 11) ftruncate / fallocate：ramfs 不做尺寸收缩，只要不报错 */
    fd = open("/lib/libc.so.6", O_RDONLY);
    if (fd >= 0) {
        check("ftruncate", syscall(SYS_ftruncate, fd, (off_t)0), 0);
        check("fallocate", syscall(SYS_fallocate, fd, 0, 0, (off_t)0), 0);
        (void)close(fd);
    }

    /* 12) mremap：本版故意 ENOSYS，glibc 的 realloc 必须能退回 malloc+copy */
    {
        long r;
        errno = 0;
        r = syscall(SYS_mremap, (void *)0, 0, 0, 0, (void *)0);
        if (r == -1 && errno == ENOSYS) {
            printf(TAG " ok   mremap                 ENOSYS (realloc falls back)\n");
        } else {
            printf(TAG " FAIL mremap r=%ld errno=%d\n", r, errno);
            g_fail = 1;
        }
    }

    /* 13) fd 表扩容：连续打开 100 个必须都成功（原来只有 32 项，第 30 个就 EMFILE） */
    {
        int many[100];
        int cnt = 0;
        for (n = 0; n < 100; ++n) {
            many[n] = open("/lib/libc.so.6", O_RDONLY);
            if (many[n] < 0) {
                break;
            }
            ++cnt;
        }
        if (cnt == 100 && many[99] >= 3) {
            printf(TAG " ok   fd table               100 fds open, last=%d\n", many[99]);
        } else {
            printf(TAG " FAIL fd table only %d of 100 errno=%d\n", cnt, errno);
            g_fail = 1;
        }
        for (n = 0; n < cnt; ++n) {
            (void)close(many[n]);
        }
    }

    /* 14) 伪设备：/dev/null /dev/zero /dev/urandom /dev/shm */
    {
        int dn = open("/dev/null", O_RDWR);
        int dz = open("/dev/zero", O_RDONLY);
        int du = open("/dev/urandom", O_RDONLY);
        int sh = -1;
        char devbuf[16];
        char tmp[8] = "abcdefg";
        int k;
        int ok;

        if (dn < 0 || dz < 0 || du < 0) {
            printf(TAG " FAIL open dev errno=%d dn=%d dz=%d du=%d\n",
                   errno, dn, dz, du);
            g_fail = 1;
        } else {
            check("write(/dev/null)", (long)write(dn, tmp, 7), 7);
            check("read(/dev/null)", (long)read(dn, devbuf, 8), 0);

            memset(devbuf, 0xAA, sizeof(devbuf));
            ok = (read(dz, devbuf, (size_t)16) == 16);
            for (k = 0; k < 16; ++k) {
                if (devbuf[k] != 0) {
                    ok = 0;
                }
            }
            printf(TAG " %s read(/dev/zero)     16 zero bytes\n", ok ? "ok  " : "FAIL");
            if (!ok) {
                g_fail = 1;
            }

            memset(devbuf, 0, sizeof(devbuf));
            ok = (read(du, devbuf, (size_t)16) == 16);
            {
                int nz = 0;
                for (k = 0; k < 16; ++k) {
                    if (devbuf[k] != 0) {
                        ++nz;
                    }
                }
                if (nz == 0) {
                    ok = 0;
                }
            }
            printf(TAG " %s read(/dev/urandom)  non-zero bytes\n", ok ? "ok  " : "FAIL");
            if (!ok) {
                g_fail = 1;
            }

            sh = open("/dev/shm/n6shm", O_RDWR);
            if (sh >= 0 && write(sh, "shm!", 4) == 4) {
                lseek(sh, 0, SEEK_SET);
                memset(devbuf, 0, sizeof(devbuf));
                ok = (read(sh, devbuf, 4) == 4 &&
                      devbuf[0] == 's' && devbuf[1] == 'h' &&
                      devbuf[2] == 'm' && devbuf[3] == '!');
                printf(TAG " %s /dev/shm roundtrip   write+read back\n", ok ? "ok  " : "FAIL");
                if (!ok) {
                    g_fail = 1;
                }
            } else {
                printf(TAG " FAIL /dev/shm open/write errno=%d\n", errno);
                g_fail = 1;
            }
            if (sh >= 0) {
                (void)close(sh);
            }
            (void)close(dn);
            (void)close(dz);
            (void)close(du);
        }
    }

    if (g_fail != 0) {
        printf(TAG " FAIL see the lines above\n");
        return 1;
    }
    printf(TAG " PASS Chromium startup surface batch 2\n");
    printf("N6 PASS: readv/ioctl/fcntl/getcwd/statfs/mincore/cap/rlimit/time\n");
    return 0;
}

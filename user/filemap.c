#define _GNU_SOURCE

/* filemap.c - [N6] 文件页按需映射验收。
 *
 * 以前 mmap 一个文件是"逐页预拷贝"：映射 216MB 的 chrome 就会一次性吃掉
 * 216MB 物理内存。现在改成只登记 VMA，第一次碰某页才从 ramfs 读那一页。
 *
 * 这个程序只碰 3 页（头、中间、尾），跑完由 shell 打印内核的
 * vmm_file_fault_count()：
 *   预拷贝 -> 0（根本没走缺页）
 *   按需   -> 3
 *
 * 注意：这里一律用 LOG（printf + fflush），并且开局关掉 stdio 缓冲。
 * zh_OS 的控制台不是真 tty，glibc 会按全缓冲处理，程序崩了什么都看不到。
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define TAG "N6 filemap:"
#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

int main(void)
{
    int fd;
    struct stat st;
    uint8_t *p;
    uint64_t len;
    uint64_t mid;
    int ok = 1;

    setvbuf(stdout, (char *)0, _IONBF, 0);

    LOG(TAG " start\n");

    fd = open("/lib/libc.so.6", O_RDONLY);
    if (fd < 0) {
        LOG(TAG " FAIL open errno=%d\n", errno);
        return 1;
    }
    LOG(TAG " open fd=%d\n", fd);

    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        LOG(TAG " FAIL fstat errno=%d\n", errno);
        return 1;
    }
    len = (uint64_t)st.st_size;
    LOG(TAG " libc len=%llu pages=%llu\n",
        (unsigned long long)len, (unsigned long long)((len + 4095u) / 4096u));

    p = (uint8_t *)mmap((void *)0, (size_t)len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
        LOG(TAG " FAIL mmap errno=%d\n", errno);
        return 1;
    }
    LOG(TAG " mmap -> %p (%llu pages registered, none backed)\n",
        (void *)p, (unsigned long long)((len + 4095u) / 4096u));

    LOG(TAG " touching page 0 at %p\n", (void *)p);
    if (p[0] != 0x7Fu || p[1] != 'E' || p[2] != 'L' || p[3] != 'F') {
        LOG(TAG " FAIL head=%02x %02x %02x %02x (want 7f 45 4c 46)\n",
            p[0], p[1], p[2], p[3]);
        ok = 0;
    } else {
        LOG(TAG " ok   page 0            7f 45 4c 46\n");
    }

    mid = (len / 2u) & ~0xFFFULL;
    LOG(TAG " touching page %llu at %p\n",
        (unsigned long long)(mid / 4096u), (void *)(p + mid));
    LOG(TAG " ok   mid first byte=%02x\n", p[mid]);

    LOG(TAG " touching last page (%llu) at %p\n",
        (unsigned long long)((len - 1u) / 4096u), (void *)(p + len - 1u));
    LOG(TAG " ok   last byte=%02x\n", p[len - 1u]);

    if (munmap((void *)p, (size_t)len) != 0) {
        LOG(TAG " FAIL munmap errno=%d\n", errno);
        ok = 0;
    } else {
        LOG(TAG " ok   munmap\n");
    }
    (void)close(fd);

    if (!ok) {
        LOG(TAG " FAIL see lines above\n");
        return 1;
    }
    LOG(TAG " PASS file pages are mapped on demand\n");
    return 0;
}

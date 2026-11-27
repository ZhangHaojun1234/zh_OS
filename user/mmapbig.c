/* N5.2d：验证 16TB 高区的 1GB/2GB PROT_NONE 保留区。
 * Chrome/V8 在 64 位下会先 mmap 一大片 PROT_NONE，真正用了才 mprotect。
 * 这个测试只碰首尾两页，确认页表惰性、VMA 权限和 munmap 都正常。 */
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    const size_t one_gb = (size_t)1 << 30;
    const size_t two_gb = (size_t)2 << 30;
    void *p;
    void *q;
    volatile char *a;
    volatile char *b;

    p = mmap((void *)0, one_gb, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    printf("N5.2d mmap 1GB PROT_NONE -> %p\n", p);
    if (p == MAP_FAILED) {
        puts("N5.2d FAIL: 1GB reservation");
        return 2;
    }

    if (mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0) {
        puts("N5.2d FAIL: mprotect head");
        return 3;
    }
    a = (volatile char *)p;
    a[0] = 42;
    if (a[0] != 42) {
        puts("N5.2d FAIL: head write/read");
        return 4;
    }

    /* fork 后子进程继承高区 VMA 和 COW 页；子写 a[0] 触发高区 COW。 */
    {
        pid_t pid = fork();
        int status = 0;
        if (pid == 0) {
            a[0] = 99;
            _exit(a[0] == 99 ? 0 : 1);
        }
        if (pid < 0 || waitpid(pid, &status, 0) != pid ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            puts("N5.2d FAIL: fork high COW");
            return 10;
        }
        if (a[0] != 42) {
            puts("N5.2d FAIL: parent page polluted by child");
            return 11;
        }
    }

    if (mprotect((char *)p + one_gb - 4096, 4096, PROT_READ | PROT_WRITE) != 0) {
        puts("N5.2d FAIL: mprotect tail");
        return 5;
    }
    b = (volatile char *)p + one_gb - 4096;
    b[0] = 7;
    if (b[0] != 7) {
        puts("N5.2d FAIL: tail write/read");
        return 6;
    }

    if (munmap(p, one_gb) != 0) {
        puts("N5.2d FAIL: munmap 1GB");
        return 7;
    }

    q = mmap((void *)0, two_gb, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    printf("N5.2d mmap 2GB PROT_NONE -> %p\n", q);
    if (q == MAP_FAILED) {
        puts("N5.2d FAIL: 2GB reservation");
        return 8;
    }
    if (munmap(q, two_gb) != 0) {
        puts("N5.2d FAIL: munmap 2GB");
        return 9;
    }

    puts("N5.2d PASS: high VA reservation + lazy PT + mprotect + munmap OK");
    return 0;
}

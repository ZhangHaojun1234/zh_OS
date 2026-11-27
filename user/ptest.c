/* [N5.5b] pthread 栈尺寸诊断：看 glibc 认为的默认栈多大、mmap 真给了多大。 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>

int main(void)
{
    pthread_attr_t a;
    size_t sz = 0;
    int rc;
    struct rlimit rl;
    void *p;

    puts("N5.5b ptest: pthread stack size probe");

    rc = pthread_attr_init(&a);
    printf("attr_init rc=%d\n", rc);
    rc = pthread_attr_getstacksize(&a, &sz);
    printf("attr_getstacksize rc=%d size=%zu pagesize=%d\n",
           rc, sz, (int)getpagesize());

    if (getrlimit(RLIMIT_STACK, &rl) == 0) {
        printf("rlimit stack cur=%zu max=%zu\n",
               (size_t)rl.rlim_cur, (size_t)rl.rlim_max);
    } else {
        puts("getrlimit failed");
    }

    pthread_attr_setstacksize(&a, (size_t)(8u * 1024u * 1024u));
    sz = 0;
    pthread_attr_getstacksize(&a, &sz);
    printf("after set 8M: size=%zu\n", sz);

    p = mmap((void *)0, 8u * 1024u * 1024u + 4096u,
             PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    printf("mmap 8M returned %p\n", p);
    if (p != (void *)-1) {
        volatile char *c = (volatile char *)p;
        c[0] = 1;
        c[8u * 1024u * 1024u + 4095u] = 1;
        puts("touch both ends ok");
    }
    puts("N5.5b ptest done");
    return 0;
}

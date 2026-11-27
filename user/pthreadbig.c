/* N5.2：动态 glibc 默认 8MB 线程栈。
 * N5.1 的 pthreaddemo 显式把线程栈压到 256KB；这里故意不设 stacksize，
 * 让 glibc 走 x86_64 默认 8MB，验证用户地址空间扩到 64MB + 64MB 后能装下。 */
#include <pthread.h>
#include <stdio.h>

static int g_value;

static void *worker(void *arg)
{
    g_value = (int)(long)arg;
    puts("N5.2 pthread: worker running on default 8MB stack");
    return (void *)(long)(g_value + 1);
}

int main(void)
{
    pthread_t t;
    void *ret = (void *)0;
    int rc;

    puts("N5.2 pthread: main start");
    puts("N5.2 pthread: creating with default stack size");

    rc = pthread_create(&t, (const pthread_attr_t *)0, worker, (void *)41);
    if (rc != 0) {
        printf("pthread_create failed: %d\n", rc);
        return 2;
    }
    puts("N5.2 pthread: created");

    rc = pthread_join(t, &ret);
    if (rc != 0) {
        printf("pthread_join failed: %d\n", rc);
        return 3;
    }

    printf("N5.2 pthread: joined ret=%d g=%d\n", (int)(long)ret, g_value);
    if ((int)(long)ret != 42 || g_value != 41) {
        puts("N5.2 FAIL: wrong thread result");
        return 4;
    }
    puts("N5.2 PASS: default 8MB pthread stack OK");
    return 0;
}

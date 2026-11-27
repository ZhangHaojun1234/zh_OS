/* N5.1：动态 glibc 的 pthread_create / pthread_join 最小闭环。
 * 用 256KB 线程栈，先避开默认 8MB 栈对当前 16MB 用户地址空间的压力。 */
#include <pthread.h>
#include <stdio.h>

static int g_value;

static void *worker(void *arg)
{
    g_value = (int)(long)arg;
    puts("N5.1 pthread: worker running");
    return (void *)(long)(g_value + 1);
}

int main(void)
{
    pthread_t t;
    pthread_attr_t attr;
    void *ret = (void *)0;
    int rc;

    puts("N5.1 pthread: main start");

    rc = pthread_attr_init(&attr);
    if (rc != 0) {
        printf("pthread_attr_init failed: %d\n", rc);
        return 1;
    }
    rc = pthread_attr_setstacksize(&attr, 256u * 1024u);
    if (rc != 0) {
        printf("pthread_attr_setstacksize failed: %d\n", rc);
        return 1;
    }

    rc = pthread_create(&t, &attr, worker, (void *)41);
    if (rc != 0) {
        printf("pthread_create failed: %d\n", rc);
        return 2;
    }
    puts("N5.1 pthread: created");

    rc = pthread_join(t, &ret);
    if (rc != 0) {
        printf("pthread_join failed: %d\n", rc);
        return 3;
    }

    printf("N5.1 pthread: joined ret=%d g=%d\n", (int)(long)ret, g_value);
    if ((int)(long)ret != 42 || g_value != 41) {
        puts("N5.1 FAIL: wrong thread result");
        return 4;
    }
    puts("N5.1 PASS: pthread_create/join OK");
    return 0;
}

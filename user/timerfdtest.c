/* timerfdtest.c - [N5.4d] timerfd。
 *
 * Chromium 的 base::Timer / DeadlineTimer 不在进程里起线程睡觉，而是
 * 一个 timerfd 挂进 epoll：到点变成可读，消息循环被唤醒。
 * 所以 timerfd_create / settime / gettime 三件套 + epoll 就绪判定必须对。
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

#define TAG "N5.4d timerfdtest:"

/* epoll 等到可读后把过期计数读出来。 */
static int wait_read(int epfd, int tfd, int timeout_ms, uint64_t *exp)
{
    struct epoll_event out[2];
    int n;

    n = epoll_wait(epfd, out, 2, timeout_ms);
    if (n <= 0) {
        return n;
    }
    if (read(tfd, exp, sizeof(*exp)) != (ssize_t)sizeof(*exp)) {
        return -1;
    }
    return n;
}

int main(void)
{
    int tfd;
    int epfd;
    int n;
    struct itimerspec its;
    struct itimerspec got;
    struct epoll_event ev;
    uint64_t exp = 0u;

    printf(TAG " timerfd_create + epoll\n");

    tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (tfd < 0) {
        printf(TAG " FAIL timerfd_create errno=%d\n", errno);
        return 1;
    }
    printf(TAG " timerfd = %d\n", tfd);

    epfd = epoll_create1(0);
    if (epfd < 0) {
        printf(TAG " FAIL epoll_create1 errno=%d\n", errno);
        return 1;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = 0x77u;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, tfd, &ev) != 0) {
        printf(TAG " FAIL epoll_ctl ADD errno=%d\n", errno);
        return 1;
    }

    /* 1) 单次 100ms：到点必须变可读，read 出 1 次 */
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 100000000;
    if (timerfd_settime(tfd, 0, &its, (struct itimerspec *)0) != 0) {
        printf(TAG " FAIL settime(one-shot) errno=%d\n", errno);
        return 1;
    }
    n = wait_read(epfd, tfd, 600, &exp);
    if (n != 1 || exp != 1u) {
        printf(TAG " FAIL one-shot n=%d exp=%llu errno=%d\n",
               n, (unsigned long long)exp, errno);
        return 1;
    }
    printf(TAG " one-shot 100ms -> readable, expirations=1\n");

    /* 2) 周期 100ms：睡 350ms 再读，累计次数应 >= 3（验证 interval 累加） */
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 100000000;
    its.it_interval.tv_nsec = 100000000;
    if (timerfd_settime(tfd, 0, &its, (struct itimerspec *)0) != 0) {
        printf(TAG " FAIL settime(periodic) errno=%d\n", errno);
        return 1;
    }
    (void)poll((struct pollfd *)0, 0, 350);
    exp = 0u;
    n = wait_read(epfd, tfd, 300, &exp);
    if (n != 1 || exp < 3u) {
        printf(TAG " FAIL periodic n=%d exp=%llu errno=%d\n",
               n, (unsigned long long)exp, errno);
        return 1;
    }
    printf(TAG " periodic 100ms -> expirations=%llu after 350ms\n",
           (unsigned long long)exp);

    /* 3) gettime 应给出非零剩余时间（enabled 状态） */
    memset(&got, 0, sizeof(got));
    if (timerfd_gettime(tfd, &got) != 0) {
        printf(TAG " FAIL gettime errno=%d\n", errno);
        return 1;
    }
    if (got.it_value.tv_sec == 0 && got.it_value.tv_nsec == 0) {
        printf(TAG " FAIL gettime returned disarmed timer\n");
        return 1;
    }

    /* 4) 解除布防：epoll 必须干净超时返回 0 */
    memset(&its, 0, sizeof(its));
    if (timerfd_settime(tfd, 0, &its, (struct itimerspec *)0) != 0) {
        printf(TAG " FAIL disarm errno=%d\n", errno);
        return 1;
    }
    exp = 0u;
    n = wait_read(epfd, tfd, 300, &exp);
    if (n != 0) {
        printf(TAG " FAIL disarm n=%d errno=%d\n", n, errno);
        return 1;
    }
    printf(TAG " disarm -> epoll timeout 0\n");

    (void)close(tfd);
    (void)close(epfd);

    printf(TAG " PASS timerfd one-shot + periodic + disarm\n");
    printf("N5.4d PASS: timerfd for Chromium base::Timer\n");
    return 0;
}

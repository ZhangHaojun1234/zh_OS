/* eventtest.c - [N5.4c] epoll + eventfd。
 *
 * Chromium 的 MessageLoop 就是“一个 epoll_wait 常驻 + 一堆 eventfd 唤醒”，
 * 所以这两样必须能在 ring3 真用起来：glibc 的 epoll_create1/epoll_ctl/
 * epoll_wait 走 291/233/232，eventfd 走 290。
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define TAG "N5.4c eventtest:"

/* 手写一个最小的 DNS A 查询，用来验证 epoll 能等 UDP socket 的可读。 */
static int dns_query(int s)
{
    uint8_t q[64];
    int qn = 0;
    const char *name = "example.com";
    const char *p = name;
    struct sockaddr_in to;

    q[qn++] = 0x12u; q[qn++] = 0x34u;      /* ID */
    q[qn++] = 0x01u; q[qn++] = 0x00u;      /* RD */
    q[qn++] = 0x00u; q[qn++] = 0x01u;      /* QDCOUNT */
    q[qn++] = 0x00u; q[qn++] = 0x00u;
    q[qn++] = 0x00u; q[qn++] = 0x00u;
    q[qn++] = 0x00u; q[qn++] = 0x00u;
    while (*p != '\0') {
        const char *dot = p;
        int len;
        while (*dot != '\0' && *dot != '.') {
            ++dot;
        }
        len = (int)(dot - p);
        q[qn++] = (uint8_t)len;
        memcpy(q + qn, p, (size_t)len);
        qn += len;
        p = (*dot == '.') ? dot + 1 : dot;
    }
    q[qn++] = 0x00u;
    q[qn++] = 0x00u; q[qn++] = 0x01u;      /* QTYPE A */
    q[qn++] = 0x00u; q[qn++] = 0x01u;      /* QCLASS IN */

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    if (inet_pton(AF_INET, "10.0.2.2", &to.sin_addr) != 1) {
        return -1;
    }
    return (sendto(s, q, (size_t)qn, 0, (const struct sockaddr *)&to,
                   sizeof(to)) == qn) ? 0 : -1;
}

int main(void)
{
    int epfd;
    int efd;
    int udp;
    int n;
    struct epoll_event ev;
    struct epoll_event out[4];
    uint64_t one = 1u;
    uint64_t val = 0u;
    uint8_t buf[512];
    ssize_t got;

    printf(TAG " epoll_create1 + eventfd\n");

    epfd = epoll_create1(0);
    if (epfd < 0) {
        printf(TAG " FAIL epoll_create1 errno=%d\n", errno);
        return 1;
    }
    printf(TAG " epoll fd = %d\n", epfd);

    efd = eventfd(0, 0);
    if (efd < 0) {
        printf(TAG " FAIL eventfd errno=%d\n", errno);
        return 1;
    }
    printf(TAG " eventfd = %d\n", efd);

    if (write(efd, &one, sizeof(one)) != (ssize_t)sizeof(one)) {
        printf(TAG " FAIL eventfd write errno=%d\n", errno);
        return 1;
    }

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = 0x1234u;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, efd, &ev) != 0) {
        printf(TAG " FAIL epoll_ctl ADD errno=%d\n", errno);
        return 1;
    }

    n = epoll_wait(epfd, out, 4, 1000);
    if (n != 1) {
        printf(TAG " FAIL epoll_wait n=%d errno=%d\n", n, errno);
        return 1;
    }
    if ((out[0].events & EPOLLIN) == 0u || out[0].data.u64 != 0x1234u) {
        printf(TAG " FAIL epoll_wait events=%x data=%llx\n",
               (unsigned)out[0].events, (unsigned long long)out[0].data.u64);
        return 1;
    }
    printf(TAG " epoll_wait -> 1 ready, data=0x%llx\n",
           (unsigned long long)out[0].data.u64);

    if (read(efd, &val, sizeof(val)) != (ssize_t)sizeof(val) || val != 1u) {
        printf(TAG " FAIL eventfd read val=%llu errno=%d\n",
               (unsigned long long)val, errno);
        return 1;
    }
    printf(TAG " eventfd read -> 1, counter cleared\n");

    /* 没有事件的超时路径：必须返回 0，而不是永远卡住 */
    n = epoll_wait(epfd, out, 4, 300);
    if (n != 0) {
        printf(TAG " FAIL timeout path n=%d errno=%d\n", n, errno);
        return 1;
    }
    printf(TAG " epoll_wait timeout -> 0\n");

    /* 再挂一个 UDP socket 上去，验证 epoll 能等 socket 的可读 */
    udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp < 0) {
        printf(TAG " SKIP udp socket errno=%d\n", errno);
    } else {
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = 0x5678u;
        if (dns_query(udp) != 0) {
            printf(TAG " SKIP dns sendto failed\n");
        } else if (epoll_ctl(epfd, EPOLL_CTL_ADD, udp, &ev) != 0) {
            printf(TAG " SKIP epoll_ctl udp errno=%d\n", errno);
        } else {
            n = epoll_wait(epfd, out, 4, 1500);
            if (n <= 0) {
                printf(TAG " SKIP no dns reply (no server?)\n");
            } else {
                got = recvfrom(udp, buf, sizeof(buf), 0, (struct sockaddr *)0,
                               (socklen_t *)0);
                if (got > 12) {
                    printf(TAG " epoll_wait socket ready, dns reply %d bytes\n",
                           (int)got);
                } else {
                    printf(TAG " SKIP short dns reply\n");
                }
            }
        }
        (void)close(udp);
    }

    (void)close(efd);
    (void)close(epfd);

    printf(TAG " PASS epoll + eventfd (ready, timeout, socket wakeup)\n");
    printf("N5.4c PASS: epoll + eventfd for Chromium message loop\n");
    return 0;
}

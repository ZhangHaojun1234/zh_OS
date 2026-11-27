/* dnstest.c - [N5.4b] 用 glibc 自己的解析器走一遍 DNS。
 *
 * 这个程序故意不调用内核的 net_dns_lookup()，而是让 glibc 的 getaddrinfo()
 * 去读 /etc/resolv.conf、建 UDP socket、bind、sendto/recvfrom、poll——
 * 这一整条路径通了，才说明 ring3 的 UDP 面是真的可用，而不是内核替它算好了。
 */

#include <stdio.h>
#include <string.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static void print_a(const char *tag, const struct sockaddr_in *sin)
{
    const unsigned char *b = (const unsigned char *)&sin->sin_addr.s_addr;

    printf("N5.4b dnstest: %s %u.%u.%u.%u\n", tag,
           (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], (unsigned)b[3]);
}

int main(void)
{
    struct addrinfo hints;
    struct addrinfo *res = (struct addrinfo *)0;
    struct addrinfo *p;
    int rc;
    int count = 0;

    printf("N5.4b dnstest: glibc getaddrinfo over UDP\n");

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    printf("N5.4b dnstest: resolving example.com ...\n");
    rc = getaddrinfo("example.com", "80", &hints, &res);
    if (rc != 0) {
        printf("N5.4b FAIL: getaddrinfo rc=%d (%s)\n", rc, gai_strerror(rc));
        return 1;
    }
    for (p = res; p != (struct addrinfo *)0; p = p->ai_next) {
        if (p->ai_family == AF_INET && p->ai_addr != (struct sockaddr *)0) {
            print_a("A record", (const struct sockaddr_in *)p->ai_addr);
            ++count;
        }
    }
    freeaddrinfo(res);
    if (count == 0) {
        printf("N5.4b FAIL: no A record\n");
        return 1;
    }

    res = (struct addrinfo *)0;
    printf("N5.4b dnstest: resolving www.example.com ...\n");
    rc = getaddrinfo("www.example.com", "80", &hints, &res);
    if (rc != 0) {
        printf("N5.4b FAIL: second lookup rc=%d (%s)\n", rc, gai_strerror(rc));
        return 1;
    }
    for (p = res; p != (struct addrinfo *)0; p = p->ai_next) {
        if (p->ai_family == AF_INET && p->ai_addr != (struct sockaddr *)0) {
            print_a("A record", (const struct sockaddr_in *)p->ai_addr);
        }
    }
    freeaddrinfo(res);

    printf("N5.4b PASS: glibc getaddrinfo resolved 2 names over UDP\n");
    return 0;
}

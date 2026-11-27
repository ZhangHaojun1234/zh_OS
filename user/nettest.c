/* nettest.c - [N5.4a] ring3 用 glibc 的 socket()/connect()/send()/recv()/close()
 * 走 zh_OS 的真实 IPv4 TCP（内核 socket 表 -> drivers/http.c -> e1000）。
 *
 * 目标固定为 10.0.2.2:8080：QEMU user-mode 网络和 VirtualBox NAT 都把
 * 10.0.2.2 指向宿主机，所以测试脚本一起就在宿主开个 HTTP 服务即可，
 * 不依赖外网 DNS，也不怕 example.com 的 IP 变动。
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

int main(void)
{
    int fd;
    struct sockaddr_in a;
    int rc;
    const char *req = "GET / HTTP/1.1\r\nHost: 10.0.2.2\r\nConnection: close\r\n\r\n";
    char buf[512];
    int total = 0;
    int rounds = 0;
    int shown = 0;

    printf("N5.4a nettest: socket(AF_INET, SOCK_STREAM)\n");
    fd = socket(AF_INET, SOCK_STREAM, 0);
    printf("N5.4a nettest: socket -> %d (errno=%d)\n", fd, errno);
    if (fd < 0) {
        printf("N5.4a FAIL: socket failed\n");
        return 1;
    }

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(8080);
    a.sin_addr.s_addr = inet_addr("10.0.2.2");
    printf("N5.4a nettest: connect 10.0.2.2:8080\n");
    rc = connect(fd, (struct sockaddr *)&a, sizeof(a));
    printf("N5.4a nettest: connect -> %d (errno=%d)\n", rc, errno);
    if (rc != 0) {
        close(fd);
        printf("N5.4a FAIL: connect failed\n");
        return 1;
    }

    rc = (int)send(fd, req, strlen(req), 0);
    printf("N5.4a nettest: send %d bytes (errno=%d)\n", rc, errno);
    if (rc <= 0) {
        close(fd);
        printf("N5.4a FAIL: send failed\n");
        return 1;
    }

    while (rounds < 40) {
        ssize_t r = recv(fd, buf, sizeof(buf) - 1, 0);
        if (r > 0) {
            total += (int)r;
            if (shown == 0) {
                buf[r] = '\0';
                printf("N5.4a nettest: first chunk: %.80s\n", buf);
                shown = 1;
            }
        } else if (r == 0) {
            break;                       /* 对端关闭 */
        } else {
            ++rounds;                    /* EAGAIN：这一轮没数据，继续等 */
        }
    }
    printf("N5.4a nettest: recv total=%d bytes\n", total);
    close(fd);

    if (total > 0) {
        printf("N5.4a PASS: ring3 socket + TCP recv over e1000\n");
        return 0;
    }
    printf("N5.4a FAIL: no bytes received\n");
    return 1;
}

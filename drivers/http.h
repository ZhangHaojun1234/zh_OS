/* http.h - M48：最小 HTTP 下载器（TCP + HTTP/1.0 GET + ext2 流式落盘） */

#ifndef ZH_OS_HTTP_H
#define ZH_OS_HTTP_H

#include <stdint.h>

/* 下载 url（只支持 http://，host 可以是点分 IP 或域名）到 ext2 的 save_path。
 * 成功返回 0，*out_len 写实际字节数；失败返回负数并已打印原因。 */
int net_http_get(const char *url, const char *save_path, uint64_t *out_len,
                 uint32_t timeout_ms);

/* 浏览器用：GET 到内存，不落盘。最多收 cap 字节，out_len 回实际长度。 */
int net_http_get_mem(const char *url, uint8_t *buf, uint32_t cap,
                     uint32_t *out_len, uint32_t timeout_ms);

/* [ADD] M50：给 tls.c 用的 TCP 传输层。调用前 http.c 已设置好 peer_ip/port。 */
int http_net_connect(uint32_t timeout_ms);
int http_net_send(const uint8_t *buf, uint32_t len);
int http_net_recv(uint8_t *buf, uint32_t max, uint32_t timeout_ms);

/* [ADD] M52：给 RFB 等非 HTTP 客户端直接打开一条 TCP 连接。
 * host 可以是点分 IPv4 或域名；成功后沿用 http_net_send/http_net_recv。 */
int net_tcp_open(const char *host, uint16_t port, uint32_t timeout_ms);
void net_tcp_close(void);

#endif /* ZH_OS_HTTP_H */
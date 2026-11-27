/* tls.h - M50：TLS 1.2 客户端（ECDHE + AES-128-GCM + SHA-256）
 *
 * 说明：本版完成加密与握手，但暂不校验证书链（等价于 curl -k）。
 * 后续版本再加 RSA/ECDSA 证书验签与可信根。 */

#ifndef ZH_OS_TLS_H
#define ZH_OS_TLS_H

#include <stdint.h>

/* 在已经建立好的 TCP 连接上做 TLS 握手；host 用于 SNI。
 * 成功返回 0，失败返回负数并打印原因。 */
int tls_connect(const char *host, uint32_t timeout_ms);

/* 加密发送（TLS application data）。 */
int tls_write(const uint8_t *buf, uint32_t len);

/* 解密读取；>0 字节数，0 对端关闭，-1 失败/超时。 */
int tls_read(uint8_t *buf, uint32_t max, uint32_t timeout_ms);

#endif

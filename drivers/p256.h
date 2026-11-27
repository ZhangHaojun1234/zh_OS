/* p256.h - M52：NIST P-256（secp256r1）标量乘法，供 TLS ECDHE 使用 */

#ifndef ZH_OS_P256_H
#define ZH_OS_P256_H

#include <stdint.h>

/* out = scalar * G，out 为 64 字节大端 X||Y。返回 0 成功，-1 失败。 */
int p256_base(uint8_t out[64], const uint8_t scalar[32]);

/* out = X(scalar * peer)，peer 为 64 字节大端 X||Y。返回 0 成功，-1 失败。 */
int p256_ecdh(uint8_t out[32], const uint8_t scalar[32], const uint8_t peer[64]);

#endif

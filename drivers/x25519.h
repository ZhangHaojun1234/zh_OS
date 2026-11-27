/* x25519.h - M50：Curve25519 标量乘法（TLS 1.2 ECDHE 用） */

#ifndef ZH_OS_X25519_H
#define ZH_OS_X25519_H

#include <stdint.h>

/* out = scalar * point（point 为 32 字节 u 坐标）；scalar 会在内部 clamp。 */
void x25519_scalarmult(uint8_t out[32], const uint8_t scalar[32],
                       const uint8_t point[32]);

/* out = scalar * G（base point 9）。 */
void x25519_base(uint8_t out[32], const uint8_t scalar[32]);

#endif

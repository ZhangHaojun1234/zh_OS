/* aes_gcm.h - M50：AES-128-GCM（TLS 1.2 AEAD 用） */

#ifndef ZH_OS_AES_GCM_H
#define ZH_OS_AES_GCM_H

#include <stdint.h>

typedef struct {
    uint8_t rk[176];
} aes128_ctx;

void aes128_init(aes128_ctx *c, const uint8_t key[16]);
void aes128_encrypt_block(const aes128_ctx *c, const uint8_t in[16],
                          uint8_t out[16]);

/* iv 为 12 字节；aad 可为 0；输出 tag 16 字节。返回 0 成功。 */
int aes128_gcm_encrypt(const uint8_t key[16], const uint8_t iv[12],
                       const uint8_t *aad, uint32_t aadlen,
                       const uint8_t *in, uint32_t len,
                       uint8_t *out, uint8_t tag[16]);

/* 校验 tag；tag 不匹配返回 -1，且不保证 out 内容。 */
int aes128_gcm_decrypt(const uint8_t key[16], const uint8_t iv[12],
                       const uint8_t *aad, uint32_t aadlen,
                       const uint8_t *in, uint32_t len,
                       uint8_t *out, const uint8_t tag[16]);

#endif

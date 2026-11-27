/* string.c - freestanding 内核的 memcpy/memset。
 * GCC 在结构体整体赋值或大块清零时会自己生成对 memcpy/memset 的调用；
 * 内核用 -nostdlib 链接，没有 libc 提供它们，所以在这里补最小实现。
 * 只处理内核自己的对齐场景，不追求 libc 的优化版本。 */

#include <stddef.h>
#include <stdint.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n-- != 0u) {
        *d++ = *s++;
    }
    return dst;
}

void *memset(void *dst, int value, size_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n-- != 0u) {
        *d++ = (uint8_t)value;
    }
    return dst;
}

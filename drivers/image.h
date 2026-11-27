/* image.h - M52.3：浏览器用极简图片缩略图解码（JPEG 基线 / PNG / BMP） */

#ifndef ZH_OS_IMAGE_H
#define ZH_OS_IMAGE_H

#include <stdint.h>

#define IMG_THUMB_MAX_W 240
#define IMG_THUMB_MAX_H 160

/* 把 data 里的图片解码成不超过 240x160 的 RGB888 缩略图。
 * out 必须至少有 IMG_THUMB_MAX_W * IMG_THUMB_MAX_H 个 uint32_t，
 * 每像素 0x00RRGGBB，行跨距固定 IMG_THUMB_MAX_W。
 * 成功返回 0，*out_w/*out_h 为实际缩略图尺寸；不支持的格式返回 -1。 */
int img_make_thumb(const uint8_t *data, uint32_t len,
                   uint32_t *out, int *out_w, int *out_h);

#endif /* ZH_OS_IMAGE_H */

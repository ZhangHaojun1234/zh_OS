/* fb.h - 线性帧缓冲（LFB）文字控制台的接口。
 * 0xB8000 的文本模式分辨率是写死的，QEMU 下永远 80x25 / 720x400，想改分辨率没意义。
 * 正经做法是让 GRUB 切图形模式（VBE/GOP），内核拿 Multiboot2 的 framebuffer 标签，
 * 自己用点阵字体往上画 ， Linux 的 fbcon 就是这么干的。
 * 几何全从硬件给的值算：列 = 宽/8，行 = 高/16。800x600 -> 100x37。 */

#ifndef ZH_OS_FB_H
#define ZH_OS_FB_H

#include <stdint.h>
#include "vga.h"

#define FB_NONE      0
#define FB_RGB       1        /* framebuffer_type == 1：直色 */

/* 从 Multiboot2 信息结构里找 framebuffer 标签并初始化。
 * 返回 1 = 图形模式可用（此后字符走 fb_*），0 = 没有，保持文本模式。 */
int fb_init(uint32_t mb2_info);

int fb_active(void);

uint32_t fb_width(void);
uint32_t fb_height(void);
uint32_t fb_bpp(void);
uint32_t fb_pitch(void);
uint32_t fb_cols(void);
uint32_t fb_rows(void);

/* 字符控制台的三个原语（vga.c 在 fb 可用时转发到这里） */
void fb_move_cursor(int32_t dx);
/* [ADD] M36 */
void fb_cursor_hide(void);   /* [ADD] M36 */
void fb_cursor_show(void);   /* [ADD] M36 */

/* [ADD] M52：桌面合成器的后台缓冲（32bpp、<=1920x1080）。
 * fb_back_begin() 成功后所有 fb_* 绘制都落到内存，fb_back_present_all() 再一次性上屏。 */
int  fb_back_begin(void);
void fb_back_end(void);
void fb_back_present_all(void);

/* [ADD] M52：读当前画面像素（桌面自绘箭头指针时保存背景用）。 */
uint32_t fb_get_pixel(uint32_t x, uint32_t y);

/* [ADD] M37：图形原语（像素坐标，颜色是 0xRRGGBB） */
void fb_draw_pixel(uint32_t x, uint32_t y, uint32_t rgb);
void fb_fill_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t rgb);
void fb_draw_line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t rgb);
void fb_draw_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t rgb);
void fb_draw_circle(int32_t cx, int32_t cy, int32_t r, uint32_t rgb);

/* [ADD] M37：软件鼠标指针（保存背景再覆盖，移动时先还原） */
void fb_pointer_move_to(int32_t x, int32_t y);
/* [ADD] M51：GUI 模式下指针擦除只还原背景像素，不能再用文本控制台缓冲重画字符格，
 * 否则会在桌面上留下 8x16 的黑色方块。 */
void fb_pointer_set_gui(int on);
void fb_pointer_set_enabled(int on);
int  fb_pointer_enabled(void);
int  fb_pointer_pos(int32_t *x, int32_t *y);

void fb_clear(enum vga_color fg, enum vga_color bg);
void fb_putchar(char c, enum vga_color fg, enum vga_color bg);
void fb_scroll(void);
void fb_redraw(void);   /* [ADD] M26：按字符缓冲整屏重画（换模式后把内容接回来） */

/* 运行时改分辨率：走 Bochs VBE dispi 接口（QEMU / Bochs 的网卡在，
 * 真机上没有这个接口就返回 0）。成功后按新几何重算行列并清屏。 */
int fb_set_mode(uint32_t w, uint32_t h, uint32_t bpp);

/* [ADD] M34：字体缩放（1..4）。不动硬件模式，把 8x16 字模按 NxN 像素画大，
 * 真机那种 2880x1800 原生面板上 res 用不了，靠这个把字放大。 */
int fb_set_scale(uint32_t s);
uint32_t fb_scale(void);

/* [ADD] M34：帧缓冲被 MTRR 覆盖成 WC 的字节数（0 = 还是 UC，会非常慢） */
uint64_t fb_wc_bytes(void);

/* [ADD] M34：`bench` ， 量一段显存写入的 cycles/byte，判断 WC 有没有生效 */
int cmd_bench(int argc, char **argv);

/* [ADD] M34：`memtype` ， 打印 MTRRdefType 与全部 variable MTRR */
int cmd_memtype(int argc, char **argv);

/* Shell 命令 videomode（M25） */
int cmd_videomode(int argc, char **argv);
int cmd_res(int argc, char **argv);
int cmd_fontscale(int argc, char **argv);

/* [ADD] M34：`wc on|off` ， 手动开关帧缓冲的 write-combining（默认关，安全第一） */
int cmd_wc(int argc, char **argv);

/* [ADD] M35：控制台历史（像鼠标滚轮一样往回翻）
 * PgUp/PgDn 或 Shift+↑/↓ 调用，delta 为"往回翻的行数"，负数表示往前。 */
int32_t fb_view_scroll(int32_t rows);
void    fb_view_live(void);
uint32_t fb_view_offset(void);
uint32_t fb_history_lines(void);

#endif /* ZH_OS_FB_H */

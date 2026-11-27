/* mouse.h - PS/2 鼠标驱动（8042 AUX 口 + IRQ12） */

#ifndef ZH_OS_DRIVERS_MOUSE_H
#define ZH_OS_DRIVERS_MOUSE_H

#include <stdint.h>

/*
 * PS/2 鼠标：走 8042 的 AUX 口（端口 0x64 命令 / 0x60 数据），中断 IRQ12，
 * 数据是 3 字节一包：
 *   byte0: bit0 左键, bit1 右键, bit2 中键, bit3 恒 1（同步用）,
 *          bit4 X 符号, bit5 Y 符号, bit6/7 溢出
 *   byte1: X 位移（-128..127）
 *   byte2: Y 位移（PS/2 正方向朝上，所以屏幕坐标要取反）
 * 驱动只做三件事：初始化、在中断里拼包、把位置交给 fb 的软件指针。
 */

/* 初始化；返回 1 = 检测到鼠标并已开启数据上报，0 = 没找到 */
int mouse_init(void);

/* IRQ12 的中断处理（由 kernel/isr.c 调用，内部只读端口 + 改几个变量） */
void mouse_handle_irq(void);

int      mouse_present(void);
uint32_t mouse_packets(void);
uint32_t mouse_bytes(void);
uint32_t mouse_desync(void);          /* [ADD] M43：包头错位次数（快速移动乱跳时看这个） */
uint8_t  mouse_device_id(void);       /* [ADD] M43：0x00 普通三字节 / 0x03 滚轮四字节 */
/* [ADD] M46：滚轮。take 取走并清零（正 = 上滚一格），events 是收到的滚轮字节总数。 */
int32_t  mouse_wheel_take(void);
uint32_t mouse_wheel_events(void);
void     mouse_state(int32_t *x, int32_t *y, uint8_t *buttons);
void     mouse_set_enabled(int on);
int      mouse_enabled(void);

#endif /* ZH_OS_DRIVERS_MOUSE_H */

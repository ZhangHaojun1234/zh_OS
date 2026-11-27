/* keyboard.h - 键盘驱动的接口声明 */

#ifndef ZH_OS_KEYBOARD_H
#define ZH_OS_KEYBOARD_H

#include <stdint.h>

/* 初始化键盘：清空缓冲区、打开 IRQ1。调用前需已 pic_init 并加载 IDT。 */
void keyboard_init(void);

/* 由中断分发器在 IRQ1 时调用：只读取扫描码并入队，不做阻塞操作。 */
void keyboard_handle_irq(void);

/* 阻塞读取一个字符（缓冲区空时 hlt 等待中断）。 */
char keyboard_getchar(void);

/* 非阻塞探测：缓冲区有字符返回 1。 */
int keyboard_haschar(void);

/* [ADD] M33：USB HID 键盘用。xhci 驱动解析出字符后从这里入队，
 * 走的还是同一个环形缓冲，上层 ring3 shell 完全察觉不到换了一个键盘。 */
void keyboard_feed_char(char ch);
void keyboard_feed_special(uint8_t scancode);
void keyboard_feed_ctrl_c(void);
void keyboard_feed_ctrl_z(void);

/* [ADD] M17：刚刚有没有按 Ctrl-C（读后清零）。非阻塞，给 isr 的 IRQ1 用。 */
int keyboard_take_ctrl_c(void);

/* [ADD] M18：刚刚有没有按 Ctrl-Z（读后清零）。IRQ1 把它变成 SIGTSTP。 */
int keyboard_take_ctrl_z(void);

/* [ADD] 扩展键（方向键）特殊事件：扫描码集 1 中 0xE0 前缀后的按下码 */
enum keyboard_special_key {
    KEY_NONE  = 0,
    KEY_ESC   = 0x01,   /* [ADD] M51：桌面用 Esc 退出 / 关总览 */
    KEY_UP    = 0x48,
    KEY_DOWN  = 0x50,
    KEY_LEFT  = 0x4B,
    KEY_RIGHT = 0x4D,
    KEY_PGUP  = 0x49,   /* [ADD] M35：控制台往回翻历史 */
    KEY_PGDN  = 0x51,   /* [ADD] M35：往前翻回最新 */
    KEY_HOME  = 0x47,
    KEY_END   = 0x4F,
    KEY_DEL   = 0x53,   /* [ADD] M36：行内删除 */
    /* [ADD] M36：Ctrl 组合键不是扫描码，用不会撞车的私有值 */
    KEY_CTRL_A = 0xA1,
    KEY_CTRL_E = 0xA2
};

/* [ADD] 独立特殊键环形缓冲（容量 8）的探测与读取；无事件返回 KEY_NONE */
int keyboard_has_special(void); // [ADD]
uint8_t keyboard_get_special(void); // [ADD]

/* [ADD] M35：修饰键状态查询（Ctrl/Shift + 方向键也用来翻页，PgUp 在某些笔记本上要按 Fn） */
int keyboard_ctrl_down(void);
int keyboard_shift_down(void);
uint32_t keyboard_aux_skipped(void);   /* [ADD] M37 */

/* [ADD] 按键统计（keys 命令用）：PS/2 扫描码总数 / 最后一个扫描码 /
 * 特殊键事件数 / Del 次数 / 普通字符数。 */
uint32_t keyboard_stat_ps2_codes(void);
uint8_t  keyboard_stat_last_code(void);
uint32_t keyboard_stat_special(void);
uint32_t keyboard_stat_del(void);
uint32_t keyboard_stat_chars(void);

#endif /* ZH_OS_KEYBOARD_H */

/* console.c - 行编辑器：read_line / read_password，共用一块静态缓冲 */

#include "console.h"

#include <stdint.h>

#include "fb.h"        /* [ADD] M42：fb_cursor_show()，图形模式下光标是下划线 */
#include "keyboard.h"
#include "mouse.h"     /* [ADD] M46：滚轮翻页 */
#include "vga.h"

/*
 * 行编辑器。
 *
 * 实现要点：
 *   - 输入来自 drivers/keyboard.c 的环形缓冲区，本文件是"消费侧"，可以安全阻塞
 *     （没有事件时 sti; hlt 等中断，不忙等）。
 *   - 只接受可打印 ASCII（0x20..0x7E）与退格 / 回车，其余控制字符忽略，避免把
 *     \t、\x1b 之类直接塞进缓冲区造成屏幕上出现异常字符。
 *   - [ADD] M42：登录提示符也支持行内编辑了 —— ←/→ 移动、Del 删一个字符、
 *     Home/End 跳行首行尾、退格删光标前一个字符。之前只有 shell 的
 *     read_line_with_history() 支持这些，到了 login: 提示符按 ← 和 Del 一点反应
 *     都没有，看起来就像"删除键坏了"。
 *   - 插入/删除都靠"从光标处把剩余字符重画一遍 + 退格把光标退回来"实现，
 *     不改控制台底层；文本模式和帧缓冲模式走同一套代码。
 */

#define LINE_BUFFER_SIZE 128

static char line_buffer[LINE_BUFFER_SIZE];
static uint32_t g_len;   /* 当前行长度 */
static uint32_t g_pos;   /* 光标（插入点）位置 */
static int g_mask;       /* 1 = 密码模式，回显 '*' */

/* 这个位置在屏幕上该显示什么：密码模式统一是 '*' */
static char echo_char(uint32_t i)
{
    return g_mask ? '*' : line_buffer[i];
}

/* 从 from 开始把剩余字符重画出来，最后把光标退回 at */
static void redraw_tail(uint32_t from, uint32_t at)
{
    uint32_t i;

    for (i = from; i < g_len; ++i) {
        vga_putchar(echo_char(i), VGA_LIGHT_GREY, VGA_BLACK);
    }
    if (g_len > at) {
        vga_move_cursor(-(int)(g_len - at));
    }
    fb_cursor_show();
}

/* 删掉一个字符后重画：多打一个空格把残留在屏幕上的最后一个字擦掉 */
static void redraw_tail_erase(uint32_t from, uint32_t at)
{
    uint32_t i;

    for (i = from; i < g_len; ++i) {
        vga_putchar(echo_char(i), VGA_LIGHT_GREY, VGA_BLACK);
    }
    vga_putchar(' ', VGA_LIGHT_GREY, VGA_BLACK);
    vga_move_cursor(-(int)(g_len - at + 1u));
    fb_cursor_show();
}

static void insert_char(char ch)
{
    uint32_t i;

    if (g_len + 1u >= LINE_BUFFER_SIZE) {
        return;                            /* 满了就忽略，不写穿缓冲 */
    }
    for (i = g_len; i > g_pos; --i) {
        line_buffer[i] = line_buffer[i - 1u];
    }
    line_buffer[g_pos] = ch;
    ++g_len;
    ++g_pos;
    redraw_tail(g_pos - 1u, g_pos);
}

static void backspace_at_cursor(void);   /* [ADD] M44：Del 在行尾时借用它 */

static void delete_at_cursor(void)
{
    uint32_t i;

    if (g_pos >= g_len) {
        /* [ADD] M44：行尾按 Del 时右边没字符，以前什么都不做；现在删左边一个字符，
         * 让 Del 和退格一样，什么时候按都能删掉一个字。 */
        if (g_pos > 0u) {
            backspace_at_cursor();
        }
        return;
    }
    for (i = g_pos; i + 1u < g_len; ++i) {
        line_buffer[i] = line_buffer[i + 1u];
    }
    --g_len;
    redraw_tail_erase(g_pos, g_pos);
}

static void backspace_at_cursor(void)
{
    uint32_t i;

    if (g_pos == 0u) {
        return;
    }
    for (i = g_pos - 1u; i + 1u < g_len; ++i) {
        line_buffer[i] = line_buffer[i + 1u];
    }
    --g_len;
    --g_pos;
    /* 先让屏幕光标退回被删掉的那一格，再把剩下的字符重画一遍；少了这一步，
     * 那个空格会打在行尾外面，被删的字还留在屏幕上（看起来像"退格没反应"）。 */
    vga_move_cursor(-1);
    redraw_tail_erase(g_pos, g_pos);
}

/* read_line / read_password 的公共实现，mask=1 时回显 '*' */
static char *read_common(const char *prompt, int mask)
{
    g_len = 0u;
    g_pos = 0u;
    g_mask = mask;
    line_buffer[0] = '\0';

    if (prompt != 0) {
        vga_print(prompt, VGA_LIGHT_GREEN, VGA_BLACK);
    }

    for (;;) {
        /* [ADD] M46：滚轮上下翻控制台，和 PgUp/PgDn 用的是同一套视图偏移 */
        if (fb_active()) {
            int32_t wheel = mouse_wheel_take();
            if (wheel != 0) {
                (void)fb_view_scroll(wheel * 3);   /* 一格滚 3 行 */
                fb_cursor_show();
            }
        }
        /* 1) 特殊键：光标移动与删除 */
        if (keyboard_has_special()) {
            const uint8_t key = keyboard_get_special();

            if (key == KEY_LEFT) {
                if (g_pos > 0u) {
                    --g_pos;
                    vga_move_cursor(-1);
                    fb_cursor_show();
                }
                continue;
            }
            if (key == KEY_RIGHT) {
                if (g_pos < g_len) {
                    vga_putchar(echo_char(g_pos), VGA_LIGHT_GREY, VGA_BLACK);
                    ++g_pos;
                    fb_cursor_show();
                }
                continue;
            }
            if (key == KEY_DEL) {
                delete_at_cursor();
                continue;
            }
            if (key == KEY_HOME) {
                if (g_pos > 0u) {
                    vga_move_cursor(-(int)g_pos);
                    g_pos = 0u;
                    fb_cursor_show();
                }
                continue;
            }
            if (key == KEY_END) {
                while (g_pos < g_len) {
                    vga_putchar(echo_char(g_pos), VGA_LIGHT_GREY, VGA_BLACK);
                    ++g_pos;
                }
                fb_cursor_show();
                continue;
            }
            continue;
        }

        /* 2) 普通字符 */
        if (keyboard_haschar()) {
            const char ch = keyboard_getchar();

            if (ch == '\n') {
                while (g_pos < g_len) {
                    vga_putchar(echo_char(g_pos), VGA_LIGHT_GREY, VGA_BLACK);
                    ++g_pos;
                }
                vga_putchar('\n', VGA_LIGHT_GREY, VGA_BLACK);
                break;
            }

            if (ch == '\b') {
                backspace_at_cursor();
                continue;
            }

            if (ch < 0x20 || ch > 0x7E) {
                continue;
            }

            insert_char(ch);
            continue;
        }

        /* 3) 两类事件都没有：开中断并 hlt，等下一次 IRQ 唤醒，不忙等 */
        __asm__ volatile("sti; hlt");
    }

    line_buffer[g_len] = '\0';
    return line_buffer;
}

char *read_line(const char *prompt)
{
    return read_common(prompt, 0);
}

char *read_password(const char *prompt)
{
    return read_common(prompt, 1);
}

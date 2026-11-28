/* console_hist.c - 带历史、Tab 补全和行内编辑的行编辑器 */

#include "console_hist.h"

#include <stdint.h>

#include "history.h"
#include "keyboard.h"
#include "mouse.h"   /* [ADD] M46：滚轮翻页 */
#include "vga.h"
#include "fb.h"   /* [ADD] M35：翻历史 */

/*
 * M35/M36：原先的行编辑器只能"末尾追加、退格删末尾、上下来调历史"。现在补三样，
 * 全部只动本文件，不碰 shell/命令实现：
 *
 * 1) 行内光标：←/→、Ctrl-A/Ctrl-E、Del 移动和删除插入点处字符。插入/删除都靠
 *    "从光标处重画剩余字符 + 退格把光标退回来"实现，不改控制台底层。
 * 2) Tab 补全：补全逻辑由 shell 注册的回调提供（它知道命令表），本文件只负责回显。
 * 3) 翻控制台历史（M35）：PgUp/PgDn、Shift/Ctrl+↑/↓、Home/End，只在"这一行还没打字"时生效。
 *
 * 缓冲区仍是 128 字节静态行缓冲，只收可打印 ASCII，等待时 sti; hlt，不忙等。
 */

#define LINE_BUFFER_SIZE HIST_LINE_MAX

static char hist_line_buffer[LINE_BUFFER_SIZE];
static uint32_t g_len;                     /* 当前行长度 */
static uint32_t g_pos;                     /* 光标（插入点）位置 */
static console_completer_t g_completer;    /* 由 shell 注册 */

void console_hist_set_completer(console_completer_t fn)
{
    g_completer = fn;
}

/* 从 from 开始把剩余字符重画出来，最后把光标退回 at */
static void redraw_tail(uint32_t from, uint32_t at)
{
    uint32_t i;

    for (i = from; i < g_len; ++i) {
        vga_putchar(hist_line_buffer[i], VGA_LIGHT_GREY, VGA_BLACK);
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
        vga_putchar(hist_line_buffer[i], VGA_LIGHT_GREY, VGA_BLACK);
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
        hist_line_buffer[i] = hist_line_buffer[i - 1u];
    }
    hist_line_buffer[g_pos] = ch;
    ++g_len;
    ++g_pos;
    redraw_tail(g_pos - 1u, g_pos);
}

static void backspace_at_cursor(void);   /* [ADD] M44：Del 在行尾时借用它 */

static void delete_at_cursor(void)
{
    uint32_t i;

    if (g_pos >= g_len) {
        /* [ADD] M44：在行尾按 Del，右边本来就没有字符，以前直接 return，
         * 手感就是"登录能用、敲命令时按 Del 没反应"。现在退一步删光标左边那个字符，
         * 和退格一致，保证 Del 在任何位置都能删掉一个字。 */
        if (g_pos > 0u) {
            backspace_at_cursor();
        }
        return;
    }
    for (i = g_pos; i + 1u < g_len; ++i) {
        hist_line_buffer[i] = hist_line_buffer[i + 1u];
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
        hist_line_buffer[i] = hist_line_buffer[i + 1u];
    }
    --g_len;
    --g_pos;
    /* [FIX] M44：和 kernel/console.c 一样，先让屏幕光标退回被删掉的那一格再重画。
     * 少了这一步，那个空格会打在行尾外面（光标本来就在 g_pos+1），被删的字留在屏幕上，
     * 看起来就是"命令里已经删了，显示还在"。 */
    vga_move_cursor(-1);
    redraw_tail_erase(g_pos, g_pos);
}

static void load_and_echo(const char *src)
{
    uint32_t n = 0;

    if (src != 0) {
        while (src[n] != '\0' && n + 1u < LINE_BUFFER_SIZE) {
            hist_line_buffer[n] = src[n];
            ++n;
        }
    }
    hist_line_buffer[n] = '\0';
    g_len = n;
    g_pos = n;
    for (uint32_t i = 0; i < n; ++i) {
        vga_putchar(hist_line_buffer[i], VGA_LIGHT_GREY, VGA_BLACK);
    }
}

char *read_line_with_history(const char *prompt)
{
    /* [N6] 取证用：每次进读行打一个 [rlN]，一眼就能看出 shell 是不是真的
     * 拿回控制权、第几次在等输入。 */
    {
        static uint32_t rl_n;
        char tag[8];
        uint32_t v;
        int k;
        ++rl_n;
        tag[0] = '[';
        tag[1] = 'r';
        tag[2] = 'l';
        v = rl_n;
        k = 5;
        tag[4] = (char)('0' + (v % 10u));
        tag[3] = (char)('0' + ((v / 10u) % 10u));
        tag[k] = ']';
        tag[6] = '\0';
        vga_print(tag, VGA_YELLOW, VGA_BLACK);
        vga_print(" ", VGA_YELLOW, VGA_BLACK);
    }

    g_len = 0u;
    g_pos = 0u;
    hist_line_buffer[0] = '\0';

    if (prompt != 0) {
        vga_print(prompt, VGA_LIGHT_GREEN, VGA_BLACK);
    }

    /* 每次开始新输入前把历史浏览游标移回最新之后 */
    history_reset_cursor();

    for (;;) {
        /* [ADD] M46：滚轮上下翻控制台（正 = 上滚），和 PgUp/PgDn 同一套视图偏移 */
        if (fb_active()) {
            int32_t wheel = mouse_wheel_take();
            if (wheel != 0) {
                (void)fb_view_scroll(wheel * 3);   /* 一格滚 3 行 */
                fb_cursor_show();
            }
        }

        /* 1) 特殊键 */
        if (keyboard_has_special()) {
            const uint8_t key = keyboard_get_special();

            /* 1a) 翻控制台历史：只在"这一行还没打字"时生效 */
            if (g_len == 0u &&
                (key == KEY_PGUP || key == KEY_PGDN ||
                 ((key == KEY_UP || key == KEY_DOWN) &&
                  (keyboard_shift_down() || keyboard_ctrl_down())))) {
                int32_t step = (int32_t)fb_rows() - 1;
                if (key == KEY_PGDN || key == KEY_DOWN) {
                    step = -step;
                }
                (void)fb_view_scroll(step);
                continue;
            }

            /* 1b) 光标移动与删除 */
            if (key == KEY_LEFT) {
                if (g_pos > 0u) {
                    --g_pos;
                    vga_move_cursor(-1);           /* 只挪光标，不擦字 */
                    fb_cursor_show();
                }
                continue;
            }
            if (key == KEY_RIGHT) {
                if (g_pos < g_len) {
                    vga_putchar(hist_line_buffer[g_pos], VGA_LIGHT_GREY, VGA_BLACK);
                    ++g_pos;
                }
                continue;
            }
            if (key == KEY_DEL) {
                delete_at_cursor();
                continue;
            }
            if (key == KEY_CTRL_A) {
                vga_move_cursor(-(int)g_pos);
                g_pos = 0u;
                fb_cursor_show();
                continue;
            }
            if (key == KEY_CTRL_E) {
                while (g_pos < g_len) {
                    vga_putchar(hist_line_buffer[g_pos], VGA_LIGHT_GREY, VGA_BLACK);
                    ++g_pos;
                }
                continue;
            }

            /* 1c) 上下键调历史命令（Ctrl/Shift+↑↓ 已在 1a 拦掉） */
            if (key == KEY_UP || key == KEY_DOWN) {
                const char *entry = (key == KEY_UP)
                                        ? history_prev() : history_next();
                for (uint32_t i = 0; i < g_pos; ++i) {
                    vga_putchar('\b', VGA_LIGHT_GREY, VGA_BLACK);   /* 这里要擦掉旧行 */
                }
                load_and_echo(entry);
            }
            continue;
        }

        /* 2) 普通字符 */
        if (keyboard_haschar()) {
            const char ch = keyboard_getchar();

            if (ch == '\n') {
                while (g_pos < g_len) {
                    vga_putchar(hist_line_buffer[g_pos], VGA_LIGHT_GREY, VGA_BLACK);
                    ++g_pos;
                }
                vga_putchar('\n', VGA_LIGHT_GREY, VGA_BLACK);
                break;
            }

            if (ch == '\b') {
                backspace_at_cursor();
                continue;
            }

            if (ch == '\t') {
                /* [ADD] M36：Tab 补全（只在光标行尾时） */
                if (g_completer != 0 && g_pos == g_len) {
                    char out[LINE_BUFFER_SIZE];
                    int ambiguous = 0;

                    if (g_completer(hist_line_buffer, g_len, out,
                                    (uint32_t)LINE_BUFFER_SIZE, &ambiguous)) {
                        uint32_t n = 0u;
                        while (out[n] != '\0' && n + 1u < LINE_BUFFER_SIZE) {
                            if (n >= g_len) {
                                insert_char(out[n]);
                            }
                            ++n;
                        }
                    } else if (ambiguous) {
                        if (prompt != 0) {
                            vga_print(prompt, VGA_LIGHT_GREEN, VGA_BLACK);
                        }
                        redraw_tail(0u, g_pos);
                    }
                }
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

    hist_line_buffer[g_len] = '\0';
    history_add(hist_line_buffer);
    history_reset_cursor();
    return hist_line_buffer;
}

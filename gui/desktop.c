/* desktop.c - M52：zh_OS 桌面 2.0
 *
 * 与 M51 的差别：
 *   - 后台缓冲 + 一次性上屏，拖动/总览不再直接改显存；
 *   - 经典箭头 28x40 alpha 指针（Adwaita 轮廓 + 金边，替换 M52 自绘 12x19 箭头）；
 *   - 窗口缩放 / 最大化 / 最小化 / Tab 切换 / 两个工作区；
 *   - Terminal 接完整 shell_command_table[]（help/ls/cd/cat/res/su 等），
 *     su 在窗口内读密码并切换会话；
 *   - Files 读真实 ramfs 目录，可进入子目录、返回上级；
 *   - 顶栏日历、快捷设置、通知中心；
 *   - Settings/About 显示真实分辨率、时间、版本。
 *
 * 不做假声明：Wi-Fi/音量/夜间模式只是本地开关状态，没有对应驱动；
 * 中文点阵、输入法、音频、VM 管理器不在这一版。
 */

#include "desktop.h"

#include <stdint.h>

#include "fb.h"
#include "font8x16.h"
#include "keyboard.h"
#include "mouse.h"
#include "pit.h"
#include "version.h"
#include "../fs/ramfs.h"
#include "../shell/shell.h"
#include "../drivers/vga.h"
#include "../drivers/http.h"
#include "../drivers/image.h"
#include "../drivers/rfb.h"
#include "../drivers/e1000.h"
#include "../users/users.h"
#include "../users/users_persist.h"
#include "cursor_classic.h"

#define TOPBAR_H 30
#define DOCK_H   64
#define TITLE_H  34
#define EDGE_BAR_H 26
#define APP_COUNT 6
#define WS_COUNT  2
#define TERM_ROWS 18
#define TERM_LINE 52
#define TERM_INPUT_MAX 96
#define FILE_ROWS 10
#define BROW_LINES 180
#define BROW_LINE_MAX 72
#define BROW_URL_MAX 160
#define BROW_HIST 10
#define BROW_PAGE_MAX 262144
#define BROW_IMG_MAX 4
#define BROW_IMG_FETCH_MAX 1048576u

enum app_id { APP_TERMINAL = 0, APP_FILES, APP_SETTINGS, APP_ABOUT, APP_BROWSER, APP_EDGE };
enum drag_mode { DRAG_NONE = 0, DRAG_MOVE, DRAG_RESIZE };
enum popover { POP_NONE = 0, POP_CALENDAR, POP_QUICK, POP_NOTIF };

static void raise_app(int app);
static void close_app(int app);
static void brow_init(void);
static void brow_go(const char *url);


struct window {
    int open;
    int minimized;
    int maximized;
    int x, y, w, h;
    int rx, ry, rw, rh;
    int z;
    int ws;
    const char *title;
};

struct file_entry {
    char name[40];
    int is_dir;
    uint64_t size;
};

struct brow_line {
    char text[BROW_LINE_MAX];
    char href[BROW_URL_MAX];
    char src[BROW_URL_MAX];
    int heading;
    int img;                 /* >=0：g_brow_images 下标；-1：纯文本 */
};

struct brow_image {
    int w, h;
    int ready;
    uint32_t pix[240 * 160];
};

static struct window g_win[APP_COUNT];
static int g_z;
static int g_focus = -1;
static int g_overview;
static int g_ws;
static int g_dirty;
static int g_drag_mode;
static int g_drag_app;
static int g_drag_dx, g_drag_dy;
static int g_resize_edges;
static int g_pop;

static int g_wifi = 1, g_sound = 1, g_night;
static int g_notif_count = 2;
static const char *g_notifs[2] = {
    "zh_OS Desktop 2.0 started",
    "M52: compositor, windows and apps"
};

static uint32_t g_last_click_tick;
static int g_last_click_app = -1;

static int g_dock_x, g_dock_y, g_dock_w, g_dock_icon, g_dock_gap;
static int g_tile_x, g_tile_y, g_tile_w, g_tile_h, g_tile_gap;
static int g_clock_x0, g_clock_x1, g_bell_x0, g_bell_x1, g_quick_x0;

static char g_term_lines[TERM_ROWS][TERM_LINE];
static int g_term_count;
static char g_term_input[TERM_INPUT_MAX + 1];
static int g_term_inlen;
static int g_term_sink_on;
static char g_term_capture[TERM_LINE];
static int g_term_capture_len;
static int g_term_su_active;
static char g_term_su_target[ZH_USER_NAME_MAX];
static int g_term_pw_active;
static int g_term_pw_step;
static char g_term_pw_target[ZH_USER_NAME_MAX];
static char g_term_pw_first[TERM_INPUT_MAX + 1];

static char g_files_path[96] = "/";
static struct file_entry g_files[FILE_ROWS];
static int g_files_count;
static int g_files_top;
static int g_files_visible_rows = FILE_ROWS;
static char g_files_status[56];
static int g_files_row_y0;
static int g_files_row_ys[FILE_ROWS];

/* Browser：URL 栏、历史、解析后的文本行和滚动位置 */
static int g_brow_ready;
static struct brow_line g_brow_lines[BROW_LINES];
static int g_brow_line_count;
static int g_brow_top;
static int g_brow_visible_rows = 12;
static int g_brow_row_ys[BROW_LINES];
static int g_brow_row_hs[BROW_LINES];
static char g_brow_url[BROW_URL_MAX];
static char g_brow_edit[BROW_URL_MAX];
static int g_brow_edit_len;
static int g_brow_edit_active;
static char g_brow_status[64];
static uint8_t g_brow_page[BROW_PAGE_MAX];
static struct brow_image g_brow_images[BROW_IMG_MAX];
static int g_brow_img_next;
static uint8_t g_brow_img_buf[BROW_IMG_FETCH_MAX];
static char g_brow_hero[BROW_URL_MAX];
static char g_brow_hist[BROW_HIST][BROW_URL_MAX];
static int g_brow_hist_len;
static int g_brow_hist_pos;

/* Remote Edge：RFB 帧缓冲 + 当前显示视口（用于把鼠标坐标映射回 640x480 远端） */
static int g_edge_vx, g_edge_vy, g_edge_vw, g_edge_vh;
static int g_edge_motion_x = -1, g_edge_motion_y = -1;
static uint64_t g_edge_last_refresh;
static int g_edge_url_mode;

/* 指针：经典箭头 28x40，Adwaita 轮廓 + 金边，热点在左上尖端 */
static uint32_t g_cur_bg[CUR_W * CUR_H];
static int g_cur_x = -1, g_cur_y = -1, g_cur_on;

#define C_TOPBAR     0x101118u
#define C_TOPBAR_TXT 0xE6E9EFu
#define C_TOPBAR_DIM 0x9AA3B2u
#define C_WALL_TOP   0x14263Cu
#define C_WALL_BOT   0x3B2148u
#define C_DOCK       0x1D1F27u
#define C_DOCK_EDGE  0x353845u
#define C_TITLE      0x2A2C35u
#define C_TITLE_OFF  0x23252D
#define C_TITLE_TXT  0xEDEFF5u
#define C_WIN_BG     0x1B1D23u
#define C_TEXT       0xE3E7EEu
#define C_TEXT_DIM   0x9AA4B5u
#define C_ACCENT     0x6EA8FEu
#define C_GREEN      0x7BD88Fu
#define C_ORANGE     0xE8A04Cu
#define C_RED        0xE05A5Au
#define C_TILE       0x2A2C35u

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int in_rect(int px, int py, int x, int y, int w, int h)
{
    return px >= x && py >= y && px < x + w && py < y + h;
}

/* ---------------------------------------------------------------- *
 * 字符串
 * ---------------------------------------------------------------- */

static int slen(const char *s)
{
    int n = 0;
    while (s != 0 && s[n] != '\0') {
        ++n;
    }
    return n;
}

static void scopy(char *dst, const char *src, int max)
{
    int i = 0;
    if (max <= 0) {
        return;
    }
    while (src[i] != '\0' && i < max - 1) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

static void sappend(char *dst, const char *src, int max)
{
    int n = slen(dst);
    int i = 0;
    while (src[i] != '\0' && n < max - 1) {
        dst[n++] = src[i++];
    }
    dst[n] = '\0';
}

static void u32_to_str(char *out, uint32_t value)
{
    char tmp[11];
    uint32_t n = 0u;
    if (value == 0u) {
        out[0] = '0';
        out[1] = '\0';
        return;
    }
    while (value > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    }
    uint32_t i = 0u;
    while (n > 0u) {
        out[i++] = tmp[--n];
    }
    out[i] = '\0';
}

static void u64_to_str(char *out, uint64_t value)
{
    char tmp[22];
    uint32_t n = 0u;
    if (value == 0u) {
        out[0] = '0';
        out[1] = '\0';
        return;
    }
    while (value > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    }
    uint32_t i = 0u;
    while (n > 0u) {
        out[i++] = tmp[--n];
    }
    out[i] = '\0';
}

/* ---------------------------------------------------------------- *
 * RTC
 * ---------------------------------------------------------------- */

static inline uint8_t port_inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void port_outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static uint8_t cmos_read(uint8_t reg)
{
    port_outb(0x70u, (uint8_t)(reg | 0x80u));
    return port_inb(0x71u);
}

static uint8_t bcd_decode(uint8_t v, int binary)
{
    if (binary) {
        return v;
    }
    return (uint8_t)(((v >> 4) & 0x0Fu) * 10u + (v & 0x0Fu));
}

static int rtc_read(uint32_t *hour, uint32_t *minute, uint32_t *day,
                    uint32_t *month, uint32_t *year)
{
    uint8_t h, m, d, mo, y, b;
    int tries;
    for (tries = 0; tries < 100000; ++tries) {
        if ((cmos_read(0x0Au) & 0x80u) == 0u) {
            break;
        }
    }
    h = cmos_read(0x04u);
    m = cmos_read(0x02u);
    d = cmos_read(0x07u);
    mo = cmos_read(0x08u);
    y = cmos_read(0x09u);
    b = cmos_read(0x0Bu);
    if (b == 0xFFu) {
        return 0;
    }
    const int binary = (b & 0x04u) != 0u;
    const int mode24 = (b & 0x02u) != 0u;
    const int pm = (h & 0x80u) != 0u;
    h = bcd_decode(h, binary);
    m = bcd_decode(m, binary);
    d = bcd_decode(d, binary);
    mo = bcd_decode(mo, binary);
    y = bcd_decode(y, binary);
    if (!mode24) {
        h = (uint8_t)(h & 0x7Fu);
        if (pm && h < 12u) h = (uint8_t)(h + 12u);
        else if (!pm && h == 12u) h = 0u;
    }
    if (h > 23u || m > 59u || d == 0u || d > 31u || mo == 0u || mo > 12u) {
        return 0;
    }
    *hour = h;
    *minute = m;
    *day = d;
    *month = mo;
    *year = 2000u + y;
    return 1;
}

static void append2(char *buf, int max, uint32_t v)
{
    char num[12];
    if (v < 10u) sappend(buf, "0", max);
    u32_to_str(num, v);
    sappend(buf, num, max);
}

static void clock_text(char *buf, int with_date)
{
    uint32_t h = 0, m = 0, d = 0, mo = 0, y = 0;
    char num[12];
    buf[0] = '\0';
    if (rtc_read(&h, &m, &d, &mo, &y)) {
        if (with_date) {
            u32_to_str(num, y); scopy(buf, num, 20); sappend(buf, "-", 20);
            append2(buf, 20, mo); sappend(buf, "-", 20);
            append2(buf, 20, d); sappend(buf, " ", 20);
        }
        append2(buf, 20, h); sappend(buf, ":", 20);
        append2(buf, 20, m);
    } else {
        const uint64_t sec = pit_get_uptime_seconds();
        u32_to_str(num, (uint32_t)(sec / 3600u)); scopy(buf, "up ", 20); sappend(buf, num, 20);
        sappend(buf, ":", 20);
        u32_to_str(num, (uint32_t)((sec / 60u) % 60u)); sappend(buf, num, 20);
        sappend(buf, ":", 20);
        u32_to_str(num, (uint32_t)(sec % 60u)); sappend(buf, num, 20);
    }
}

/* ---------------------------------------------------------------- *
 * 图形与文字
 * ---------------------------------------------------------------- */

static uint32_t text_width(const char *s, uint32_t scale)
{
    uint32_t n = 0u;
    while (s[n] != '\0') ++n;
    return n * FONT_W * scale;
}

static void draw_text(int x, int y, const char *s, uint32_t rgb, uint32_t scale)
{
    if (scale < 1u) scale = 1u;
    while (*s != '\0') {
        const unsigned char ch = (unsigned char)*s++;
        if (ch >= FONT_FIRST && ch <= FONT_LAST) {
            const uint8_t *glyph = g_font8x16[ch - FONT_FIRST];
            for (uint32_t row = 0u; row < FONT_H; ++row) {
                const uint8_t bits = glyph[row];
                for (uint32_t col = 0u; col < FONT_W; ++col) {
                    if ((bits & (uint8_t)(0x80u >> col)) != 0u) {
                        if (scale == 1u) {
                            fb_draw_pixel((uint32_t)(x + (int)col),
                                          (uint32_t)(y + (int)row), rgb);
                        } else {
                            fb_fill_rect(x + (int)(col * scale),
                                         y + (int)(row * scale),
                                         scale, scale, rgb);
                        }
                    }
                }
            }
        }
        x += (int)(FONT_W * scale);
    }
}

static void draw_text_max(int x, int y, const char *s, uint32_t rgb,
                          uint32_t scale, int maxw)
{
    int n = maxw / (int)(FONT_W * scale);
    if (n < 1) return;
    if (n > TERM_LINE - 1) n = TERM_LINE - 1;
    char buf[TERM_LINE];
    int i = 0;
    while (s[i] != '\0' && i < n) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
    draw_text(x, y, buf, rgb, scale);
}

/* 浏览器正文一行最多 67 字符，不能复用终端 52 列的裁剪。 */
static void draw_text_browser(int x, int y, const char *s, uint32_t rgb,
                              uint32_t scale, int maxw)
{
    int n = maxw / (int)(FONT_W * scale);
    if (n < 1) return;
    if (n > BROW_LINE_MAX - 1) n = BROW_LINE_MAX - 1;
    char buf[BROW_LINE_MAX];
    int i = 0;
    while (s[i] != '\0' && i < n) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
    draw_text(x, y, buf, rgb, scale);
}

static void draw_text_center(int cx, int y, const char *s, uint32_t rgb, uint32_t scale)
{
    draw_text(cx - (int)(text_width(s, scale) / 2u), y, s, rgb, scale);
}

static void fill_round_rect(int x, int y, int w, int h, int r, uint32_t rgb)
{
    if (w <= 0 || h <= 0) return;
    if (r <= 0 || r > w / 2 || r > h / 2) {
        fb_fill_rect(x, y, (uint32_t)w, (uint32_t)h, rgb);
        return;
    }
    for (int row = 0; row < h; ++row) {
        int inset = 0;
        if (row < r || row >= h - r) {
            const int dy = (row < r) ? (r - row - 1) : (row - (h - r));
            for (int dx = 0; dx <= r; ++dx) {
                if ((r - dx) * (r - dx) + dy * dy <= r * r) {
                    inset = dx;
                    break;
                }
            }
        }
        fb_fill_rect(x + inset, y + row, (uint32_t)(w - 2 * inset), 1u, rgb);
    }
}

static void fill_circle(int cx, int cy, int r, uint32_t rgb)
{
    for (int dy = -r; dy <= r; ++dy) {
        int dx = 0;
        while (dx <= r && dx * dx + dy * dy <= r * r) ++dx;
        if (dx > 0) {
            fb_fill_rect(cx - (dx - 1), cy + dy,
                         (uint32_t)(2 * (dx - 1) + 1), 1u, rgb);
        }
    }
}

/* ---------------------------------------------------------------- *
 * 指针
 * ---------------------------------------------------------------- */

static void cursor_hide(void)
{
    if (!g_cur_on) return;
    for (int j = 0; j < CUR_H; ++j) {
        const int sy = g_cur_y + j;
        if (sy < 0 || sy >= (int)fb_height()) continue;
        for (int i = 0; i < CUR_W; ++i) {
            const int sx = g_cur_x + i;
            if (sx < 0 || sx >= (int)fb_width()) continue;
            fb_draw_pixel((uint32_t)sx, (uint32_t)sy,
                          g_cur_bg[j * CUR_W + i]);
        }
    }
    g_cur_on = 0;
}

static void cursor_draw(int x, int y)
{
    const int sw = (int)fb_width();
    const int sh = (int)fb_height();

    cursor_hide();
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= sw) x = sw - 1;
    if (y >= sh) y = sh - 1;
    g_cur_x = x;
    g_cur_y = y;

    for (int j = 0; j < CUR_H; ++j) {
        const int sy = y + j;
        if (sy >= sh) continue;
        for (int i = 0; i < CUR_W; ++i) {
            const int sx = x + i;
            if (sx >= sw) continue;
            const uint32_t bg = fb_get_pixel((uint32_t)sx, (uint32_t)sy);
            g_cur_bg[j * CUR_W + i] = bg;

            const uint32_t p = g_cur_pix[j * CUR_W + i];
            const uint32_t a = p >> 24;
            if (a == 0u) continue;
            if (a == 255u) {
                fb_draw_pixel((uint32_t)sx, (uint32_t)sy, p & 0x00FFFFFFu);
                continue;
            }
            const uint32_t inv = 255u - a;
            const uint32_t r = ((p >> 16) & 0xFFu) * a +
                               ((bg >> 16) & 0xFFu) * inv;
            const uint32_t g = ((p >> 8) & 0xFFu) * a +
                               ((bg >> 8) & 0xFFu) * inv;
            const uint32_t b = (p & 0xFFu) * a +
                               (bg & 0xFFu) * inv;
            fb_draw_pixel((uint32_t)sx, (uint32_t)sy,
                          ((r / 255u) << 16) | ((g / 255u) << 8) | (b / 255u));
        }
    }
    g_cur_on = 1;
}

/* ---------------------------------------------------------------- *
 * 图标 / 壁纸 / 顶栏
 * ---------------------------------------------------------------- */

static void draw_app_icon(int app, int x, int y, int size, int with_bg)
{
    const int cx = x + size / 2;
    const int cy = y + size / 2;
    if (with_bg) fill_round_rect(x, y, size, size, size / 6, 0x30333Fu);

    if (app == APP_TERMINAL) {
        fill_round_rect(x + size / 8, y + size / 8, size - size / 4,
                        size - size / 4, size / 12, 0x17191Fu);
        fb_fill_rect(x + size / 8, y + size / 8,
                     (uint32_t)(size - size / 4), (uint32_t)(size / 10), 0x3A3D49u);
        draw_text(x + size / 4, y + size / 2 - 4, ">_", C_GREEN, 1u);
    } else if (app == APP_FILES) {
        fb_fill_rect(x + size / 5, y + size / 4, (uint32_t)(size / 3),
                     (uint32_t)(size / 8), C_ORANGE);
        fill_round_rect(x + size / 6, y + size / 3, size - size / 3,
                        size / 2, size / 16, C_ORANGE);
    } else if (app == APP_SETTINGS) {
        fill_circle(cx, cy, size / 4, 0x8A93B8);
        for (int a = 0; a < 8; ++a) {
            static const int dx[8] = {0, 1, 1, 1, 0, -1, -1, -1};
            static const int dy[8] = {-1, -1, 0, 1, 1, 1, 0, -1};
            fb_draw_line(cx + dx[a] * (size / 4), cy + dy[a] * (size / 4),
                         cx + dx[a] * (size / 2 - 3), cy + dy[a] * (size / 2 - 3),
                         0x8A93B8u);
        }
        fill_circle(cx, cy, size / 10, 0x30333Fu);
    } else if (app == APP_BROWSER) {
        fill_circle(cx, cy, size / 3, 0x68B7E8u);
        fb_draw_circle(cx, cy, size / 3, 0xD8EEFFu);
        fb_draw_line(cx - size / 3, cy, cx + size / 3, cy, 0xD8EEFFu);
        fb_draw_line(cx, cy - size / 3, cx, cy + size / 3, 0xD8EEFFu);
    } else if (app == APP_EDGE) {
        fill_circle(cx, cy, size / 3, 0x0F6CBDu);
        fb_draw_circle(cx, cy, size / 3, 0x9CD2FFu);
        draw_text_center(cx, cy - 7, "e", 0xFFFFFFu, 2u);
    } else {
        fill_circle(cx, cy, size / 3, 0x68B7E8u);
        draw_text_center(cx, cy - 6, "i", 0xFFFFFFu, 1u);
    }
}

static void draw_wallpaper(void)
{
    const int w = (int)fb_width();
    const int h = (int)fb_height();
    for (int y = 0; y < h; ++y) {
        const uint32_t t = (uint32_t)((y * 255) / (h > 1 ? h - 1 : 1));
        const uint32_t r = 0x14u + (t * 0x27u) / 255u;
        const uint32_t g = 0x26u;
        const uint32_t b = 0x3Cu + (t * 0x0Cu) / 255u;
        fb_fill_rect(0, y, (uint32_t)w, 1u, (r << 16) | (g << 8) | b);
    }
    fb_draw_circle(w / 2 + w / 8, h / 3, h / 3, 0x3B4C6Cu);
    fb_draw_circle(w / 2 + w / 8, h / 3, h / 3 - 6, 0x33445Fu);
    fill_circle(w / 5, (h * 3) / 4, h / 7, 0x4A2B55u);
}

static void draw_workspace_dots(void)
{
    for (int i = 0; i < WS_COUNT; ++i) {
        fill_circle(108 + i * 14, TOPBAR_H / 2, 4,
                    (i == g_ws) ? 0xFFFFFFu : 0x6A7280u);
    }
}

static void draw_topbar(void)
{
    const int w = (int)fb_width();
    char clock[24];
    clock_text(clock, 0);
    g_clock_x0 = w / 2 - 42;
    g_clock_x1 = w / 2 + 42;
    g_bell_x0 = w - 108;
    g_bell_x1 = w - 92;
    g_quick_x0 = w - 90;

    fb_fill_rect(0, 0, (uint32_t)w, TOPBAR_H, C_TOPBAR);
    draw_text(14, 7, "Activities", C_TOPBAR_TXT, 1u);
    draw_workspace_dots();
    draw_text_center(w / 2, 7, clock, C_TOPBAR_TXT, 1u);

    fill_round_rect(g_bell_x0 + 2, 9, 10, 10, 4, 0xB8C0CFu);
    fb_fill_rect(g_bell_x0 + 6, 19, 3u, 2u, C_TOPBAR);
    fb_fill_rect(g_bell_x0 + 7, 8, 2u, 2u, C_TOPBAR);

    draw_text(w - 88, 7, "zh_OS", C_TOPBAR_DIM, 1u);
    for (int i = 0; i < 4; ++i) {
        fb_fill_rect(w - 34 + i * 4, 19 - i * 3, 2u,
                     (uint32_t)(2 + i * 3), 0xB8C0CFu);
    }
    fb_draw_circle(w - 14, 15, 5, 0xB8C0CFu);
    fb_fill_rect(w - 15, 9, 2u, 7u, C_TOPBAR);
}

static void pop_rect(int *x, int *y, int *w, int *h)
{
    const int sw = (int)fb_width();
    if (g_pop == POP_CALENDAR) {
        *w = 280; *h = 170;
        *x = sw / 2 - 140; *y = TOPBAR_H + 8;
    } else {
        *w = 280; *h = 210;
        *x = sw - 292; *y = TOPBAR_H + 8;
    }
}

static void draw_popover(void)
{
    if (g_pop == POP_NONE) return;
    int px, py, pw, ph;
    pop_rect(&px, &py, &pw, &ph);
    fill_round_rect(px + 4, py + 5, pw, ph, 12, 0x0A0B0Fu);
    fill_round_rect(px, py, pw, ph, 12, 0x23252Du);

    if (g_pop == POP_CALENDAR) {
        uint32_t h = 0, m = 0, d = 1, mo = 1, y = 2026;
        static const char *const months[12] = {
            "January", "February", "March", "April", "May", "June",
            "July", "August", "September", "October", "November", "December"
        };
        char buf[24];
        (void)rtc_read(&h, &m, &d, &mo, &y);
        draw_text(px + 16, py + 12, "Calendar", C_TEXT, 1u);
        u32_to_str(buf, d);
        draw_text(px + 18, py + 40, buf, 0xFFFFFFu, 3u);
        draw_text(px + 70, py + 46, months[(mo - 1u) % 12u], C_TEXT_DIM, 1u);
        u32_to_str(buf, y);
        draw_text(px + 70, py + 66, buf, C_TEXT_DIM, 1u);
        char timebuf[24];
        clock_text(timebuf, 0);
        draw_text(px + 18, py + 112, timebuf, C_ACCENT, 2u);
    } else if (g_pop == POP_QUICK) {
        draw_text(px + 16, py + 10, "Quick Settings", C_TEXT, 1u);
        const int tx0 = px + 14, ty0 = py + 36;
        const int tw = 120, th = 60, gap = 12;
        static const char *const labels[4] = {"Wi-Fi", "Sound", "Night Light", "Lock"};
        int states[4] = {g_wifi, g_sound, g_night, 0};
        for (int i = 0; i < 4; ++i) {
            const int tx = tx0 + (i % 2) * (tw + gap);
            const int ty = ty0 + (i / 2) * (th + gap);
            fill_round_rect(tx, ty, tw, th, 10, states[i] ? 0x35507Au : 0x30333Fu);
            draw_text(tx + 10, ty + 10, labels[i],
                      states[i] ? 0xFFFFFFu : C_TEXT_DIM, 1u);
            fill_circle(tx + tw - 16, ty + 14, 5,
                        states[i] ? C_GREEN : 0x555B66u);
        }
        draw_text(px + 16, py + 180, "Power off: shell shutdown", C_TEXT_DIM, 1u);
    } else {
        draw_text(px + 16, py + 10, "Notifications", C_TEXT, 1u);
        if (g_notif_count <= 0) {
            draw_text(px + 16, py + 44, "No notifications", C_TEXT_DIM, 1u);
        } else {
            for (int i = 0; i < g_notif_count && i < 4; ++i) {
                fill_round_rect(px + 12, py + 34 + i * 40, pw - 24, 32, 8, 0x30333Fu);
                draw_text_max(px + 20, py + 42 + i * 40, g_notifs[i],
                              C_TEXT, 1u, pw - 40);
            }
        }
        draw_text(px + 16, py + 180, "Click to clear all", C_TEXT_DIM, 1u);
    }
}

/* ---------------------------------------------------------------- *
 * 文件系统
 * ---------------------------------------------------------------- */

static void path_parent(const char *path, char *out)
{
    if (slen(path) <= 1) { scopy(out, "/", 96); return; }
    int n = slen(path);
    while (n > 1 && path[n - 1] != '/') --n;
    if (n <= 1) { scopy(out, "/", 96); return; }
    int i;
    for (i = 0; i < n && i < 95; ++i) out[i] = path[i];
    out[i] = '\0';
}

static void path_join(const char *base, const char *name, char *out)
{
    scopy(out, base, 96);
    if (slen(out) > 1) sappend(out, "/", 96);
    sappend(out, name, 96);
}

static void files_load(const char *path)
{
    g_files_count = 0;
    g_files_top = 0;
    for (int i = 0; i < FILE_ROWS; ++i) g_files_row_ys[i] = -1;
    scopy(g_files_path, path, sizeof(g_files_path));
    ramfs_node_t *node = ramfs_lookup(path);
    if (node == 0 || node->type != RAMFS_DIR) {
        scopy(g_files_status, "not a directory", sizeof(g_files_status));
        return;
    }
    if (slen(path) > 1) {
        scopy(g_files[0].name, "..", sizeof(g_files[0].name));
        g_files[0].is_dir = 1;
        g_files[0].size = 0;
        g_files_count = 1;
    }
    for (ramfs_node_t *c = node->children; c != 0 && g_files_count < FILE_ROWS; c = c->next) {
        scopy(g_files[g_files_count].name, c->name, sizeof(g_files[0].name));
        g_files[g_files_count].is_dir = (c->type == RAMFS_DIR);
        g_files[g_files_count].size = c->size;
        ++g_files_count;
    }
    scopy(g_files_status, "", sizeof(g_files_status));
}

static void files_open_entry(int idx)
{
    if (idx < 0 || idx >= g_files_count) return;
    if (g_files[idx].is_dir) {
        char next[96];
        if (g_files[idx].name[0] == '.' && g_files[idx].name[1] == '.') {
            path_parent(g_files_path, next);
        } else {
            path_join(g_files_path, g_files[idx].name, next);
        }
        files_load(next);
    } else {
        char buf[56], num[24];
        scopy(buf, g_files[idx].name, sizeof(buf));
        sappend(buf, "  ", sizeof(buf));
        u64_to_str(num, g_files[idx].size);
        sappend(buf, num, sizeof(buf));
        sappend(buf, " bytes", sizeof(buf));
        scopy(g_files_status, buf, sizeof(g_files_status));
    }
    g_dirty = 1;
}

/* ---------------------------------------------------------------- *
 * Terminal
 * ---------------------------------------------------------------- */

static void term_add(const char *s)
{
    if (g_term_count >= TERM_ROWS) {
        for (int i = 1; i < TERM_ROWS; ++i) {
            scopy(g_term_lines[i - 1], g_term_lines[i], TERM_LINE);
        }
        --g_term_count;
    }
    scopy(g_term_lines[g_term_count], s, TERM_LINE);
    ++g_term_count;
    g_dirty = 1;
}

static void term_prompt(char *out, int cap)
{
    const zh_user_t *u = user_current();
    scopy(out, "[", cap);
    sappend(out, (u != 0) ? u->name : "nobody", cap);
    sappend(out, "@zh_OS ~]", cap);
    sappend(out, user_is_root() ? "# " : "$ ", cap);
}

static void term_init(void)
{
    g_term_count = 0;
    g_term_inlen = 0;
    g_term_input[0] = '\0';
    g_term_sink_on = 0;
    g_term_capture_len = 0;
    g_term_su_active = 0;
    g_term_pw_active = 0;
    g_term_pw_step = 0;
    term_add("zh_OS Terminal 2.0");
    term_add("help lists all commands; help <cmd> for details");
}

/* [ADD] M52.1：完整 Shell 输出接到窗口。vga_putchar 钩子把每个字符
 * 送进来；这里按 54 列折行，\r 覆盖当前行、\b 退格、\t 按 4 列展开。 */
static void term_capture_flush(void)
{
    if (g_term_capture_len == 0) return;
    g_term_capture[g_term_capture_len] = '\0';
    term_add(g_term_capture);
    g_term_capture_len = 0;
}

static void term_sink_char(char c, enum vga_color fg, enum vga_color bg)
{
    (void)fg;
    (void)bg;

    if (!g_term_sink_on) return;
    if (c == '\r') {
        g_term_capture_len = 0;
        return;
    }
    if (c == '\n') {
        term_capture_flush();
        return;
    }
    if (c == '\b') {
        if (g_term_capture_len > 0) --g_term_capture_len;
        return;
    }
    if (c == '\t') {
        int spaces = 4 - (g_term_capture_len & 3);
        while (spaces-- > 0) {
            if (g_term_capture_len >= TERM_LINE - 1) term_capture_flush();
            g_term_capture[g_term_capture_len++] = ' ';
        }
        return;
    }
    if ((unsigned char)c < 32u) return;

    if (g_term_capture_len >= TERM_LINE - 1) term_capture_flush();
    g_term_capture[g_term_capture_len++] = c;
}

static void term_sink_begin(void)
{
    g_term_capture_len = 0;
    g_term_sink_on = 1;
    vga_set_output_hook(term_sink_char);
}

static void term_sink_end(void)
{
    vga_set_output_hook(0);
    term_capture_flush();
    g_term_sink_on = 0;
}

static int term_streq(const char *a, const char *b)
{
    if (a == 0 || b == 0) return a == b;
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int term_command_blocked(const char *name)
{
    static const char *const blocked[] = {
        "login", "logout", "reboot", "shutdown",
        "desktop", "sh3",
        "ring3", "syscall", "taskrun", "elf", "fd", "wr", "spawn",
        "argv", "mm", "cow", "demand", "sig", "vmx",
        "mouse", "draw", "fontscale", "bench"
    };
    for (uint32_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); ++i) {
        if (term_streq(name, blocked[i])) return 1;
    }
    return 0;
}

/* 完整命令表太长，help 只列命令名；help <cmd> 再走内核的详细说明。 */
static void term_help_list(void)
{
    char line[TERM_LINE];
    int len = 0;

    term_add("zh_OS shell commands:");
    for (uint32_t i = 0; i < shell_command_table_size; ++i) {
        const char *name = shell_command_table[i].name;
        const int n = slen(name);
        if (len + 1 + n >= TERM_LINE - 1) {
            line[len] = '\0';
            term_add(line);
            len = 0;
        }
        if (len > 0) line[len++] = ' ';
        scopy(line + len, name, TERM_LINE - len);
        len += n;
    }
    if (len > 0) {
        line[len] = '\0';
        term_add(line);
    }
    term_add("help <command> for details");
}

static void term_clamp_windows(void)
{
    const int sw = (int)fb_width();
    const int sh = (int)fb_height();

    for (int i = 0; i < APP_COUNT; ++i) {
        struct window *w = &g_win[i];
        if (!w->open) continue;
        if (w->maximized) {
            w->x = 0;
            w->y = TOPBAR_H;
            w->w = sw;
            w->h = sh - 4 - TOPBAR_H;
            if (w->rw > sw) w->rw = sw;
            if (w->rh > sh - TOPBAR_H) w->rh = sh - TOPBAR_H;
            if (w->rx + w->rw > sw) w->rx = sw - w->rw;
            if (w->ry + w->rh > sh - 4) w->ry = sh - 4 - w->rh;
            if (w->rx < 0) w->rx = 0;
            if (w->ry < TOPBAR_H) w->ry = TOPBAR_H;
            continue;
        }
        if (w->w > sw) w->w = sw;
        if (w->h > sh - TOPBAR_H) w->h = sh - TOPBAR_H;
        if (w->x < 0) w->x = 0;
        if (w->y < TOPBAR_H) w->y = TOPBAR_H;
        if (w->x + w->w > sw) w->x = sw - w->w;
        if (w->y + w->h > sh) w->y = sh - w->h;
    }
    g_cur_x = sw / 2 - CUR_W / 2;
    g_cur_y = sh / 2 - CUR_H / 2;
    g_dirty = 1;
}

/* 执行完整 shell 命令表里的一项。输出走 vga 钩子进窗口；
 * 需要独占键盘/控制台、会切任务或图形的命令在 term_command_blocked 里挡掉。
 * res 允许：切完模式后由桌面下一帧按新尺寸重画，并把窗口和指针拉回屏内。 */
static void term_run_full(char *cmdline)
{
    char work[96];
    char *argv[SHELL_ARGV_MAX];
    int argc;

    scopy(work, cmdline, sizeof(work));
    argc = shell_parse_line(work, argv, (int)SHELL_ARGV_MAX);
    if (argc == 0) { g_dirty = 1; return; }

    const shell_command_t *cmd = shell_lookup_command(argv[0]);
    if (cmd == 0) {
        char msg[64];
        scopy(msg, "zhsh: ", sizeof(msg));
        sappend(msg, argv[0], sizeof(msg));
        sappend(msg, ": command not found", sizeof(msg));
        term_add(msg);
        g_dirty = 1;
        return;
    }

    if (term_command_blocked(cmd->name)) {
        term_add("gui: needs text console/keyboard; press Esc");
        term_add("and run it from the zhsh prompt");
        g_dirty = 1;
        return;
    }

    const uint32_t old_w = fb_width();
    const uint32_t old_h = fb_height();
    term_sink_begin();
    (void)cmd->fn(argc, argv);
    term_sink_end();

    if (old_w != fb_width() || old_h != fb_height()) {
        term_clamp_windows();
    }
    g_dirty = 1;
}

static void term_exec(void)
{
    char line[128];
    scopy(line, g_term_input, sizeof(line));
    g_term_inlen = 0;
    g_term_input[0] = '\0';

    /* su 的密码在终端内输入：这里只把星号画出来，回车后校验账户。 */
    if (g_term_su_active) {
        zh_user_t *u = user_auth(g_term_su_target, line);
        g_term_su_active = 0;
        if (u != 0) {
            zh_current_user = u;
            char okmsg[64];
            scopy(okmsg, "su: switched to ", sizeof(okmsg));
            sappend(okmsg, u->name, sizeof(okmsg));
            term_add(okmsg);
        } else {
            term_add("su: Authentication failure.");
        }
        g_dirty = 1;
        return;
    }

    /* passwd 的两步输入：第一次存起来，第二次比对后写账户表。 */
    if (g_term_pw_active) {
        if (g_term_pw_step == 1) {
            scopy(g_term_pw_first, line, sizeof(g_term_pw_first));
            g_term_pw_step = 2;
            g_dirty = 1;
            return;
        }
        g_term_pw_active = 0;
        g_term_pw_step = 0;
        if (line[0] == '\0' || !term_streq(line, g_term_pw_first)) {
            term_add("passwd: empty password or passwords do not match.");
        } else {
            const char *target = (g_term_pw_target[0] != '\0') ? g_term_pw_target : 0;
            const int rc = user_set_password(target, line);
            if (rc == USER_ERR_PERMISSION) {
                term_add("Permission denied.");
            } else if (rc != USER_OK) {
                term_add("passwd: could not update password.");
            } else {
                term_add("passwd: password updated (RAM only, reset on reboot).");
                if (users_save() < 0) {
                    term_add("[warn] disk read-only, changes lost on reboot");
                }
            }
        }
        g_dirty = 1;
        return;
    }

    int n = slen(line), start = 0;
    while (line[start] == ' ') ++start;
    while (n > start && line[n - 1] == ' ') --n;
    line[n] = '\0';
    char *cmd = line + start;

    if (*cmd == '\0') { g_dirty = 1; return; }

    char prompt[48];
    char echo[96];
    term_prompt(prompt, (int)sizeof(prompt));
    scopy(echo, prompt, sizeof(echo));
    sappend(echo, cmd, sizeof(echo));
    term_add(echo);

    if (term_streq(cmd, "help")) {
        term_help_list();
    } else if (cmd[0] == 'h' && cmd[1] == 'e' && cmd[2] == 'l' &&
               cmd[3] == 'p' && cmd[4] == ' ') {
        term_run_full(cmd);
    } else if (term_streq(cmd, "clear")) {
        g_term_count = 0;
    } else if (term_streq(cmd, "exit")) {
        close_app(APP_TERMINAL);
    } else if (cmd[0] == 's' && cmd[1] == 'u' &&
               (cmd[2] == '\0' || cmd[2] == ' ')) {
        char *arg = cmd + 2;
        while (*arg == ' ') ++arg;
        int alen = slen(arg);
        while (alen > 0 && arg[alen - 1] == ' ') --alen;
        scopy(g_term_su_target, (alen > 0) ? arg : "root", ZH_USER_NAME_MAX);
        g_term_su_target[alen > 0 ? alen : 4] = '\0';
        g_term_su_active = 1;
    } else if (cmd[0] == 'p' && cmd[1] == 'a' && cmd[2] == 's' &&
               cmd[3] == 's' && cmd[4] == 'w' && cmd[5] == 'd' &&
               (cmd[6] == '\0' || cmd[6] == ' ')) {
        char *arg = cmd + 6;
        while (*arg == ' ') ++arg;
        int alen = slen(arg);
        while (alen > 0 && arg[alen - 1] == ' ') --alen;
        if (alen > 0) {
            arg[alen] = '\0';
            if (!user_is_root()) {
                term_add("Permission denied.");
            } else if (user_find(arg) == 0) {
                term_add("passwd: user does not exist.");
            } else {
                scopy(g_term_pw_target, arg, ZH_USER_NAME_MAX);
                g_term_pw_target[alen] = '\0';
                g_term_pw_active = 1;
                g_term_pw_step = 1;
            }
        } else {
            g_term_pw_target[0] = '\0';
            g_term_pw_active = 1;
            g_term_pw_step = 1;
        }
    } else if (cmd[0] == 'o' && cmd[1] == 'p' && cmd[2] == 'e' &&
               cmd[3] == 'n' && (cmd[4] == '\0' || cmd[4] == ' ')) {
        char *arg = cmd + 4;
        while (*arg == ' ') ++arg;
        if (slen(arg) > 0) {
            int app = -1;
            if (arg[0] == 'f') app = APP_FILES;
            else if (arg[0] == 's') app = APP_SETTINGS;
            else if (arg[0] == 'a') app = APP_ABOUT;
            else if (arg[0] == 'b') app = APP_BROWSER;
            if (app >= 0) {
                if (app == APP_FILES) {
                    char *p = arg + 5;
                    while (*p == ' ') ++p;
                    if (*p != '\0') files_load(p);
                }
                if (app == APP_BROWSER) {
                    char *p = arg;
                    while (*p != '\0' && *p != ' ') ++p;
                    while (*p == ' ') ++p;
                    brow_init();
                    if (*p != '\0') brow_go(p);
                }
                raise_app(app);
                term_add("opened");
            } else {
                term_add("open: unknown app");
            }
        } else {
            term_add("open files|browser|settings|about");
        }
    } else {
        term_run_full(cmd);
    }
    g_dirty = 1;
}

/* ---------------------------------------------------------------- *
 * 窗口内容
 * ---------------------------------------------------------------- */

static void draw_terminal_body(struct window *win)
{
    int y = win->y + TITLE_H + 10;
    const int textw = win->w - 28;
    for (int i = 0; i < g_term_count && i < TERM_ROWS; ++i) {
        draw_text_max(win->x + 14, y, g_term_lines[i], C_TEXT, 1u, textw);
        y += 16;
    }
    y = win->y + win->h - 26;

    char prompt[48];
    const char *input = g_term_input;
    char stars[TERM_INPUT_MAX + 1];
    const char *ask = 0;
    if (g_term_su_active) {
        ask = "Password: ";
    } else if (g_term_pw_active) {
        ask = (g_term_pw_step == 1) ? "New password: " : "Retype new password: ";
    }
    if (ask != 0) {
        scopy(prompt, ask, sizeof(prompt));
        for (int i = 0; i < g_term_inlen; ++i) stars[i] = '*';
        stars[g_term_inlen] = '\0';
        input = stars;
    } else {
        term_prompt(prompt, (int)sizeof(prompt));
    }

    const int prompt_w = slen(prompt) * FONT_W;
    draw_text_max(win->x + 14, y, prompt, C_GREEN, 1u, textw);
    draw_text_max(win->x + 14 + prompt_w, y, input, 0xFFFFFFu, 1u,
                  textw - prompt_w);
    fb_fill_rect(win->x + 14 + prompt_w + g_term_inlen * FONT_W, y, 8u, 14u, C_GREEN);
}

/* ---------------------------------------------------------------- *
 * Browser：HTTP(S) 抓取 + 极简 HTML 文本渲染
 * 不是完整浏览器：没有 CSS/JS、排版和图片解码，只把标题、段落、链接
 * 抽成可滚动的文本行；链接行可点击跳转。
 * ---------------------------------------------------------------- */

static char brow_line_buf[BROW_LINE_MAX];
static int brow_line_len;
static char brow_cur_href[BROW_URL_MAX];
static int brow_cur_heading;
static int brow_pending_space;

static int brow_prefix(const char *s, const char *pre)
{
    while (*pre != '\0') {
        if (*s++ != *pre++) return 0;
    }
    return 1;
}

static int brow_char_eq(char a, char b)
{
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
    return a == b;
}

static void brow_trim(char *s)
{
    int n = slen(s), i = 0;
    while (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n') ++i;
    if (i > 0) {
        for (int k = 0; k <= n - i; ++k) s[k] = s[k + i];
        n -= i;
    }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

static void brow_flush_line(void)
{
    while (brow_line_len > 0 &&
           (brow_line_buf[brow_line_len - 1] == ' ' ||
            brow_line_buf[brow_line_len - 1] == '\t')) {
        --brow_line_len;
    }
    brow_line_buf[brow_line_len] = '\0';
    if (brow_line_len == 0) {
        brow_line_len = 0;
        return;
    }
    /* 中文字体尚未实现：整行只有列表符号时不要留下孤零零的 '-' */
    if (brow_line_len == 1 && brow_line_buf[0] == '-') {
        brow_line_len = 0;
        brow_line_buf[0] = '\0';
        return;
    }
    if (g_brow_line_count < BROW_LINES) {
        struct brow_line *ln = &g_brow_lines[g_brow_line_count++];
        scopy(ln->text, brow_line_buf, BROW_LINE_MAX);
        scopy(ln->href, brow_cur_href, BROW_URL_MAX);
        ln->src[0] = '\0';
        ln->heading = brow_cur_heading;
        ln->img = -1;
    }
    brow_line_len = 0;
    brow_line_buf[0] = '\0';
}

static void brow_append_char(char c)
{
    /* 当前只有 ASCII 点阵字体；跳过 UTF-8 多字节字符，避免画出乱码方块。 */
    if (c < 32 || c > 126) {
        return;
    }
    if (brow_line_len >= 67) {
        if (c == ' ') {
            brow_flush_line();
            return;
        }
        int cut = -1;
        for (int i = brow_line_len - 1; i >= 0; --i) {
            if (brow_line_buf[i] == ' ') { cut = i; break; }
        }
        if (cut > 0) {
            char carry[BROW_LINE_MAX];
            int cl = 0;
            for (int i = cut + 1; i < brow_line_len && cl < BROW_LINE_MAX - 1; ++i) {
                carry[cl++] = brow_line_buf[i];
            }
            carry[cl] = '\0';
            brow_line_buf[cut] = '\0';
            brow_line_len = cut;
            brow_flush_line();
            for (int i = 0; i < cl; ++i) {
                if (brow_line_len < BROW_LINE_MAX - 1) {
                    brow_line_buf[brow_line_len++] = carry[i];
                }
            }
            brow_line_buf[brow_line_len] = '\0';
        } else {
            brow_flush_line();
        }
    }
    if (brow_line_len < BROW_LINE_MAX - 1) {
        brow_line_buf[brow_line_len++] = c;
        brow_line_buf[brow_line_len] = '\0';
    }
}

static void brow_append_text(const char *s)
{
    while (*s != '\0') brow_append_char(*s++);
}

static void brow_break(void)
{
    brow_flush_line();
    brow_pending_space = 0;
}

static void brow_url_clean(char *s)
{
    int r = 0, w = 0;
    while (s[r] != '\0') {
        if (s[r] == '&' && brow_char_eq(s[r + 1], 'a') &&
            brow_char_eq(s[r + 2], 'm') && brow_char_eq(s[r + 3], 'p') &&
            s[r + 4] == ';') {
            s[w++] = '&';
            r += 5;
        } else if (s[r] == '&' && s[r + 1] == '#' && s[r + 2] == '3' &&
                   s[r + 3] == '8' && s[r + 4] == ';') {
            s[w++] = '&';
            r += 5;
        } else {
            s[w++] = s[r++];
        }
    }
    s[w] = '\0';
}

/* HTML 里的 href/src 转成绝对 URL。支持 http(s)、//host、/path、相对路径。 */
static int brow_abs_url(const char *ref, char *out, int cap)
{
    int n = 0;
    const char *base = g_brow_url;
    int https = 0;

    if (ref == 0 || ref[0] == '\0' || ref[0] == '#') return 0;
    if (brow_prefix(ref, "http://") || brow_prefix(ref, "https://")) {
        scopy(out, ref, cap);
        brow_url_clean(out);
        return 1;
    }
    if (brow_prefix(g_brow_url, "https://")) https = 1;

    if (ref[0] == '/' && ref[1] == '/') {
        scopy(out, https ? "https:" : "http:", cap);
        sappend(out, ref, cap);
        brow_url_clean(out);
        return 1;
    }
    if (ref[0] == '/') {
        scopy(out, https ? "https://" : "http://", cap);
        n = slen(out);
        for (int i = (https ? 8 : 7); base[i] != '\0' && base[i] != '/'; ++i) {
            if (n < cap - 1) out[n++] = base[i];
        }
        out[n] = '\0';
        sappend(out, ref, cap);
        brow_url_clean(out);
        return 1;
    }
    scopy(out, base, cap);
    n = slen(out);
    while (n > 0 && out[n - 1] != '/' && out[n - 1] != '?' && out[n - 1] != '#') --n;
    if (n > 0 && out[n - 1] != '/') out[n++] = '/';
    out[n] = '\0';
    sappend(out, ref, cap);
    brow_url_clean(out);
    return 1;
}

static void brow_add_image(const char *src, const char *alt)
{
    brow_break();
    if (g_brow_line_count >= BROW_LINES) return;
    if (g_brow_img_next >= BROW_IMG_MAX) {
        brow_append_text("[image]");
        return;
    }
    struct brow_line *ln = &g_brow_lines[g_brow_line_count++];
    ln->text[0] = '\0';
    ln->href[0] = '\0';
    ln->heading = 0;
    ln->img = g_brow_img_next++;
    scopy(ln->src, src, BROW_URL_MAX);
    {
        char safe[40];
        int n = 0;
        if (alt != 0) {
            for (int i = 0; alt[i] != '\0' && n < (int)sizeof(safe) - 1; ++i) {
                if (alt[i] >= 32 && alt[i] <= 126) safe[n++] = alt[i];
            }
        }
        safe[n] = '\0';
        if (n > 0) scopy(ln->text, safe, BROW_LINE_MAX);
        else scopy(ln->text, "[image]", BROW_LINE_MAX);
    }
}

static int brow_attr(const char *tag, const char *name, char *out, int cap)
{
    const char *p = tag;
    if (out != 0 && cap > 0) out[0] = '\0';
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '>') ++p;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0' || *p == '>') break;
        char an[24];
        int n = 0;
        while (*p != '\0' && *p != '=' && *p != ' ' && *p != '\t' &&
               *p != '>' && *p != '\r' && *p != '\n' && n < 23) {
            an[n++] = *p++;
        }
        an[n] = '\0';
        while (*p == ' ' || *p == '\t') ++p;
        if (*p != '=') continue;
        ++p;
        while (*p == ' ' || *p == '\t') ++p;
        char quote = 0;
        if (*p == '"' || *p == '\'') quote = *p++;
        char val[BROW_URL_MAX];
        int vn = 0;
        while (*p != '\0' && ((quote != 0 && *p != quote) ||
               (quote == 0 && *p != ' ' && *p != '\t' && *p != '>'))) {
            if (vn < (int)sizeof(val) - 1) val[vn++] = *p;
            ++p;
        }
        val[vn] = '\0';
        int match = 1;
        int k = 0;
        while (name[k] != '\0' && an[k] != '\0') {
            if (!brow_char_eq(name[k], an[k])) { match = 0; break; }
            ++k;
        }
        if (name[k] != '\0' || an[k] != '\0') match = 0;
        if (match) {
            if (out != 0) scopy(out, val, cap);
            return 1;
        }
        if (quote != 0 && *p == quote) ++p;
    }
    return 0;
}

static void brow_tag_name(const char *tag, char *out, int cap)
{
    int n = 0;
    while (*tag == ' ' || *tag == '\t') ++tag;
    while (*tag != '\0' && *tag != ' ' && *tag != '\t' && *tag != '>' &&
           *tag != '/' && n < cap - 1) {
        out[n++] = *tag++;
    }
    out[n] = '\0';
}

static int brow_entity(const uint8_t *p, uint32_t remain, char *out)
{
    char name[12];
    uint32_t i, n = 0;
    int value = -1;
    if (remain < 3 || p[0] != '&') return 0;
    for (i = 1; i < remain && i < 10 && p[i] != ';' && p[i] != ' '; ++i) {
        name[n++] = (char)p[i];
    }
    name[n] = '\0';
    if (i >= remain || p[i] != ';') return 0;
    if (brow_prefix(name, "amp")) value = '&';
    else if (brow_prefix(name, "lt")) value = '<';
    else if (brow_prefix(name, "gt")) value = '>';
    else if (brow_prefix(name, "quot")) value = '"';
    else if (brow_prefix(name, "apos")) value = '\'';
    else if (brow_prefix(name, "nbsp")) value = ' ';
    else if (name[0] == '#') {
        int k = 1, base = 10;
        value = 0;
        if (name[1] == 'x' || name[1] == 'X') { base = 16; k = 2; }
        for (; name[k] != '\0'; ++k) {
            int d = name[k];
            if (d >= '0' && d <= '9') d -= '0';
            else if (d >= 'a' && d <= 'f') d = d - 'a' + 10;
            else if (d >= 'A' && d <= 'F') d = d - 'A' + 10;
            else { value = -1; break; }
            value = value * base + d;
        }
    }
    if (value < 0) return 0;
    out[0] = (char)value;
    out[1] = '\0';
    return (int)i + 1;
}

static void brow_parse_html(const uint8_t *data, uint32_t len)
{
    g_brow_line_count = 0;
    g_brow_top = 0;
    brow_line_len = 0;
    brow_line_buf[0] = '\0';
    brow_cur_href[0] = '\0';
    brow_cur_heading = 0;
    brow_pending_space = 0;
    for (int i = 0; i < BROW_LINES; ++i) {
        g_brow_row_ys[i] = -1;
        g_brow_row_hs[i] = 0;
    }

    uint32_t i = 0;
    while (i < len) {
        if (data[i] == '<') {
            if (i + 3u < len && data[i + 1] == '!' && data[i + 2] == '-' &&
                data[i + 3] == '-') {
                i += 4u;
                while (i + 2u < len && !(data[i] == '-' && data[i + 1] == '-' &&
                       data[i + 2] == '>')) ++i;
                i = (i + 2u < len) ? i + 3u : len;
                continue;
            }
            uint32_t end = i + 1u;
            int quote = 0;
            while (end < len) {
                if ((data[end] == '"' || data[end] == '\'') && quote == 0) quote = data[end];
                else if (quote != 0 && data[end] == quote) quote = 0;
                else if (data[end] == '>' && quote == 0) break;
                ++end;
            }
            if (end >= len) break;
            char tag[160];
            uint32_t tn = 0;
            for (uint32_t k = i + 1u; k < end && tn < sizeof(tag) - 1; ++k) {
                tag[tn++] = (char)data[k];
            }
            tag[tn] = '\0';
            int closing = 0;
            uint32_t off = 0;
            while (tag[off] == ' ' || tag[off] == '\t') ++off;
            if (tag[off] == '/') { closing = 1; ++off; }
            char name[24];
            brow_tag_name(tag + off, name, (int)sizeof(name));

            if (!closing && (term_streq(name, "script") || term_streq(name, "style"))) {
                char close[16];
                scopy(close, "</", sizeof(close));
                sappend(close, name, sizeof(close));
                uint32_t k = end + 1u;
                while (k + slen(close) <= len) {
                    if (brow_char_eq((char)data[k], close[0])) {
                        int hit = 1;
                        for (int q = 1; close[q] != '\0'; ++q) {
                            if (!brow_char_eq((char)data[k + (uint32_t)q], close[q])) {
                                hit = 0; break;
                            }
                        }
                        if (hit) {
                            k = k + (uint32_t)slen(close);
                            while (k < len && data[k] != '>') ++k;
                            if (k < len) ++k;
                            break;
                        }
                    }
                    ++k;
                }
                i = k;
                continue;
            }
            if (!closing && term_streq(name, "head")) {
                uint32_t k = end + 1u;
                while (k + 6u <= len) {
                    if (brow_char_eq((char)data[k], '<') &&
                        brow_char_eq((char)data[k + 1u], '/') &&
                        brow_char_eq((char)data[k + 2u], 'h') &&
                        brow_char_eq((char)data[k + 3u], 'e') &&
                        brow_char_eq((char)data[k + 4u], 'a') &&
                        brow_char_eq((char)data[k + 5u], 'd')) {
                        k += 6u;
                        while (k < len && data[k] != '>') ++k;
                        if (k < len) ++k;
                        break;
                    }
                    ++k;
                }
                i = k;
                continue;
            }

            if (term_streq(name, "a")) {
                if (closing) {
                    brow_break();
                    brow_cur_href[0] = '\0';
                } else {
                    char href[BROW_URL_MAX];
                    brow_break();
                    if (brow_attr(tag + off, "href", href, (int)sizeof(href)) &&
                        href[0] != '\0' && href[0] != '#') {
                        char abs[BROW_URL_MAX];
                        if (brow_prefix(href, "about:")) {
                            scopy(abs, href, sizeof(abs));
                        } else if (brow_abs_url(href, abs, (int)sizeof(abs))) {
                            scopy(brow_cur_href, abs, BROW_URL_MAX);
                        }
                    }
                }
            } else if (term_streq(name, "h1") || term_streq(name, "h2") ||
                       term_streq(name, "h3")) {
                brow_break();
                brow_cur_heading = closing ? 0 : 1;
            } else if (term_streq(name, "p") || term_streq(name, "div") ||
                       term_streq(name, "br") || term_streq(name, "tr")) {
                brow_break();
            } else if (term_streq(name, "li")) {
                brow_break();
                if (!closing) brow_append_text("- ");
            } else if (!closing && term_streq(name, "img")) {
                char src[BROW_URL_MAX];
                char alt[40];
                char abs[BROW_URL_MAX];
                alt[0] = '\0';
                src[0] = '\0';
                brow_attr(tag + off, "alt", alt, (int)sizeof(alt));
                if (brow_attr(tag + off, "src", src, (int)sizeof(src)) &&
                    !brow_prefix(src, "data:") &&
                    !brow_prefix(src, "javascript:") &&
                    brow_abs_url(src, abs, (int)sizeof(abs))) {
                    brow_add_image(abs, alt);
                } else {
                    brow_break();
                    if (alt[0] != '\0') {
                        brow_append_text("[");
                        brow_append_text(alt);
                        brow_append_text("]");
                    } else {
                        brow_append_text("[image]");
                    }
                }
            }
            i = end + 1u;
            continue;
        }

        if (data[i] == '&') {
            char ent[2];
            int used = brow_entity(data + i, len - i, ent);
            if (used > 0) {
                if (ent[0] == ' ') {
                    if (brow_line_len > 0) brow_pending_space = 1;
                } else {
                    if (brow_pending_space && brow_line_len > 0) brow_append_char(' ');
                    brow_pending_space = 0;
                    brow_append_char(ent[0]);
                }
                i += (uint32_t)used;
                continue;
            }
        }

        char ch = (char)data[i++];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (brow_line_len > 0) brow_pending_space = 1;
            continue;
        }
        if (brow_pending_space && brow_line_len > 0) brow_append_char(' ');
        brow_pending_space = 0;
        brow_append_char(ch);
    }
    brow_break();
}

static const char brow_start_html[] =
    "<h1>zh_OS Browser</h1>"
    "<p>Type a URL in the bar above and press Enter.</p>"
    "<p>HTTP and HTTPS are supported. HTML is rendered as text and a 240x160 "
    "thumbnail of JPEG/PNG/BMP images is shown; CSS, JavaScript, forms and "
    "video are not implemented.</p>"
    "<p>Try <a href=\"http://example.com/\">example.com</a>.</p>"
    "<p>Local test page: <a href=\"http://10.0.2.2:8000/\">10.0.2.2:8000</a></p>"
    "<p>Use the mouse wheel to scroll, click a blue link to follow it, "
    "and use the buttons at the top-left to go back or forward.</p>";

static void brow_sink(char c, enum vga_color fg, enum vga_color bg)
{
    (void)c; (void)fg; (void)bg;
}

static int brow_contains_ci(const char *s, const char *word)
{
    while (*s != '\0') {
        int k = 0;
        while (word[k] != '\0' && s[k] != '\0' &&
               brow_char_eq(s[k], word[k])) ++k;
        if (word[k] == '\0') return 1;
        ++s;
    }
    return 0;
}

/* 从 <meta property="og:image" content="..."> 里找网页主图。 */
static int brow_find_og(const uint8_t *data, uint32_t len, char *out, int cap)
{
    for (uint32_t i = 0; i + 5u < len; ++i) {
        if (data[i] != '<') continue;
        uint32_t j = i + 1u;
        while (j < len && (data[j] == ' ' || data[j] == '\t')) ++j;
        if (!(brow_char_eq((char)data[j], 'm') &&
              brow_char_eq((char)data[j + 1u], 'e') &&
              brow_char_eq((char)data[j + 2u], 't') &&
              brow_char_eq((char)data[j + 3u], 'a'))) continue;
        uint32_t e = j;
        char quote = 0;
        while (e < len) {
            if ((data[e] == '"' || data[e] == '\'') && quote == 0) quote = (char)data[e];
            else if (quote != 0 && data[e] == quote) quote = 0;
            else if (data[e] == '>' && quote == 0) break;
            ++e;
        }
        if (e >= len) break;
        char tag[512];
        uint32_t tn = 0;
        for (uint32_t k = i + 1u; k < e && tn < sizeof(tag) - 1u; ++k) {
            tag[tn++] = (char)data[k];
        }
        tag[tn] = '\0';
        if (brow_contains_ci(tag, "og:image")) {
            char val[BROW_URL_MAX];
            if (brow_attr(tag, "content", val, (int)sizeof(val)) && val[0] != '\0') {
                if (brow_abs_url(val, out, cap)) {
                    return 1;
                }
            }
        }
        i = e;
    }
    return 0;
}

static void brow_insert_hero(void)
{
    if (g_brow_hero[0] == '\0' || g_brow_line_count >= BROW_LINES) return;
    for (int i = g_brow_line_count; i > 0; --i) {
        g_brow_lines[i] = g_brow_lines[i - 1];
    }
    struct brow_line *ln = &g_brow_lines[0];
    ln->text[0] = '\0';
    ln->href[0] = '\0';
    ln->heading = 0;
    ln->img = 0;
    scopy(ln->src, g_brow_hero, BROW_URL_MAX);
    scopy(ln->text, "[web image]", BROW_LINE_MAX);
    ++g_brow_line_count;
}

static void brow_reset_page(void)
{
    g_brow_line_count = 0;
    g_brow_top = 0;
    g_brow_img_next = 0;
    g_brow_hero[0] = '\0';
    for (int i = 0; i < BROW_IMG_MAX; ++i) g_brow_images[i].ready = 0;
}

static int brow_fetch_images(void)
{
    int ok = 0;
    for (int i = 0; i < g_brow_line_count; ++i) {
        struct brow_line *ln = &g_brow_lines[i];
        if (ln->img < 0 || ln->img >= BROW_IMG_MAX) continue;
        struct brow_image *im = &g_brow_images[ln->img];
        uint32_t got = 0;
        im->ready = 0;
        vga_set_output_hook(brow_sink);
        int rc = net_http_get_mem(ln->src, g_brow_img_buf, BROW_IMG_FETCH_MAX,
                                  &got, 8000u);
        vga_set_output_hook(0);
        if (rc == 0 && got > 0u) {
            int iw = 0, ih = 0;
            if (img_make_thumb(g_brow_img_buf, got, im->pix, &iw, &ih) == 0 &&
                iw > 0 && ih > 0) {
                im->w = iw;
                im->h = ih;
                im->ready = 1;
                ++ok;
                continue;
            }
        }
        ln->img = -1;
        if (ln->text[0] == '\0') scopy(ln->text, "[image]", BROW_LINE_MAX);
    }
    return ok;
}

static void brow_set_status(const char *s)
{
    scopy(g_brow_status, s, sizeof(g_brow_status));
}

static void brow_normalize(const char *in, char *out, int cap)
{
    char tmp[BROW_URL_MAX];
    scopy(tmp, in, sizeof(tmp));
    brow_trim(tmp);
    if (tmp[0] == '\0') { scopy(out, "about:start", cap); return; }
    if (brow_prefix(tmp, "about:") ||
        brow_prefix(tmp, "http://") || brow_prefix(tmp, "https://")) {
        scopy(out, tmp, cap);
    } else {
        scopy(out, "http://", cap);
        sappend(out, tmp, cap);
    }
}

static void brow_load(void)
{
    g_dirty = 1;
    brow_reset_page();
    brow_set_status("Loading...");
    if (term_streq(g_brow_url, "about:start")) {
        brow_parse_html((const uint8_t *)brow_start_html,
                        (uint32_t)slen(brow_start_html));
        brow_set_status("Start page");
        return;
    }
    if (!e1000_present()) {
        brow_set_status("No e1000 network card");
        return;
    }
    uint32_t got = 0;
    vga_set_output_hook(brow_sink);
    int rc = net_http_get_mem(g_brow_url, g_brow_page, BROW_PAGE_MAX,
                              &got, 8000u);
    vga_set_output_hook(0);
    if (rc != 0) {
        if (rc == -2) {
            brow_set_status("Page too large (max 256 KB)");
        } else {
            brow_set_status("Load failed: DNS/TCP/HTTP/TLS");
        }
        return;
    }

    if (brow_find_og(g_brow_page, got, g_brow_hero, sizeof(g_brow_hero))) {
        g_brow_img_next = 1;    /* 0 号留给网页主图 */
    }
    brow_parse_html(g_brow_page, got);
    if (g_brow_hero[0] != '\0') brow_insert_hero();

    int imgs = brow_fetch_images();
    char num[16];
    u32_to_str(num, got);
    scopy(g_brow_status, "Loaded ", sizeof(g_brow_status));
    sappend(g_brow_status, num, sizeof(g_brow_status));
    sappend(g_brow_status, " bytes", sizeof(g_brow_status));
    if (imgs > 0) {
        char n2[16];
        u32_to_str(n2, (uint32_t)imgs);
        sappend(g_brow_status, ", ", sizeof(g_brow_status));
        sappend(g_brow_status, n2, sizeof(g_brow_status));
        sappend(g_brow_status, " img", sizeof(g_brow_status));
    }
}

static void brow_init(void)
{
    if (g_brow_ready) return;
    g_brow_ready = 1;
    scopy(g_brow_url, "about:start", sizeof(g_brow_url));
    scopy(g_brow_hist[0], g_brow_url, sizeof(g_brow_hist[0]));
    g_brow_hist_len = 1;
    g_brow_hist_pos = 0;
    g_brow_edit_active = 1;
    scopy(g_brow_edit, g_brow_url, sizeof(g_brow_edit));
    g_brow_edit_len = slen(g_brow_edit);
    brow_load();
}

static void brow_go(const char *url)
{
    char norm[BROW_URL_MAX];
    brow_normalize(url, norm, (int)sizeof(norm));
    if (brow_prefix(norm, "about:start")) {
        scopy(norm, "about:start", sizeof(norm));
    }
    if (g_brow_hist_pos + 1 < g_brow_hist_len) {
        g_brow_hist_len = g_brow_hist_pos + 1;
    }
    if (g_brow_hist_len < BROW_HIST) {
        scopy(g_brow_hist[g_brow_hist_len], norm, BROW_URL_MAX);
        g_brow_hist_pos = g_brow_hist_len;
        ++g_brow_hist_len;
    } else {
        g_brow_hist_pos = BROW_HIST - 1;
        scopy(g_brow_hist[g_brow_hist_pos], norm, BROW_URL_MAX);
    }
    scopy(g_brow_url, norm, sizeof(g_brow_url));
    g_brow_edit_active = 0;
    brow_load();
}

static void brow_back(void)
{
    if (g_brow_hist_pos <= 0) {
        brow_set_status("No previous page");
        g_dirty = 1;
        return;
    }
    --g_brow_hist_pos;
    scopy(g_brow_url, g_brow_hist[g_brow_hist_pos], sizeof(g_brow_url));
    g_brow_edit_active = 0;
    brow_load();
}

static void brow_forward(void)
{
    if (g_brow_hist_pos + 1 >= g_brow_hist_len) {
        brow_set_status("No next page");
        g_dirty = 1;
        return;
    }
    ++g_brow_hist_pos;
    scopy(g_brow_url, g_brow_hist[g_brow_hist_pos], sizeof(g_brow_url));
    g_brow_edit_active = 0;
    brow_load();
}

static void draw_browser_image(int x, int y, int maxw, int bottom,
                               struct brow_image *im)
{
    int dw = im->w, dh = im->h;
    if (dw <= 0 || dh <= 0) return;
    if (dw > maxw) {
        dh = dh * maxw / dw;
        dw = maxw;
    }
    for (int py = 0; py < dh; ++py) {
        if (y + py >= bottom) break;
        int sy = py * im->h / dh;
        if (sy >= im->h) sy = im->h - 1;
        for (int px = 0; px < dw; ++px) {
            int sx = px * im->w / dw;
            if (sx >= im->w) sx = im->w - 1;
            fb_draw_pixel((uint32_t)(x + px), (uint32_t)(y + py),
                          im->pix[sy * 240 + sx]);
        }
    }
}

static void draw_browser_body(struct window *win)
{
    const int bx = win->x + 10;
    const int by = win->y + TITLE_H + 6;
    const int bw = win->w - 20;
    const int toolbar_h = 26;
    const int url_x = bx + 78;
    const int url_w = bw - 78;

    fb_fill_rect(bx, by, (uint32_t)bw, (uint32_t)toolbar_h, 0x20222Au);
    draw_text(bx + 7, by + 5, "<", C_TEXT, 1u);
    draw_text(bx + 31, by + 5, ">", C_TEXT, 1u);
    draw_text(bx + 55, by + 5, "R", C_TEXT, 1u);
    fb_fill_rect(url_x, by + 2, (uint32_t)url_w, 22u,
                 g_brow_edit_active ? 0x0D0F14u : 0x15171Du);
    fb_draw_rect(url_x, by + 2, (uint32_t)url_w, 22u,
                 g_brow_edit_active ? C_ACCENT : 0x3A3D49u);
    const char *shown = g_brow_edit_active ? g_brow_edit : g_brow_url;
    draw_text_browser(url_x + 5, by + 5, shown, C_TEXT, 1u, url_w - 10);
    if (g_brow_edit_active) {
        fb_fill_rect(url_x + 5 + g_brow_edit_len * FONT_W, by + 5, 8u, 14u, C_GREEN);
    }

    const int content_y = by + toolbar_h + 8;
    const int content_bottom = win->y + win->h - 22;
    int rows = (content_bottom - content_y) / 16;
    if (rows < 1) rows = 1;
    if (g_brow_top > g_brow_line_count - 1) g_brow_top = g_brow_line_count - 1;
    if (g_brow_top < 0) g_brow_top = 0;
    for (int i = 0; i < BROW_LINES; ++i) {
        g_brow_row_ys[i] = -1;
        g_brow_row_hs[i] = 0;
    }

    int y = content_y;
    int visible = 0;
    for (int i = g_brow_top; i < g_brow_line_count; ++i) {
        int rh = 16;
        if (g_brow_lines[i].img >= 0) {
            struct brow_image *im = &g_brow_images[g_brow_lines[i].img];
            if (im->ready) rh = im->h + 8;
        }
        if (y + rh > content_bottom && visible > 0) break;
        g_brow_row_ys[i] = y;
        g_brow_row_hs[i] = rh;
        if (g_brow_lines[i].img >= 0) {
            struct brow_image *im = &g_brow_images[g_brow_lines[i].img];
            if (im->ready) {
                draw_browser_image(bx + 8, y, bw - 22, content_bottom, im);
            } else {
                draw_text_browser(bx + 8, y, g_brow_lines[i].text,
                                  C_TEXT_DIM, 1u, bw - 22);
            }
        } else {
            const uint32_t color = (g_brow_lines[i].href[0] != '\0')
                                 ? C_ACCENT : (g_brow_lines[i].heading ? C_ORANGE : C_TEXT);
            draw_text_browser(bx + 8, y, g_brow_lines[i].text, color, 1u, bw - 22);
            if (g_brow_lines[i].href[0] != '\0') {
                int tw = slen(g_brow_lines[i].text) * FONT_W;
                if (tw > bw - 22) tw = bw - 22;
                fb_fill_rect(bx + 8, y + 14, (uint32_t)tw, 1u, C_ACCENT);
            }
        }
        y += rh;
        ++visible;
        if (y >= content_bottom) break;
    }
    g_brow_visible_rows = visible > 0 ? visible : 1;

    if (g_brow_line_count > visible && visible > 0) {
        const int track_x = win->x + win->w - 9;
        const int track_y = content_y;
        const int track_h = rows * 16 - 2;
        int thumb_h = track_h * visible / g_brow_line_count;
        if (thumb_h < 10) thumb_h = 10;
        const int max_top = g_brow_line_count - visible;
        const int thumb_y = (max_top > 0)
                          ? track_y + (track_h - thumb_h) * g_brow_top / max_top
                          : track_y;
        fb_fill_rect(track_x, track_y, 3u, (uint32_t)track_h, 0x353845u);
        fb_fill_rect(track_x, thumb_y, 3u, (uint32_t)thumb_h, C_ACCENT);
    }

    char foot[80];
    scopy(foot, g_brow_status, sizeof(foot));
    if (g_brow_edit_active) {
        scopy(foot, "URL bar active - press Enter to load", sizeof(foot));
    }
    draw_text_browser(bx + 8, win->y + win->h - 18, foot, C_TEXT_DIM, 1u, bw - 8);
}

static void browser_key(char ch)
{
    brow_init();
    if (keyboard_ctrl_down() && (ch == 'l' || ch == 'L')) {
        g_brow_edit_active = 1;
        scopy(g_brow_edit, g_brow_url, sizeof(g_brow_edit));
        g_brow_edit_len = slen(g_brow_edit);
        g_dirty = 1;
        return;
    }
    if (!g_brow_edit_active) {
        if (ch == '\b') brow_back();
        else if (keyboard_ctrl_down() && (ch == 'r' || ch == 'R')) brow_load();
        return;
    }
    if (ch == '\b') {
        if (g_brow_edit_len > 0) {
            --g_brow_edit_len;
            g_brow_edit[g_brow_edit_len] = '\0';
            g_dirty = 1;
        }
        return;
    }
    if (ch == '\n') {
        char url[BROW_URL_MAX];
        scopy(url, g_brow_edit, sizeof(url));
        brow_trim(url);
        if (url[0] != '\0') brow_go(url);
        g_dirty = 1;
        return;
    }
    if (ch >= 32 && ch <= 126 && g_brow_edit_len < BROW_URL_MAX - 1) {
        g_brow_edit[g_brow_edit_len++] = ch;
        g_brow_edit[g_brow_edit_len] = '\0';
        g_dirty = 1;
    }
}

static void browser_click(int x, int y)
{
    brow_init();
    struct window *w = &g_win[APP_BROWSER];
    const int bx = w->x + 10;
    const int by = w->y + TITLE_H + 6;
    const int bw = w->w - 20;
    const int toolbar_h = 26;
    const int url_x = bx + 78;
    const int url_w = bw - 78;

    if (in_rect(x, y, bx + 2, by + 2, 22, 22)) { brow_back(); return; }
    if (in_rect(x, y, bx + 26, by + 2, 22, 22)) { brow_forward(); return; }
    if (in_rect(x, y, bx + 50, by + 2, 22, 22)) {
        g_brow_edit_active = 0;
        brow_load();
        return;
    }
    if (in_rect(x, y, url_x, by + 2, url_w, 22)) {
        g_brow_edit_active = 1;
        scopy(g_brow_edit, g_brow_url, sizeof(g_brow_edit));
        g_brow_edit_len = slen(g_brow_edit);
        g_dirty = 1;
        return;
    }
    for (int i = 0; i < g_brow_line_count; ++i) {
        if (g_brow_row_ys[i] >= 0 && g_brow_lines[i].href[0] != '\0' &&
            in_rect(x, y, w->x + 18, g_brow_row_ys[i], w->w - 28,
                    g_brow_row_hs[i] > 0 ? g_brow_row_hs[i] : 16)) {
            char url[BROW_URL_MAX];
            scopy(url, g_brow_lines[i].href, sizeof(url));
            brow_go(url);
            return;
        }
    }
    g_brow_edit_active = 0;
    g_dirty = 1;
}

static void browser_wheel(int32_t dz)
{
    brow_init();
    int max_top = g_brow_line_count - 1;
    if (max_top < 0) max_top = 0;
    g_brow_top -= (int)dz;
    if (g_brow_top < 0) g_brow_top = 0;
    if (g_brow_top > max_top) g_brow_top = max_top;
    g_dirty = 1;
}

static void edge_viewport(struct window *win, int *vx, int *vy, int *vw, int *vh)
{
    int bx = win->x + 2;
    int by = win->y + TITLE_H + EDGE_BAR_H + 2;
    int bw = win->w - 4;
    int bh = win->h - TITLE_H - EDGE_BAR_H - 22;
    if (bw < 1) bw = 1;
    if (bh < 1) bh = 1;

    int dw = bw;
    int dh = dw * RFB_HEIGHT / RFB_WIDTH;
    if (dh > bh) {
        dh = bh;
        dw = dh * RFB_WIDTH / RFB_HEIGHT;
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    *vx = bx + (bw - dw) / 2;
    *vy = by + (bh - dh) / 2;
    *vw = dw;
    *vh = dh;
}

static void edge_connect_now(void)
{
    static const char *const hosts[] = {"10.0.2.2", "10.0.2.100"};
    if (rfb_connected()) return;
    g_edge_url_mode = 0;
    /* QEMU user-net exposes the host at 10.0.2.2; the guestfwd test setup
     * additionally maps 10.0.2.100:5900.  Try both, VBox stops at the first. */
    for (uint32_t i = 0u; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
        if (rfb_connect(hosts[i], 5900, 1000u) == 0) {
            (void)rfb_request_frame(10000u);
            break;
        }
    }
    g_edge_last_refresh = pit_get_ticks();
    g_dirty = 1;
}

static void edge_tick(void)
{
    if (!rfb_connected()) return;
    if (pit_get_ticks() - g_edge_last_refresh < 30u) return; /* 300 ms */
    g_edge_last_refresh = pit_get_ticks();
    (void)rfb_request_frame(10000u);
    g_dirty = 1;
}

static void edge_draw(struct window *win)
{
    const int bar_y = win->y + TITLE_H;
    fb_fill_rect(win->x + 2, bar_y, (uint32_t)(win->w - 4),
                 (uint32_t)EDGE_BAR_H, 0x20222Au);
    draw_text(win->x + 10, bar_y + 5, "Remote Edge", C_TEXT, 1u);
    if (g_edge_url_mode) {
        draw_text(win->x + 96, bar_y + 5, "URL> type + Enter", C_GREEN, 1u);
    }

    const int cbtn_x = win->x + win->w - 28;
    fb_fill_rect(cbtn_x, bar_y + 4, 20u, 18u, 0x30333Fu);
    fb_draw_rect(cbtn_x, bar_y + 4, 20u, 18u, 0x555A69u);
    draw_text_center(cbtn_x + 10, bar_y + 6, "C", 0xFFFFFFu, 1u);

    edge_viewport(win, &g_edge_vx, &g_edge_vy, &g_edge_vw, &g_edge_vh);
    fb_fill_rect(g_edge_vx, g_edge_vy, (uint32_t)g_edge_vw, (uint32_t)g_edge_vh,
                 0x101014u);

    if (!rfb_connected()) {
        draw_text_center(win->x + win->w / 2, win->y + TITLE_H + 92,
                         "Remote Edge not connected", C_TEXT, 1u);
        draw_text_center(win->x + win->w / 2, win->y + TITLE_H + 114,
                         "Click C or press Ctrl+6 to connect", C_TEXT_DIM, 1u);
        draw_text_center(win->x + win->w / 2, win->y + TITLE_H + 136,
                         "Host: 10.0.2.2:5900", C_TEXT_DIM, 1u);
    } else {
        const uint32_t *fb = rfb_framebuffer();
        if (g_edge_vw == RFB_WIDTH && g_edge_vh == RFB_HEIGHT) {
            for (int py = 0; py < RFB_HEIGHT; ++py) {
                for (int px = 0; px < RFB_WIDTH; ++px) {
                    fb_draw_pixel((uint32_t)(g_edge_vx + px),
                                  (uint32_t)(g_edge_vy + py),
                                  fb[py * RFB_WIDTH + px]);
                }
            }
        } else {
            for (int py = 0; py < g_edge_vh; ++py) {
                int sy = py * RFB_HEIGHT / g_edge_vh;
                for (int px = 0; px < g_edge_vw; ++px) {
                    int sx = px * RFB_WIDTH / g_edge_vw;
                    fb_draw_pixel((uint32_t)(g_edge_vx + px),
                                  (uint32_t)(g_edge_vy + py),
                                  fb[sy * RFB_WIDTH + sx]);
                }
            }
        }
    }

    draw_text_max(win->x + 8, win->y + win->h - 17,
                  rfb_status(), rfb_connected() ? C_GREEN : C_ORANGE,
                  1u, win->w - 16);
}

static int edge_map_point(int x, int y, int *rx, int *ry)
{
    if (g_edge_vw <= 0 || g_edge_vh <= 0) return 0;
    if (x < g_edge_vx || y < g_edge_vy ||
        x >= g_edge_vx + g_edge_vw || y >= g_edge_vy + g_edge_vh) {
        return 0;
    }
    *rx = (x - g_edge_vx) * RFB_WIDTH / g_edge_vw;
    *ry = (y - g_edge_vy) * RFB_HEIGHT / g_edge_vh;
    if (*rx < 0) *rx = 0;
    if (*ry < 0) *ry = 0;
    if (*rx >= RFB_WIDTH) *rx = RFB_WIDTH - 1;
    if (*ry >= RFB_HEIGHT) *ry = RFB_HEIGHT - 1;
    return 1;
}

static void edge_click(int x, int y)
{
    struct window *w = &g_win[APP_EDGE];
    const int cbtn_x = w->x + w->w - 28;
    if (in_rect(x, y, cbtn_x, w->y + TITLE_H + 4, 20, 18)) {
        rfb_close();
        edge_connect_now();
        return;
    }
    if (!rfb_connected()) {
        edge_connect_now();
        return;
    }
    int rx, ry;
    if (edge_map_point(x, y, &rx, &ry)) {
        (void)rfb_pointer(1u, (uint16_t)rx, (uint16_t)ry);
        (void)rfb_pointer(0u, (uint16_t)rx, (uint16_t)ry);
        g_edge_motion_x = x;
        g_edge_motion_y = y;
    }
}

static void edge_motion(int x, int y)
{
    if (!rfb_connected()) return;
    if (x == g_edge_motion_x && y == g_edge_motion_y) return;
    int rx, ry;
    if (!edge_map_point(x, y, &rx, &ry)) return;
    g_edge_motion_x = x;
    g_edge_motion_y = y;
    (void)rfb_pointer(0u, (uint16_t)rx, (uint16_t)ry);
}

static void edge_wheel(int x, int y, int dz)
{
    if (!rfb_connected() || dz == 0) return;
    int rx, ry;
    if (!edge_map_point(x, y, &rx, &ry)) return;
    int steps = dz < 0 ? -dz : dz;
    if (steps > 4) steps = 4;
    for (int i = 0; i < steps; ++i) {
        (void)rfb_pointer(dz > 0 ? 0x10u : 0x08u,
                          (uint16_t)rx, (uint16_t)ry);
    }
}

static uint32_t edge_keysym(char ch)
{
    switch (ch) {
        case '\b': return 0xFF08u;
        case '\n': return 0xFF0Du;
        case '\t': return 0xFF09u;
        case 27:   return 0xFF1Bu;
        default: break;
    }
    if (ch >= 32 && ch <= 126) return (uint32_t)ch;
    return 0u;
}

static void edge_send_ctrl_l(void)
{
    (void)rfb_key(1, 0xFFE3u);
    (void)rfb_key(1, (uint32_t)'l');
    (void)rfb_key(0, (uint32_t)'l');
    (void)rfb_key(0, 0xFFE3u);
}

static void edge_key_char(char ch)
{
    uint32_t ks;
    if (!rfb_connected()) return;

    /* A local URL mode makes the remote address bar usable even when the
     * QEMU/HMP test path does not deliver a Ctrl modifier.  Press '/' to
     * enter it, type the URL, press Enter to send it to real Edge. */
    if (!g_edge_url_mode && ch == '/') {
        g_edge_url_mode = 1;
        edge_send_ctrl_l();
        g_dirty = 1;
        return;
    }
    if (g_edge_url_mode && ch == '\n') {
        g_edge_url_mode = 0;
        (void)rfb_key(1, 0xFF0Du);
        (void)rfb_key(0, 0xFF0Du);
        g_dirty = 1;
        return;
    }
    if (g_edge_url_mode && ch == '\b') {
        (void)rfb_key(1, 0xFF08u);
        (void)rfb_key(0, 0xFF08u);
        g_dirty = 1;
        return;
    }

    ks = edge_keysym(ch);
    if (ks == 0u) return;

    if (keyboard_ctrl_down() && ch >= 32 && ch <= 126) {
        (void)rfb_key(1, 0xFFE3u);  /* Control_L */
        (void)rfb_key(1, ks);
        (void)rfb_key(0, ks);
        (void)rfb_key(0, 0xFFE3u);
        return;
    }
    if ((ch >= 'A' && ch <= 'Z') ||
        (ch >= '!' && ch <= '~' && edge_keysym(ch) == (uint32_t)ch &&
         (ch == '!' || ch == '@' || ch == '#' || ch == '$' || ch == '%' ||
          ch == '^' || ch == '&' || ch == '*' || ch == '(' || ch == ')' ||
          ch == '_' || ch == '+' || ch == '{' || ch == '}' || ch == '|' ||
          ch == ':' || ch == '"' || ch == '<' || ch == '>' || ch == '?'))) {
        (void)rfb_key(1, 0xFFE1u);  /* Shift_L */
        (void)rfb_key(1, ks);
        (void)rfb_key(0, ks);
        (void)rfb_key(0, 0xFFE1u);
        return;
    }
    (void)rfb_key(1, ks);
    (void)rfb_key(0, ks);
}

static void edge_key_special(uint8_t key)
{
    uint32_t ks = 0u;
    if (!rfb_connected()) return;
    if (key == (uint8_t)KEY_UP) ks = 0xFF52u;
    else if (key == (uint8_t)KEY_DOWN) ks = 0xFF54u;
    else if (key == (uint8_t)KEY_LEFT) ks = 0xFF51u;
    else if (key == (uint8_t)KEY_RIGHT) ks = 0xFF53u;
    else if (key == (uint8_t)KEY_PGUP) ks = 0xFF55u;
    else if (key == (uint8_t)KEY_PGDN) ks = 0xFF56u;
    else if (key == (uint8_t)KEY_HOME) ks = 0xFF50u;
    else if (key == (uint8_t)KEY_END) ks = 0xFF57u;
    else if (key == (uint8_t)KEY_DEL) ks = 0xFFFFu;
    else if (key == (uint8_t)KEY_ESC) ks = 0xFF1Bu;
    if (ks != 0u) {
        (void)rfb_key(1, ks);
        (void)rfb_key(0, ks);
    }
}

static void draw_files_body(struct window *win)
{
    const int body_y = win->y + TITLE_H;
    const int body_h = win->h - TITLE_H;
    static const char *const side[4] = {"Home", "Root", "bin", "root"};
    fb_fill_rect(win->x + 2, body_y, 92u, (uint32_t)(body_h - 2), 0x20222Au);
    for (int i = 0; i < 4; ++i) {
        draw_text(win->x + 12, body_y + 6 + i * 20, side[i], i == 0 ? 0xFFFFFFu : C_TEXT_DIM, 1u);
    }

    draw_text_max(win->x + 104, body_y + 8, g_files_path, C_TEXT_DIM, 1u, win->w - 116);
    g_files_row_y0 = body_y + 32;
    const int list_bottom = win->y + win->h - 28;
    int rows = (list_bottom - g_files_row_y0) / 24;
    if (rows < 1) rows = 1;
    if (rows > FILE_ROWS) rows = FILE_ROWS;
    g_files_visible_rows = rows;

    if (g_files_top > g_files_count - rows) g_files_top = g_files_count - rows;
    if (g_files_top < 0) g_files_top = 0;

    for (int i = 0; i < FILE_ROWS; ++i) g_files_row_ys[i] = -1;
    for (int r = 0; r < rows; ++r) {
        const int i = g_files_top + r;
        if (i >= g_files_count) break;
        const int ry = g_files_row_y0 + r * 24;
        g_files_row_ys[i] = ry;
        if (g_files[i].is_dir) {
            fb_fill_rect(win->x + 108, ry + 4, 12u, 8u, C_ORANGE);
        } else {
            fb_fill_rect(win->x + 108, ry + 3, 10u, 10u, 0x8A93B8u);
        }
        draw_text_max(win->x + 126, ry, g_files[i].name, C_TEXT, 1u, win->w - 138);
    }

    if (g_files_count > rows) {
        const int track_x = win->x + win->w - 9;
        const int track_y = g_files_row_y0;
        const int track_h = rows * 24 - 2;
        int thumb_h = track_h * rows / g_files_count;
        if (thumb_h < 10) thumb_h = 10;
        const int max_top = g_files_count - rows;
        const int thumb_y = track_y + (track_h - thumb_h) * g_files_top / max_top;
        fb_fill_rect(track_x, track_y, 3u, (uint32_t)track_h, 0x353845u);
        fb_fill_rect(track_x, thumb_y, 3u, (uint32_t)thumb_h, C_ACCENT);
    }

    if (g_files_status[0] != '\0') {
        draw_text_max(win->x + 104, win->y + win->h - 24, g_files_status,
                      C_ORANGE, 1u, win->w - 116);
    } else if (g_files_count > rows) {
        draw_text_max(win->x + 104, win->y + win->h - 24, "wheel to scroll",
                      C_TEXT_DIM, 1u, win->w - 116);
    }
}

static void draw_settings_body(struct window *win)
{
    const int x = win->x + 16;
    int y = win->y + TITLE_H + 12;
    char buf[48], num[24];

    draw_text(x, y, "System Settings", 0xFFFFFFu, 1u);
    y += 26;
    u32_to_str(num, fb_width()); scopy(buf, "Resolution: ", sizeof(buf));
    sappend(buf, num, sizeof(buf)); sappend(buf, " x ", sizeof(buf));
    u32_to_str(num, fb_height()); sappend(buf, num, sizeof(buf));
    draw_text_max(x, y, buf, C_TEXT, 1u, win->w - 32);
    y += 22;
    clock_text(buf, 1);
    draw_text_max(x, y, buf, C_TEXT_DIM, 1u, win->w - 32);
    y += 22;
    u32_to_str(num, (uint32_t)pit_get_uptime_seconds());
    scopy(buf, "Uptime: ", sizeof(buf)); sappend(buf, num, sizeof(buf));
    sappend(buf, " s", sizeof(buf));
    draw_text(x, y, buf, C_TEXT_DIM, 1u);
    y += 22;
    draw_text_max(x, y, "Renderer: fb + back buffer", C_TEXT_DIM, 1u, win->w - 32);
    y += 22;
    draw_text_max(x, y, "Input: PS/2 keyboard + mouse", C_TEXT_DIM, 1u, win->w - 32);
}

static void draw_about_body(struct window *win)
{
    const int cx = win->x + win->w / 2;
    fill_circle(cx, win->y + TITLE_H + 38, 22, 0x68B7E8u);
    draw_text_center(cx, win->y + TITLE_H + 30, "zh", 0x0E1A26u, 1u);
    draw_text_center(cx, win->y + TITLE_H + 68, ZH_OS_VERSION_TEXT, 0xFFFFFFu, 1u);
    draw_text_center(cx, win->y + TITLE_H + 92, "A self-made operating system", C_TEXT_DIM, 1u);
    draw_text_center(cx, win->y + TITLE_H + 112, "x86_64 | M52 desktop 2.0", C_TEXT_DIM, 1u);
}

static void draw_window(int app)
{
    struct window *win = &g_win[app];
    if (!win->open || win->minimized || win->ws != g_ws) return;

    fill_round_rect(win->x - 3, win->y - 3, win->w + 6, win->h + 6, 14, 0x0A0B0Fu);
    fill_round_rect(win->x + 5, win->y + 6, win->w, win->h, 12, 0x0A0B0Fu);
    fill_round_rect(win->x, win->y, win->w, win->h, 12, C_WIN_BG);
    fill_round_rect(win->x, win->y, win->w, TITLE_H, 12,
                    (g_focus == app) ? C_TITLE : C_TITLE_OFF);

    draw_app_icon(app, win->x + 9, win->y + 8, 18, 0);
    draw_text_max(win->x + 33, win->y + 9, win->title, C_TITLE_TXT, 1u, win->w - 110);

    const int bx = win->x + win->w - 22;
    const int by = win->y + 17;
    fill_circle(bx, by, 8, C_RED);
    draw_text(bx - 3, by - 8, "x", 0xFFFFFFu, 1u);
    fill_circle(bx - 24, by, 8, 0x4A4E59u);
    fb_draw_rect(bx - 28, by - 4, 9u, 9u, 0xD8DEE9u);
    fill_circle(bx - 48, by, 8, 0x4A4E59u);
    fb_fill_rect(bx - 53, by - 1, 10u, 2u, 0xD8DEE9u);

    if (app == APP_TERMINAL) draw_terminal_body(win);
    else if (app == APP_FILES) draw_files_body(win);
    else if (app == APP_BROWSER) draw_browser_body(win);
    else if (app == APP_EDGE) edge_draw(win);
    else if (app == APP_SETTINGS) draw_settings_body(win);
    else draw_about_body(win);
}

static void draw_dock(void)
{
    const int w = (int)fb_width();
    const int h = (int)fb_height();
    g_dock_icon = (w < 760) ? 40 : 44;
    g_dock_gap = (w < 760) ? 10 : 12;
    g_dock_w = APP_COUNT * g_dock_icon + (APP_COUNT + 1) * g_dock_gap;
    g_dock_x = (w - g_dock_w) / 2;
    g_dock_y = h - DOCK_H + 8;

    fill_round_rect(g_dock_x, g_dock_y, g_dock_w, 52, g_dock_icon / 4, C_DOCK);
    fb_draw_rect(g_dock_x, g_dock_y, (uint32_t)g_dock_w, 52u, C_DOCK_EDGE);
    for (int i = 0; i < APP_COUNT; ++i) {
        const int ix = g_dock_x + g_dock_gap + i * (g_dock_icon + g_dock_gap);
        const int iy = g_dock_y + (52 - g_dock_icon) / 2;
        draw_app_icon(i, ix, iy, g_dock_icon, 0);
        if (g_win[i].open) fill_circle(ix + g_dock_icon / 2, g_dock_y + 50, 2, C_GREEN);
    }
}

static void draw_overview(void)
{
    const int w = (int)fb_width();
    const int h = (int)fb_height();
    fb_fill_rect(0, TOPBAR_H, (uint32_t)w, (uint32_t)(h - TOPBAR_H), 0x101119u);
    draw_text_center(w / 2, TOPBAR_H + 24, "Applications", 0xFFFFFFu, 2u);

    g_tile_w = (w < 760) ? 130 : 150;
    g_tile_h = (w < 760) ? 108 : 120;
    g_tile_gap = 20;
    const int cols = 3;
    const int grid_w = cols * g_tile_w + (cols - 1) * g_tile_gap;
    const int grid_h = 2 * g_tile_h + g_tile_gap;
    g_tile_x = (w - grid_w) / 2;
    g_tile_y = TOPBAR_H + 76 + imax(0, (h - TOPBAR_H - 76 - grid_h) / 4);
    static const char *const names[APP_COUNT] = {
        "Terminal", "Files", "Settings", "About", "Browser", "Edge"
    };
    for (int i = 0; i < APP_COUNT; ++i) {
        const int tx = g_tile_x + (i % cols) * (g_tile_w + g_tile_gap);
        const int ty = g_tile_y + (i / cols) * (g_tile_h + g_tile_gap);
        fill_round_rect(tx, ty, g_tile_w, g_tile_h, 12, C_TILE);
        draw_app_icon(i, tx + (g_tile_w - 56) / 2, ty + 14, 56, 1);
        draw_text_center(tx + g_tile_w / 2, ty + g_tile_h - 26, names[i], C_TEXT, 1u);
    }
}

static void draw_scene(void)
{
    draw_wallpaper();
    if (g_overview) {
        draw_overview();
    } else {
        int order[APP_COUNT], count = 0;
        for (int i = 0; i < APP_COUNT; ++i) {
            if (g_win[i].open && !g_win[i].minimized && g_win[i].ws == g_ws) {
                order[count++] = i;
            }
        }
        for (int i = 1; i < count; ++i) {
            const int key = order[i];
            int j = i - 1;
            while (j >= 0 && g_win[order[j]].z > g_win[key].z) {
                order[j + 1] = order[j];
                --j;
            }
            order[j + 1] = key;
        }
        for (int i = 0; i < count; ++i) draw_window(order[i]);
        draw_dock();
    }
    draw_topbar();
    draw_popover();
}

static void present_scene(void)
{
    cursor_hide();
    const int back = fb_back_begin();
    draw_scene();
    if (back) {
        fb_back_end();
        fb_back_present_all();
    } else {
        fb_back_end();
    }
    cursor_draw(g_cur_x < 0 ? 0 : g_cur_x, g_cur_y < 0 ? 0 : g_cur_y);
}

/* ---------------------------------------------------------------- *
 * 窗口管理
 * ---------------------------------------------------------------- */

static void default_rect(int app, int *x, int *y, int *w, int *h)
{
    const int sw = (int)fb_width();
    const int sh = (int)fb_height();
    if (app == APP_TERMINAL) {
        *w = imin(460, sw - 32); *h = imin(360, sh - TOPBAR_H - 80);
    } else if (app == APP_FILES) {
        *w = imin(430, sw - 32); *h = imin(250, sh - TOPBAR_H - 80);
    } else if (app == APP_SETTINGS) {
        *w = imin(400, sw - 32); *h = imin(230, sh - TOPBAR_H - 80);
    } else if (app == APP_BROWSER) {
        *w = imin(620, sw - 32); *h = imin(420, sh - TOPBAR_H - 80);
    } else if (app == APP_EDGE) {
        *w = imin(700, sw - 16);
        *h = sh - TOPBAR_H - DOCK_H - 12;
        if (*h > 560) *h = 560;
        if (*h < 220) *h = sh - TOPBAR_H - 12;
        *x = (sw - *w) / 2;
        *y = TOPBAR_H + 8;
        return;
    } else {
        *w = imin(340, sw - 32); *h = imin(200, sh - TOPBAR_H - 80);
    }
    if (*w < 260) *w = sw - 32;
    *x = (sw - *w) / 2;
    *y = TOPBAR_H + 42 + app * 14;
    if (*y + *h > sh - 4) *y = sh - 4 - *h;
    if (*y < TOPBAR_H) *y = TOPBAR_H;
}

static int usable_bottom(void) { return (int)fb_height() - 4; }

static void raise_app(int app)
{
    if (app == APP_BROWSER) brow_init();
    if (!g_win[app].open) {
        default_rect(app, &g_win[app].x, &g_win[app].y,
                     &g_win[app].w, &g_win[app].h);
        g_win[app].ws = g_ws;
        g_win[app].maximized = 0;
    } else if (g_win[app].ws != g_ws) {
        g_ws = g_win[app].ws;
    }
    g_win[app].open = 1;
    g_win[app].minimized = 0;
    g_win[app].z = ++g_z;
    g_focus = app;
    g_overview = 0;
    g_pop = POP_NONE;
    if (app == APP_EDGE) {
        g_edge_motion_x = -1;
        g_edge_motion_y = -1;
        edge_connect_now();
    }
    g_dirty = 1;
}

static int top_app(void)
{
    int best = -1;
    for (int i = 0; i < APP_COUNT; ++i) {
        if (g_win[i].open && !g_win[i].minimized && g_win[i].ws == g_ws &&
            (best < 0 || g_win[i].z > g_win[best].z)) {
            best = i;
        }
    }
    return best;
}

static void close_app(int app)
{
    g_win[app].open = 0;
    g_win[app].minimized = 0;
    if (g_focus == app) g_focus = top_app();
    g_dirty = 1;
}

static void toggle_max(int app)
{
    struct window *w = &g_win[app];
    if (!w->maximized) {
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
        w->x = 0; w->y = TOPBAR_H;
        w->w = (int)fb_width(); w->h = usable_bottom() - TOPBAR_H;
        w->maximized = 1;
    } else {
        w->x = w->rx; w->y = w->ry; w->w = w->rw; w->h = w->rh;
        w->maximized = 0;
    }
    g_dirty = 1;
}

static void cycle_focus(void)
{
    int order[APP_COUNT], count = 0;
    for (int i = 0; i < APP_COUNT; ++i) {
        if (g_win[i].open && !g_win[i].minimized && g_win[i].ws == g_ws) order[count++] = i;
    }
    if (count == 0) return;
    int cur = -1;
    for (int i = 0; i < count; ++i) if (order[i] == g_focus) cur = i;
    const int next = (cur + 1) % count;
    g_focus = order[next];
    g_win[g_focus].z = ++g_z;
    g_dirty = 1;
}

static void switch_ws(int ws)
{
    if (ws < 0 || ws >= WS_COUNT || ws == g_ws) return;
    g_ws = ws;
    g_focus = top_app();
    g_pop = POP_NONE;
    g_dirty = 1;
}

static int dock_hit(int x, int y)
{
    if (y < g_dock_y || y >= g_dock_y + 52) return -1;
    for (int i = 0; i < APP_COUNT; ++i) {
        const int ix = g_dock_x + g_dock_gap + i * (g_dock_icon + g_dock_gap);
        if (x >= ix && x < ix + g_dock_icon) return i;
    }
    return -1;
}

static int overview_hit(int x, int y)
{
    for (int i = 0; i < APP_COUNT; ++i) {
        const int tx = g_tile_x + (i % 3) * (g_tile_w + g_tile_gap);
        const int ty = g_tile_y + (i / 3) * (g_tile_h + g_tile_gap);
        if (in_rect(x, y, tx, ty, g_tile_w, g_tile_h)) return i;
    }
    return -1;
}

static int find_window_at(int x, int y)
{
    int best = -1;
    for (int i = 0; i < APP_COUNT; ++i) {
        struct window *w = &g_win[i];
        if (!w->open || w->minimized || w->ws != g_ws) continue;
        if (in_rect(x, y, w->x - 8, w->y - 8, w->w + 16, w->h + 16)) {
            if (best < 0 || w->z > g_win[best].z) best = i;
        }
    }
    return best;
}

/* ---------------------------------------------------------------- *
 * 输入
 * ---------------------------------------------------------------- */

static void click_popover(int x, int y)
{
    int px, py, pw, ph;
    pop_rect(&px, &py, &pw, &ph);
    if (!in_rect(x, y, px, py, pw, ph)) {
        g_pop = POP_NONE;
        g_dirty = 1;
        return;
    }
    if (g_pop == POP_QUICK) {
        const int tx0 = px + 14, ty0 = py + 36;
        const int tw = 120, th = 60, gap = 12;
        for (int i = 0; i < 4; ++i) {
            const int tx = tx0 + (i % 2) * (tw + gap);
            const int ty = ty0 + (i / 2) * (th + gap);
            if (in_rect(x, y, tx, ty, tw, th)) {
                if (i == 0) g_wifi = !g_wifi;
                else if (i == 1) g_sound = !g_sound;
                else if (i == 2) g_night = !g_night;
                g_dirty = 1;
                return;
            }
        }
    } else if (g_pop == POP_NOTIF && y > py + 170) {
        g_notif_count = 0;
        g_dirty = 1;
    }
}

static void handle_mouse_down(int x, int y)
{
    const uint32_t tick = (uint32_t)pit_ticks;

    if (g_pop != POP_NONE) { click_popover(x, y); return; }

    if (y < TOPBAR_H) {
        if (x < 100) g_overview = !g_overview;
        else if (x < 150) switch_ws((g_ws + 1) % WS_COUNT);
        else if (x >= g_clock_x0 && x <= g_clock_x1)
            g_pop = (g_pop == POP_CALENDAR) ? POP_NONE : POP_CALENDAR;
        else if (x >= g_bell_x0 && x <= g_bell_x1)
            g_pop = (g_pop == POP_NOTIF) ? POP_NONE : POP_NOTIF;
        else if (x >= g_quick_x0)
            g_pop = (g_pop == POP_QUICK) ? POP_NONE : POP_QUICK;
        g_dirty = 1;
        return;
    }

    if (g_overview) {
        const int app = overview_hit(x, y);
        if (app >= 0) raise_app(app);
        return;
    }

    const int dock = dock_hit(x, y);
    if (dock >= 0) { raise_app(dock); return; }

    const int app = find_window_at(x, y);
    if (app < 0) {
        g_focus = -1;
        g_dirty = 1;
        return;
    }
    struct window *w = &g_win[app];
    const int bx = w->x + w->w - 22;
    const int by = w->y + 17;
    if (in_rect(x, y, bx - 8, by - 8, 16, 16)) { close_app(app); return; }
    if (in_rect(x, y, bx - 32, by - 8, 16, 16)) { toggle_max(app); return; }
    if (in_rect(x, y, bx - 56, by - 8, 16, 16)) {
        w->minimized = 1;
        g_focus = top_app();
        g_dirty = 1;
        return;
    }

    raise_app(app);

    if (app == APP_BROWSER && y >= w->y + TITLE_H) {
        browser_click(x, y);
        return;
    }
    if (app == APP_EDGE && y >= w->y + TITLE_H) {
        edge_click(x, y);
        return;
    }

    if (!w->maximized) {
        const int edge = 6;
        int edges = 0;
        if (x < w->x + edge) edges |= 1;
        if (x >= w->x + w->w - edge) edges |= 2;
        if (y < w->y + edge) edges |= 4;
        if (y >= w->y + w->h - edge) edges |= 8;
        if (edges != 0 && y >= w->y + TITLE_H) {
            g_drag_mode = DRAG_RESIZE;
            g_drag_app = app;
            g_resize_edges = edges;
            g_drag_dx = x;
            g_drag_dy = y;
            return;
        }
    }

    if (y < w->y + TITLE_H) {
        if (g_last_click_app == app && tick - g_last_click_tick < 40u) {
            toggle_max(app);
            g_last_click_app = -1;
            return;
        }
        g_last_click_app = app;
        g_last_click_tick = tick;
        if (!w->maximized) {
            g_drag_mode = DRAG_MOVE;
            g_drag_app = app;
            g_drag_dx = x - w->x;
            g_drag_dy = y - w->y;
        }
        return;
    }

    if (app == APP_FILES) {
        if (x < w->x + 96 && y >= w->y + TITLE_H + 4) {
            static const char *const side[4] = {"/home", "/", "/bin", "/root"};
            const int idx = (y - (w->y + TITLE_H + 4)) / 20;
            if (idx >= 0 && idx < 4) {
                files_load(side[idx]);
                return;
            }
        }
        for (int i = 0; i < g_files_count; ++i) {
            if (g_files_row_ys[i] >= 0 &&
                in_rect(x, y, w->x + 100, g_files_row_ys[i], w->w - 106, 22)) {
                files_open_entry(i);
                return;
            }
        }
    }
}

static void drag_move(int x, int y)
{
    struct window *w = &g_win[g_drag_app];
    if (g_drag_mode == DRAG_MOVE) {
        w->x = x - g_drag_dx;
        w->y = y - g_drag_dy;
        w->x = imax(-w->w + 60, imin(w->x, (int)fb_width() - 60));
        w->y = imax(TOPBAR_H, imin(w->y, usable_bottom() - 40));
    } else if (g_drag_mode == DRAG_RESIZE) {
        const int minw = 240, minh = 150;
        if (g_resize_edges & 1) {
            const int nx = imin(x, w->x + w->w - minw);
            w->w += w->x - nx;
            w->x = nx;
        }
        if (g_resize_edges & 2) w->w = imax(minw, x - w->x);
        if (g_resize_edges & 4) {
            const int ny = imin(y, w->y + w->h - minh);
            w->h += w->y - ny;
            w->y = imax(TOPBAR_H, ny);
        }
        if (g_resize_edges & 8) w->h = imax(minh, y - w->y);
        if (w->x + w->w > (int)fb_width()) w->w = (int)fb_width() - w->x;
        if (w->y + w->h > usable_bottom()) w->h = usable_bottom() - w->y;
    }
    g_dirty = 1;
}

static void key_input(char ch)
{
    if (keyboard_ctrl_down() && ch >= '1' && ch <= '6') {
        raise_app((int)(ch - '1'));
        return;
    }
    if (keyboard_ctrl_down() && (ch == 'o' || ch == 'O')) {
        g_overview = !g_overview;
        g_dirty = 1;
        return;
    }
    if (g_win[APP_EDGE].open && !g_win[APP_EDGE].minimized &&
        g_focus == APP_EDGE && g_win[APP_EDGE].ws == g_ws) {
        edge_key_char(ch);
        return;
    }
    if (g_win[APP_BROWSER].open && !g_win[APP_BROWSER].minimized &&
        g_focus == APP_BROWSER && g_win[APP_BROWSER].ws == g_ws) {
        browser_key(ch);
        return;
    }
    if (g_win[APP_TERMINAL].open && !g_win[APP_TERMINAL].minimized &&
        g_focus == APP_TERMINAL && g_win[APP_TERMINAL].ws == g_ws) {
        if (ch == '\b') {
            if (g_term_inlen > 0) {
                --g_term_inlen;
                g_term_input[g_term_inlen] = '\0';
                g_dirty = 1;
            }
            return;
        }
        if (ch == '\n') { term_exec(); return; }
        if (ch >= 32 && ch <= 126 && g_term_inlen < TERM_INPUT_MAX) {
            g_term_input[g_term_inlen++] = ch;
            g_term_input[g_term_inlen] = '\0';
            g_dirty = 1;
        }
        return;
    }
    if (ch == 'o' || ch == 'O') {
        g_overview = !g_overview;
        g_dirty = 1;
    } else if (ch >= '1' && ch <= '6') {
        raise_app((int)(ch - '1'));
    } else if (ch == '[') {
        switch_ws(g_ws == 0 ? 0 : g_ws - 1);
    } else if (ch == ']') {
        switch_ws((g_ws + 1) % WS_COUNT);
    } else if (ch == 'n' || ch == 'N') {
        g_pop = POP_NOTIF;
        g_dirty = 1;
    }
}

/* ---------------------------------------------------------------- *
 * 主循环
 * ---------------------------------------------------------------- */

void desktop_run(void)
{
    uint8_t prev_buttons = 0u;
    int last_x = 0, last_y = 0, last_minute = -1;
    int last_cursor_x = -1, last_cursor_y = -1;

    for (int i = 0; i < APP_COUNT; ++i) {
        g_win[i].open = 0;
        g_win[i].minimized = 0;
        g_win[i].maximized = 0;
        g_win[i].z = 0;
        g_win[i].ws = 0;
    }
    g_win[APP_TERMINAL].title = "Terminal";
    g_win[APP_FILES].title = "Files";
    g_win[APP_SETTINGS].title = "Settings";
    g_win[APP_ABOUT].title = "About";
    g_win[APP_BROWSER].title = "Browser";
    g_win[APP_EDGE].title = "Edge (Remote)";

    g_z = 0;
    g_focus = -1;
    g_overview = 0;
    g_ws = 0;
    g_pop = POP_NONE;
    g_dirty = 1;
    files_load("/");

    fb_pointer_set_gui(1);
    fb_pointer_set_enabled(0);
    fb_clear(VGA_LIGHT_GREY, VGA_BLACK);
    g_cur_x = (int)fb_width() / 2 - CUR_W / 2;
    g_cur_y = (int)fb_height() / 2 - CUR_H / 2;
    term_init();
    raise_app(APP_TERMINAL);

    for (;;) {
        int x = 0, y = 0;
        uint8_t buttons = 0u;
        uint8_t key;
        int32_t wheel;

        mouse_state(&x, &y, &buttons);
        wheel = mouse_wheel_take();
        if (wheel != 0 && g_focus == APP_FILES && g_win[APP_FILES].open &&
            !g_win[APP_FILES].minimized && g_win[APP_FILES].ws == g_ws) {
            int max_top = g_files_count - g_files_visible_rows;
            if (max_top < 0) max_top = 0;
            g_files_top -= wheel;
            if (g_files_top < 0) g_files_top = 0;
            if (g_files_top > max_top) g_files_top = max_top;
            g_dirty = 1;
        }
        if (wheel != 0 && g_focus == APP_BROWSER && g_win[APP_BROWSER].open &&
            !g_win[APP_BROWSER].minimized && g_win[APP_BROWSER].ws == g_ws) {
            browser_wheel(wheel);
        }
        if (wheel != 0 && g_focus == APP_EDGE && g_win[APP_EDGE].open &&
            !g_win[APP_EDGE].minimized && g_win[APP_EDGE].ws == g_ws) {
            edge_wheel(x, y, wheel);
        }

        while (keyboard_has_special()) {
            key = keyboard_get_special();
            if (g_focus == APP_EDGE && g_win[APP_EDGE].open &&
                !g_win[APP_EDGE].minimized && g_win[APP_EDGE].ws == g_ws &&
                key != (uint8_t)KEY_ESC && key != (uint8_t)KEY_PGUP &&
                key != (uint8_t)KEY_PGDN) {
                edge_key_special(key);
                continue;
            }
            if (key == (uint8_t)KEY_PGUP) {
                switch_ws(0);
            } else if (key == (uint8_t)KEY_PGDN) {
                switch_ws(1);
            } else if (key == (uint8_t)KEY_LEFT && keyboard_ctrl_down()) {
                switch_ws(0);
            } else if (key == (uint8_t)KEY_RIGHT && keyboard_ctrl_down()) {
                switch_ws(1);
            } else if (key == (uint8_t)KEY_ESC) {
                if (g_pop != POP_NONE) {
                    g_pop = POP_NONE;
                    g_dirty = 1;
                } else if (g_overview) {
                    g_overview = 0;
                    g_dirty = 1;
                } else {
                    cursor_hide();
                    fb_back_end();
                    fb_clear(VGA_LIGHT_GREY, VGA_BLACK);
                    fb_pointer_set_gui(0);
                    fb_pointer_set_enabled(1);
                    return;
                }
            }
        }

        while (keyboard_haschar()) {
            const char ch = keyboard_getchar();
            if (ch == '\t') {
                if (g_overview) { g_overview = 0; g_dirty = 1; }
                else cycle_focus();
            } else if (ch == 27) {
                if (g_pop != POP_NONE) { g_pop = POP_NONE; g_dirty = 1; }
                else if (g_overview) { g_overview = 0; g_dirty = 1; }
            } else {
                key_input(ch);
            }
        }

        if ((buttons & 1u) != 0u && (prev_buttons & 1u) == 0u) {
            cursor_hide();
            handle_mouse_down(x, y);
            cursor_draw(x, y);
            last_cursor_x = x;
            last_cursor_y = y;
        }
        if ((buttons & 1u) == 0u && (prev_buttons & 1u) != 0u) {
            g_drag_mode = DRAG_NONE;
        }
        if (g_drag_mode != DRAG_NONE && (x != last_x || y != last_y)) {
            cursor_hide();
            drag_move(x, y);
            cursor_draw(x, y);
            last_cursor_x = x;
            last_cursor_y = y;
        } else if (x != last_cursor_x || y != last_cursor_y) {
            cursor_draw(x, y);
            last_cursor_x = x;
            last_cursor_y = y;
        }

        if (g_focus == APP_EDGE && g_win[APP_EDGE].open &&
            !g_win[APP_EDGE].minimized && g_win[APP_EDGE].ws == g_ws &&
            g_drag_mode == DRAG_NONE) {
            edge_motion(x, y);
            edge_tick();
        }

        uint32_t hh = 0, mm = 0, dd = 0, mo = 0, yy = 0;
        if (rtc_read(&hh, &mm, &dd, &mo, &yy)) {
            if ((int)mm != last_minute) {
                last_minute = (int)mm;
                g_dirty = 1;
            }
        }

        if (g_dirty) {
            present_scene();
            g_dirty = 0;
        }

        last_x = x;
        last_y = y;
        prev_buttons = buttons;
        __asm__ volatile("hlt");
    }
}

/* fb.c - M25 的线性帧缓冲文字控制台，干三件事：
 * 1) 从 Multiboot2 标签拿 framebuffer（地址、宽高、行跨距、色深）；
 * 2) 把那块物理内存映射进内核地址空间（常在 0xFD000000，超出恒等映射的 1GB）；
 * 3) 用 8x16 点阵画字：清屏、写字符、滚屏。 */

#include <stdint.h>
#include "fb.h"
#include "font8x16.h"
#include "mtrr.h"
#include "../kernel/paging.h"

/* [ADD] M34：帧缓冲实际拿到的 WC 覆盖字节数（0 = MTRR 没插上，仍是 UC） */
static uint64_t g_wc_bytes = 0ull;

/* Multiboot2 标签类型 */
#define MB2_TAG_END        0u
#define MB2_TAG_FRAMEBUFFER 8u

/* framebuffer 标签里的 framebuffer_type */
#define MB2_FB_TYPE_RGB    1u

static int      g_active = 0;
static uint32_t g_phys = 0u;      /* 硬件给的线性地址 */
static uint8_t *g_base = 0;       /* 映射后可写的指针 */
static uint32_t g_w = 0u, g_h = 0u, g_pitch = 0u, g_bpp = 0u;

/* [ADD] M52：桌面合成器的后台缓冲。只在 32bpp 且不超过 1920x1080 时启用；
 * 8.3MB 放在 .bss，不进 ISO 镜像，也不会占 2MB 内核堆。 */
#define FB_BACK_MAX_W 1920u
#define FB_BACK_MAX_H 1080u
static uint32_t g_back[FB_BACK_MAX_W * FB_BACK_MAX_H];
static int g_back_on;
static uint32_t get_pixel(uint32_t x, uint32_t y);
static uint32_t g_cols = 0u, g_rows = 0u;
static uint32_t g_cx = 0u, g_cy = 0u;
static uint32_t g_fg = 0xC8C8C8u, g_bg = 0x000000u;

/* [ADD] M34：字体缩放倍数。真机 2880x1800 面板上 res 用不了（没有 Bochs dispi），
 * 想让字变大只能把 8x16 字模按 NxN 像素块画出来。格子变成 8N x 16N，行列数按新格子重算，
 * 逻辑上等于把分辨率降 N 倍。 */
static uint32_t g_scale = 1u;

static uint32_t cell_w(void) { return FONT_W * g_scale; }
static uint32_t cell_h(void) { return FONT_H * g_scale; }

/* [ADD] M26：整屏字符缓冲。为什么必须有：换分辨率以前是直接往帧缓冲画像素，屏上的字
 * 就是像素本身，一换模式旧显存内容作废，上一屏的字再也找不回来，所以 res 只能清屏。
 * Linux 的 fbcon 能重绘，是因为它上面还有一层 vc（virtual console）存着字符。
 * 这里存的就是那一层：每格记字符加前景/背景调色板号，各 1 字节，不存 RGB，省空间，
 * 换色时也不会失真。480x160 是上限（3840x2160 的 8x16 网格正好这么密），实际只用看得见的
 * g_rows / g_cols。
 */
#define FB_BUF_COLS 480u   /* [ADD] M29：真机 2880x1800 = 360x112，留到 3840x2160 */
#define FB_BUF_ROWS 160u

struct fb_cell {
    uint8_t ch;
    uint8_t fg;
    uint8_t bg;
    uint8_t pad;
};

static struct fb_cell g_buf[FB_BUF_ROWS][FB_BUF_COLS];
static uint8_t g_fg_idx = 7u, g_bg_idx = 0u;
/* 已经用到的行数（= 光标所在行 + 1）。换模式时只搬这几行，免得把成片空行也搬过去、
 * 结果历史被顶到屏幕最上面、光标在屏幕最底下，中间留一大条空白。 */
static uint32_t g_used_rows = 0u;

/* [ADD] M35：滚回历史（想当鼠标滚轮用）。
 * 屏幕只有 g_rows 行，help 一打就溢出了。这里把"滚出屏幕的每一行"存进一个环形缓冲，
 * PgUp/PgDn 只是换一个起点重画，不改任何命令行为 —— 相当于终端里的 scrollback。
 * 512 行 x 480 列 x 4 字节 ≈ 0.98MB，.bss 里静态占着，不进镜像。 */
#define FB_HIST_ROWS 512u
static struct fb_cell g_hist[FB_HIST_ROWS][FB_BUF_COLS];
static uint32_t g_hist_head = 0u;    /* 下一个写入位置 */
static uint32_t g_hist_count = 0u;   /* 已存的行数（<= FB_HIST_ROWS） */
static uint32_t g_view_off = 0u;     /* 往回翻了多少行，0 = 跟随最新输出 */

static void hist_push_row(const struct fb_cell *row)
{
    uint32_t x;
    for (x = 0u; x < FB_BUF_COLS; ++x) {
        g_hist[g_hist_head][x] = row[x];
    }
    g_hist_head = (g_hist_head + 1u) % FB_HIST_ROWS;
    if (g_hist_count < FB_HIST_ROWS) {
        ++g_hist_count;
    }
}

/* idx 从最旧一行算起 */
static const struct fb_cell *hist_row(uint32_t idx)
{
    uint32_t start = (g_hist_head + FB_HIST_ROWS - g_hist_count) % FB_HIST_ROWS;
    return g_hist[(start + idx) % FB_HIST_ROWS];
}

/* VGA 16 色调色板 -> RGB888（和文本模式的观感尽量接近） */
static const uint32_t g_palette[16] = {
    0x000000u, 0x0000AAu, 0x00AA00u, 0x00AAAAu,
    0xAA0000u, 0xAA00AAu, 0xAA5500u, 0xAAAAAAu,
    0x555555u, 0x5555FFu, 0x55FF55u, 0x55FFFFu,
    0xFF5555u, 0xFF55FFu, 0xFFDD55u, 0xFFFFFFu
};

static uint32_t color_of(enum vga_color c)
{
    uint32_t i = (uint32_t)c;
    if (i > 15u) {
        i = 15u;
    }
    return g_palette[i];
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p)
{
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

/* 把 (x,y) 这一个像素写成 fg 色 */
static void put_pixel(uint32_t x, uint32_t y, uint32_t rgb)
{
    if (g_back_on) {
        if (x < g_w && y < g_h) {
            g_back[(uint64_t)y * g_w + x] = rgb & 0xFFFFFFu;
        }
        return;
    }
    uint8_t *p = g_base + (uint64_t)y * g_pitch + (uint64_t)x * (g_bpp / 8u);

    if (g_bpp == 32u) {
        /* [ADD] M34：一次 32 位写，别拆成 4 次字节写 */
        *(volatile uint32_t *)p = rgb;
    } else if (g_bpp == 24u) {
        p[0] = (uint8_t)(rgb & 0xFFu);
        p[1] = (uint8_t)((rgb >> 8) & 0xFFu);
        p[2] = (uint8_t)((rgb >> 16) & 0xFFu);
    } else if (g_bpp == 16u) {
        /* RGB565 */
        uint16_t v = (uint16_t)(((rgb >> 19) & 0x1Fu) << 11 |
                                ((rgb >> 10) & 0x3Fu) << 5 |
                                ((rgb >> 3) & 0x1Fu));
        p[0] = (uint8_t)(v & 0xFFu);
        p[1] = (uint8_t)(v >> 8);
    }
}

/* 一个矩形刷成单一颜色（缩放后一个字/一个像素块都是矩形） */
static void fill_rect(uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t rgb)
{
    uint32_t x, y;

    if (g_bpp == 32u) {
        /* [ADD] M34：32bpp 走 32 位写 + 同色行内复用，比逐像素算指针快得多 */
        for (y = 0u; y < h; ++y) {
            volatile uint32_t *row =
                (volatile uint32_t *)(g_base + (uint64_t)(y0 + y) * g_pitch) + x0;
            for (x = 0u; x < w; ++x) {
                row[x] = rgb;
            }
        }
        return;
    }
    for (y = 0u; y < h; ++y) {
        for (x = 0u; x < w; ++x) {
            put_pixel(x0 + x, y0 + y, rgb);
        }
    }
}

/* 一个格子刷成单一颜色（滚屏/清屏用） */
static void fill_cell(uint32_t cx, uint32_t cy, uint32_t rgb)
{
    fill_rect(cx * cell_w(), cy * cell_h(), cell_w(), cell_h(), rgb);
}

static void fill_all(uint32_t rgb)
{
    uint32_t x, y;

    if (g_bpp == 32u) {
        /* [ADD] M34：整屏填充也走 32 位连续写。逐像素 put_pixel 在 2880x1800 上
         * 是 518 万次函数调用，光清一次屏就能感觉到顿一下。 */
        for (y = 0u; y < g_h; ++y) {
            volatile uint32_t *row =
                (volatile uint32_t *)(g_base + (uint64_t)y * g_pitch);
            for (x = 0u; x < g_w; ++x) {
                row[x] = rgb;
            }
        }
        return;
    }
    for (y = 0u; y < g_h; ++y) {
        for (x = 0u; x < g_w; ++x) {
            put_pixel(x, y, rgb);
        }
    }
}

/* ================== [ADD] M37：图形原语 + 软件鼠标指针 ================== */

void fb_draw_pixel(uint32_t x, uint32_t y, uint32_t rgb)
{
    if (!g_active || x >= g_w || y >= g_h) {
        return;
    }
    put_pixel(x, y, rgb);
}

int fb_back_begin(void)
{
    if (!g_active || g_bpp != 32u || g_w == 0u || g_h == 0u ||
        g_w > FB_BACK_MAX_W || g_h > FB_BACK_MAX_H) {
        g_back_on = 0;
        return 0;
    }
    g_back_on = 1;
    return 1;
}

void fb_back_end(void)
{
    g_back_on = 0;
}

void fb_back_present_all(void)
{
    uint32_t x, y;
    if (g_back_on || !g_active || g_bpp != 32u) {
        return;
    }
    for (y = 0u; y < g_h; ++y) {
        volatile uint32_t *dst = (volatile uint32_t *)(g_base + (uint64_t)y * g_pitch);
        const uint32_t *src = &g_back[(uint64_t)y * g_w];
        for (x = 0u; x < g_w; ++x) {
            dst[x] = src[x];
        }
    }
}

uint32_t fb_get_pixel(uint32_t x, uint32_t y)
{
    if (!g_active || x >= g_w || y >= g_h) {
        return 0u;
    }
    return get_pixel(x, y);
}

void fb_fill_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t rgb)
{
    int32_t x0, y0, x1, y1;

    if (!g_active) {
        return;
    }
    x0 = x < 0 ? 0 : x;
    y0 = y < 0 ? 0 : y;
    x1 = (int32_t)((uint32_t)x + w);
    y1 = (int32_t)((uint32_t)y + h);
    if (x1 > (int32_t)g_w) {
        x1 = (int32_t)g_w;
    }
    if (y1 > (int32_t)g_h) {
        y1 = (int32_t)g_h;
    }
    for (int32_t yy = y0; yy < y1; ++yy) {
        for (int32_t xx = x0; xx < x1; ++xx) {
            put_pixel((uint32_t)xx, (uint32_t)yy, rgb);
        }
    }
}

void fb_draw_line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t rgb)
{
    int32_t dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int32_t dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int32_t sx = x0 < x1 ? 1 : -1;
    int32_t sy = y0 < y1 ? 1 : -1;
    int32_t err = dx - dy;

    if (!g_active) {
        return;
    }
    for (;;) {
        fb_draw_pixel((uint32_t)x0, (uint32_t)y0, rgb);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        if ((err * 2) > -dy) {
            err -= dy;
            x0 += sx;
        }
        if ((err * 2) < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

void fb_draw_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t rgb)
{
    if (!g_active || w == 0u || h == 0u) {
        return;
    }
    fb_draw_line(x, y, (int32_t)((uint32_t)x + w - 1u), y, rgb);
    fb_draw_line(x, (int32_t)((uint32_t)y + h - 1u),
                 (int32_t)((uint32_t)x + w - 1u), (int32_t)((uint32_t)y + h - 1u), rgb);
    fb_draw_line(x, y, x, (int32_t)((uint32_t)y + h - 1u), rgb);
    fb_draw_line((int32_t)((uint32_t)x + w - 1u), y,
                 (int32_t)((uint32_t)x + w - 1u), (int32_t)((uint32_t)y + h - 1u), rgb);
}

void fb_draw_circle(int32_t cx, int32_t cy, int32_t r, uint32_t rgb)
{
    int32_t x = r;
    int32_t y = 0;
    int32_t err = 1 - r;

    if (!g_active || r <= 0) {
        return;
    }
    while (x >= y) {
        fb_draw_pixel((uint32_t)(cx + x), (uint32_t)(cy + y), rgb);
        fb_draw_pixel((uint32_t)(cx + y), (uint32_t)(cy + x), rgb);
        fb_draw_pixel((uint32_t)(cx - y), (uint32_t)(cy + x), rgb);
        fb_draw_pixel((uint32_t)(cx - x), (uint32_t)(cy + y), rgb);
        fb_draw_pixel((uint32_t)(cx - x), (uint32_t)(cy - y), rgb);
        fb_draw_pixel((uint32_t)(cx - y), (uint32_t)(cy - x), rgb);
        fb_draw_pixel((uint32_t)(cx + y), (uint32_t)(cy - x), rgb);
        fb_draw_pixel((uint32_t)(cx + x), (uint32_t)(cy - y), rgb);
        ++y;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            --x;
            err += 2 * (y - x) + 1;
        }
    }
}

/* ---- 软件鼠标指针：十字准星 + 黑白双色，先存背景再画 ---- */

#define PTR_MAX_R 24
static uint32_t g_ptr_save[(PTR_MAX_R * 2 + 5) * (PTR_MAX_R * 2 + 5)];
static int      g_ptr_enabled;
static volatile int g_ptr_on;
static volatile int g_ptr_busy;
static int g_ptr_gui;   /* [ADD] M51 */
static int32_t  g_ptr_x;
static int32_t  g_ptr_y;
static uint32_t g_ptr_n;
static int32_t  g_ptr_x0;
static int32_t  g_ptr_y0;

static void ptr_erase(void);
static void ptr_paint(void);
static void draw_cell_from(uint32_t cx, uint32_t cy, const struct fb_cell *cell);

static uint32_t get_pixel(uint32_t x, uint32_t y)
{
    if (g_back_on) {
        if (x < g_w && y < g_h) {
            return g_back[(uint64_t)y * g_w + x] & 0xFFFFFFu;
        }
        return 0u;
    }
    uint8_t *p = g_base + (uint64_t)y * g_pitch + (uint64_t)x * (g_bpp / 8u);

    if (g_bpp == 32u) {
        return *(volatile uint32_t *)p & 0xFFFFFFu;
    }
    if (g_bpp == 24u) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    }
    if (g_bpp == 16u) {
        uint16_t v = *(volatile uint16_t *)p;
        uint32_t r = (uint32_t)((v >> 11) & 0x1Fu);
        uint32_t g = (uint32_t)((v >> 5) & 0x3Fu);
        uint32_t b = (uint32_t)(v & 0x1Fu);
        r = (r << 3) | (r >> 2);
        g = (g << 2) | (g >> 4);
        b = (b << 3) | (b >> 2);
        return (r << 16) | (g << 8) | b;
    }
    return 0u;
}

static int ptr_covers_cell(uint32_t cx, uint32_t cy)
{
    int32_t x0, y0, x1, y1;

    if (!g_ptr_on) {
        return 0;
    }
    x0 = (int32_t)(cx * cell_w());
    y0 = (int32_t)(cy * cell_h());
    x1 = (int32_t)(x0 + (int32_t)cell_w());
    y1 = (int32_t)(y0 + (int32_t)cell_h());
    return !(x1 <= g_ptr_x0 || x0 >= g_ptr_x0 + (int32_t)g_ptr_n ||
             y1 <= g_ptr_y0 || y0 >= g_ptr_y0 + (int32_t)g_ptr_n);
}

static void ptr_erase(void)
{
    uint32_t cw, ch, cx, cy, cx0, cx1, cy0, cy1;

    if (!g_ptr_on || g_ptr_busy) {
        return;
    }
    g_ptr_busy = 1;
    for (uint32_t j = 0u; j < g_ptr_n; ++j) {
        for (uint32_t i = 0u; i < g_ptr_n; ++i) {
            put_pixel((uint32_t)(g_ptr_x0 + (int32_t)i),
                      (uint32_t)(g_ptr_y0 + (int32_t)j),
                      g_ptr_save[j * g_ptr_n + i]);
        }
    }
    g_ptr_on = 0;
    /* [ADD] M37：改完像素再把指针压到的字符格按缓冲重画一遍。
     * 只靠"存背景再还原"是不够的：一旦存背景的那一刻屏幕内容和字符缓冲不一致
     * （开机日志、刚滚过屏、刚换过字体倍率），还原就会把旧内容留在屏上，
     * 变成洗不掉的字形残影（就是左上角那对 `[i`）。 */
    if (!g_ptr_gui && g_ptr_n > 0u && g_rows > 0u && g_cols > 0u) {
        cw = cell_w();
        ch = cell_h();
        cx0 = (uint32_t)g_ptr_x0 / cw;
        cy0 = (uint32_t)g_ptr_y0 / ch;
        cx1 = ((uint32_t)g_ptr_x0 + g_ptr_n) / cw;
        cy1 = ((uint32_t)g_ptr_y0 + g_ptr_n) / ch;
        if (cx1 >= g_cols) {
            cx1 = g_cols - 1u;
        }
        if (cy1 >= g_rows) {
            cy1 = g_rows - 1u;
        }
        for (cy = cy0; cy <= cy1 && cy < FB_BUF_ROWS; ++cy) {
            for (cx = cx0; cx <= cx1 && cx < FB_BUF_COLS; ++cx) {
                draw_cell_from(cx, cy, &g_buf[cy][cx]);
            }
        }
    }
    g_ptr_busy = 0;
}

static void ptr_paint(void)
{
    uint32_t r, n;
    int32_t x, y;
    int32_t x0, y0;

    if (!g_active || !g_ptr_enabled || g_ptr_busy) {
        return;
    }
    if (g_ptr_on) {
        return;                        /* 已经画在屏上了：别再存一次背景，否则存的是自己 */
    }
    r = 6u * g_scale;
    if (r == 0u) {
        r = 1u;
    }
    if (r > PTR_MAX_R) {
        r = PTR_MAX_R;
    }
    x = g_ptr_x;
    y = g_ptr_y;
    if (x < (int32_t)r + 1) {
        x = (int32_t)r + 1;
    }
    if (y < (int32_t)r + 1) {
        y = (int32_t)r + 1;
    }
    if (x > (int32_t)g_w - (int32_t)r - 2) {
        x = (int32_t)g_w - (int32_t)r - 2;
    }
    if (y > (int32_t)g_h - (int32_t)r - 2) {
        y = (int32_t)g_h - (int32_t)r - 2;
    }
    if (x < 0 || y < 0) {
        return;                        /* 屏幕太小，画不下 */
    }

    n = 2u * r + 3u;
    g_ptr_n = n;
    g_ptr_x0 = x - (int32_t)r - 1;
    g_ptr_y0 = y - (int32_t)r - 1;

    g_ptr_busy = 1;
    for (uint32_t j = 0u; j < n; ++j) {
        for (uint32_t i = 0u; i < n; ++i) {
            g_ptr_save[j * n + i] =
                get_pixel((uint32_t)(g_ptr_x0 + (int32_t)i),
                          (uint32_t)(g_ptr_y0 + (int32_t)j));
        }
    }

    /* 黑色描边十字，再压一条白色细十字，任何底色上都看得见 */
    for (int32_t i = -(int32_t)r; i <= (int32_t)r; ++i) {
        put_pixel((uint32_t)(x + i), (uint32_t)(y - 1), 0x000000u);
        put_pixel((uint32_t)(x + i), (uint32_t)(y + 1), 0x000000u);
        put_pixel((uint32_t)(x + i), (uint32_t)y, 0xFFFFFFu);
        put_pixel((uint32_t)(x - 1), (uint32_t)(y + i), 0x000000u);
        put_pixel((uint32_t)(x + 1), (uint32_t)(y + i), 0x000000u);
        put_pixel((uint32_t)x, (uint32_t)(y + i), 0xFFFFFFu);
    }
    for (int32_t dy = -1; dy <= 1; ++dy) {
        for (int32_t dx = -1; dx <= 1; ++dx) {
            put_pixel((uint32_t)(x + dx), (uint32_t)(y + dy), 0xFFFFFFu);
        }
    }
    g_ptr_on = 1;
    g_ptr_busy = 0;
}

void fb_pointer_set_gui(int on)
{
    g_ptr_gui = on ? 1 : 0;
}

void fb_pointer_move_to(int32_t x, int32_t y)
{
    if (!g_active) {
        return;
    }
    ptr_erase();
    g_ptr_x = x;
    g_ptr_y = y;
    ptr_paint();
}

void fb_pointer_set_enabled(int on)
{
    if (!g_active) {
        return;
    }
    if (on) {
        g_ptr_enabled = 1;
        ptr_paint();
    } else {
        ptr_erase();
        g_ptr_enabled = 0;
    }
}

int fb_pointer_enabled(void)
{
    return g_ptr_enabled;
}

int fb_pointer_pos(int32_t *x, int32_t *y)
{
    if (x != 0) {
        *x = g_ptr_x;
    }
    if (y != 0) {
        *y = g_ptr_y;
    }
    return g_ptr_on;
}

/* [ADD] M26：字符缓冲的四个基本动作 */

/* 缓冲里清掉所有可见格子（不动显存，显存由调用方 fill_all） */
static void buf_clear(void)
{
    uint32_t x, y;
    for (y = 0u; y < g_rows && y < FB_BUF_ROWS; ++y) {
        for (x = 0u; x < g_cols && x < FB_BUF_COLS; ++x) {
            g_buf[y][x].ch = ' ';
            g_buf[y][x].fg = g_fg_idx;
            g_buf[y][x].bg = g_bg_idx;
        }
    }
}

/* 往缓冲的一个格子里记一个字符 */
static void buf_put(uint32_t cx, uint32_t cy, char ch)
{
    if (cx >= FB_BUF_COLS || cy >= FB_BUF_ROWS) {
        return;
    }
    g_buf[cy][cx].ch = (uint8_t)ch;
    g_buf[cy][cx].fg = g_fg_idx;
    g_buf[cy][cx].bg = g_bg_idx;
}

/* 按给定格子内容重画一个格子（这是唯一真正落像素的地方）。
 * cell 可以来自实时缓冲 g_buf，也可以来自历史环形缓冲 —— 翻页重画共用这一条路径。 */
static void draw_cell_from(uint32_t cx, uint32_t cy, const struct fb_cell *cell)
{
    uint32_t fg, bg, x, y;
    uint8_t bits;
    int ptr_hit;

    if (cx >= FB_BUF_COLS || cy >= FB_BUF_ROWS) {
        return;
    }
    ptr_hit = ptr_covers_cell(cx, cy);
    if (ptr_hit) {
        ptr_erase();                   /* [ADD] M37：画字前把指针背景还回去 */
    }
    fg = g_palette[cell->fg > 15u ? 15u : cell->fg];
    bg = g_palette[cell->bg > 15u ? 15u : cell->bg];

    if (cell->ch < FONT_FIRST || cell->ch > FONT_LAST) {
        fill_cell(cx, cy, bg);
        if (ptr_hit) {
            ptr_paint();
        }
        return;
    }
    /* [ADD] M34：32bpp 快路径 ， 每行只算一次行指针，行内连续写；
     * 缩放时把每个字模像素展开成 g_scale 个连续字。 */
    if (g_bpp == 32u) {
        uint32_t x0 = cx * cell_w();
        for (y = 0u; y < FONT_H; ++y) {
            bits = g_font8x16[cell->ch - FONT_FIRST][y];
            if (g_scale == 1u) {
                volatile uint32_t *row =
                    (volatile uint32_t *)(g_base + (uint64_t)(cy * cell_h() + y) * g_pitch) + x0;
                for (x = 0u; x < FONT_W; ++x) {
                    row[x] = (bits & (0x80u >> x)) ? fg : bg;
                }
            } else {
                uint32_t dy, dx;
                for (dy = 0u; dy < g_scale; ++dy) {
                    volatile uint32_t *row =
                        (volatile uint32_t *)(g_base +
                            (uint64_t)(cy * cell_h() + y * g_scale + dy) * g_pitch) + x0;
                    for (x = 0u; x < FONT_W; ++x) {
                        uint32_t c = (bits & (0x80u >> x)) ? fg : bg;
                        for (dx = 0u; dx < g_scale; ++dx) {
                            row[x * g_scale + dx] = c;
                        }
                    }
                }
            }
        }
        if (ptr_hit) {
            ptr_paint();
        }
        return;
    }
    for (y = 0u; y < FONT_H; ++y) {
        bits = g_font8x16[cell->ch - FONT_FIRST][y];
        for (x = 0u; x < FONT_W; ++x) {
            /* [ADD] M34：一位字模放大成 g_scale x g_scale 的像素块 */
            fill_rect(cx * cell_w() + x * g_scale,
                      cy * cell_h() + y * g_scale,
                      g_scale, g_scale,
                      (bits & (0x80u >> x)) ? fg : bg);
        }
    }
    if (ptr_hit) {
        ptr_paint();
    }
}

static void draw_cell(uint32_t cx, uint32_t cy)
{
    if (cx >= FB_BUF_COLS || cy >= FB_BUF_ROWS) {
        return;
    }
    draw_cell_from(cx, cy, &g_buf[cy][cx]);
}

/* 整屏按缓冲重画（换模式后靠这个把内容接回来） */
void fb_redraw(void)
{
    fb_cursor_hide();
    ptr_erase();        /* [ADD] M37 */   /* [ADD] M36：重画/滚屏前先把软件光标还原，免得留下色块 */
    uint32_t x, y, idx;

    if (!g_active) {
        return;
    }
    if (g_view_off == 0u) {
        for (y = 0u; y < g_rows; ++y) {
            for (x = 0u; x < g_cols; ++x) {
                draw_cell(x, y);
            }
        }
        return;
    }
    /* 翻回历史时：屏幕第 0 行对应"总行数 - 往回翻的行数"。
     * 总行数 = 历史行数 + 当前实时屏的行数。 */
    for (y = 0u; y < g_rows; ++y) {
        idx = g_hist_count - g_view_off + y;
        if (idx < g_hist_count) {
            const struct fb_cell *row = hist_row(idx);
            for (x = 0u; x < g_cols; ++x) {
                draw_cell_from(x, y, &row[x]);
            }
        } else {
            uint32_t live = idx - g_hist_count;
            if (live < g_rows) {
                for (x = 0u; x < g_cols; ++x) {
                    draw_cell(x, y);
                }
            }
        }
    }
    ptr_paint();        /* [ADD] M37 */
}

/* 解析 Multiboot2 标签链 */
static int scan_tags(uint32_t mb2_info)
{
    const uint8_t *base = (const uint8_t *)(uintptr_t)mb2_info;
    uint32_t total = rd_u32(base);
    uint32_t off = 8u;

    if (total < 16u || total > (16u * 1024u * 1024u)) {
        return 0;
    }
    while (off + 8u <= total) {
        const uint8_t *tag = base + off;
        uint32_t type = rd_u32(tag);
        uint32_t size = rd_u32(tag + 4u);

        if (type == MB2_TAG_END || size < 8u) {
            break;
        }
        if (type == MB2_TAG_FRAMEBUFFER && size >= 32u) {
            uint64_t addr = rd_u64(tag + 8u);
            uint32_t pitch = rd_u32(tag + 16u);
            uint32_t width = rd_u32(tag + 20u);
            uint32_t height = rd_u32(tag + 24u);
            uint8_t  bpp = tag[28];
            uint8_t  fbtype = tag[29];

            if (fbtype != MB2_FB_TYPE_RGB || width == 0u || height == 0u) {
                return 0;
            }
            if (bpp != 32u && bpp != 24u && bpp != 16u) {
                return 0;
            }
            g_phys = (uint32_t)addr;
            g_pitch = pitch;
            g_w = width;
            g_h = height;
            g_bpp = bpp;
            return 1;
        }
        off += (size + 7u) & ~7u;         /* 标签按 8 字节对齐 */
    }
    return 0;
}

int fb_init(uint32_t mb2_info)
{
    if (mb2_info == 0u || !scan_tags(mb2_info)) {
        g_active = 0;
        return 0;
    }
    /* 帧缓冲常在 0xFD000000（PCI 空洞里，超过恒等映射的 1GB），必须显式映射。
     *
     * 启动一律走普通映射（不动 PAT、不动 MTRR）：真机上"改内存类型"是唯一能把
     * 整台机器搞黑屏的动作，不能放在还没打印任何信息的引导早期做。
     * 想加速，进系统后用 wc on 显式打开 —— 万一黑屏，重启就回到安全状态。 */
    if (!paging_map_2mb_range_type((uint64_t)g_phys, (uint64_t)g_pitch * g_h, 0)) {
        g_active = 0;
        return 0;
    }
    g_base = (uint8_t *)(uintptr_t)g_phys;
    g_wc_bytes = 0ull;
    /* [ADD] M34：高分屏自动放大字体。8x16 字模在 2560/2880 宽的屏上只有屏宽的
     * 1/300，实机根本看不清，所以按宽度直接给一个默认倍率，用户仍可用 fontscale 改。 */
    if (g_w >= 2400u) {
        g_scale = 3u;
    } else if (g_w >= 1500u) {
        g_scale = 2u;
    } else {
        g_scale = 1u;
    }
    g_cols = g_w / cell_w();
    g_rows = g_h / cell_h();
    if (g_cols == 0u || g_rows == 0u) {
        g_active = 0;
        return 0;
    }
    g_cx = 0u;
    g_cy = 0u;
    /* [ADD] M37：指针默认位置放屏幕正中。以前这里是 0，ptr_paint() 会把准星夹到
     * 左上角 (r+1, r+1) 上，正好压在第 0 行的文字上：存下来的"背景"是开机日志，
     * 之后滚屏/重画时又把它写回去，屏幕左上角就留下两个洗不掉的字形。 */
    g_ptr_x = (int32_t)(g_w / 2u);
    g_ptr_y = (int32_t)(g_h / 2u);
    g_ptr_on = 0;
    g_active = 1;
    g_fg_idx = 7u;
    g_bg_idx = 0u;
    buf_clear();
    fill_all(g_bg);
    return 1;
}

int fb_active(void)          { return g_active; }
uint32_t fb_width(void)      { return g_w; }
uint32_t fb_height(void)     { return g_h; }
uint32_t fb_bpp(void)        { return g_bpp; }
uint32_t fb_pitch(void)      { return g_pitch; }
uint32_t fb_cols(void)       { return g_cols; }
uint32_t fb_rows(void)       { return g_rows; }

void fb_clear(enum vga_color fg, enum vga_color bg)
{
    g_fg = color_of(fg);
    g_bg = color_of(bg);
    g_fg_idx = (uint8_t)fg;
    g_bg_idx = (uint8_t)bg;
    g_cx = 0u;
    g_cy = 0u;
    g_used_rows = 0u;
    g_hist_head = 0u;
    g_hist_count = 0u;
    g_view_off = 0u;
    buf_clear();
    fill_all(g_bg);
}

void fb_scroll(void)
{
    fb_cursor_hide();   /* [ADD] M36：重画/滚屏前先把软件光标还原，免得留下色块 */
    uint32_t x, y;

    /* [ADD] M35：先把"要滚出去的那一行"存进历史环形缓冲，再上滚屏幕。 */
    hist_push_row(g_buf[0]);

    /* [ADD] M34：滚屏不再"读显存 -> 搬 -> 写显存"。
     *
     * 原来每换一行都要把整屏（2880x1800x32 约 20MB）从显存读出来再写回去，
     * 而显存的读在任何内存类型下都不走缓存（WC 只合并写，不加速读），
     * UC 下更是一次 8 字节一笔总线事务，20MB 读 + 20MB 写，于是 help 一行一行蹦。
     *
     * 屏幕上显示的内容我们手里本来就有一份（g_buf 字符缓冲），所以直接把它上滚一行、
     * 再按缓冲整屏重画：变成纯写、零显存读，流量直接砍掉一半以上，
     * 而且不管 WC 有没有装上都快。 */
    for (y = 0u; y + 1u < g_rows; ++y) {
        for (x = 0u; x < g_cols; ++x) {
            g_buf[y][x] = g_buf[y + 1u][x];
        }
    }
    for (x = 0u; x < g_cols; ++x) {
        g_buf[g_rows - 1u][x].ch = ' ';
        g_buf[g_rows - 1u][x].fg = g_fg_idx;
        g_buf[g_rows - 1u][x].bg = g_bg_idx;
    }
    fb_redraw();
    g_cy = g_rows - 1u;
    g_used_rows = g_rows;
}

void fb_putchar(char c, enum vga_color fg, enum vga_color bg)
{
    fb_cursor_hide();   /* [ADD] M36：写字符前先把软件光标还原 */

    /* 正在往回翻历史时又来了新输出：回到最新（不然用户以为命令没反应） */
    if (g_view_off != 0u) {
        g_view_off = 0u;
        fb_redraw();
    }
    g_fg = color_of(fg);
    g_bg = color_of(bg);
    g_fg_idx = (uint8_t)fg;
    g_bg_idx = (uint8_t)bg;

    if (c == '\n') {
        g_cx = 0u;
        ++g_cy;
    } else if (c == '\r') {
        g_cx = 0u;
    } else if (c == '\t') {
        g_cx = (g_cx + 8u) & ~7u;
        if (g_cx >= g_cols) {
            g_cx = 0u;
            ++g_cy;
        }
    } else if (c == '\b') {
        if (g_cx > 0u) {
            --g_cx;
        }
        buf_put(g_cx, g_cy, ' ');
        draw_cell(g_cx, g_cy);
    } else if ((uint32_t)c >= FONT_FIRST && (uint32_t)c <= FONT_LAST) {
        buf_put(g_cx, g_cy, c);
        draw_cell(g_cx, g_cy);
        ++g_cx;
        if (g_cx >= g_cols) {
            g_cx = 0u;
            ++g_cy;
        }
    }
    if (g_cy >= g_rows) {
        fb_scroll();
    }
    if (g_cy < g_rows && g_cy + 1u > g_used_rows) {
        g_used_rows = g_cy + 1u;
    }
    fb_cursor_show();   /* [ADD] M36 */
}

/* [ADD] M36：行内编辑用。只移动字符光标，不擦任何格子（'\b' 会擦，不能拿来当移动用）。
 * 只在当前行内左右移动；dx 为负往左、为正往右，越界就夹住。 */
void fb_move_cursor(int32_t dx)
{
    int32_t x;

    if (!g_active) {
        return;
    }
    fb_cursor_hide();   /* [CHG] 移动前先擦掉旧光标，不然会留下一条旧下划线 */
    x = (int32_t)g_cx + dx;
    if (x < 0) {
        x = 0;
    }
    if (x >= (int32_t)g_cols) {
        x = (int32_t)g_cols - 1;
    }
    g_cx = (uint32_t)x;
}

/* [ADD] M36：软件光标。帧缓冲没有硬件文字光标，行内编辑时看不见插入点，
 * 这里把"光标所在的那一格"用前后景对调的方式画成一个实心块，移动前先还原。 */
static int g_cur_drawn;
static uint32_t g_cur_cx;
static uint32_t g_cur_cy;

void fb_cursor_hide(void)
{
    if (!g_active || !g_cur_drawn) {
        return;
    }
    g_cur_drawn = 0;
    if (g_cur_cx < FB_BUF_COLS && g_cur_cy < FB_BUF_ROWS) {
        draw_cell_from(g_cur_cx, g_cur_cy, &g_buf[g_cur_cy][g_cur_cx]);
    }
}

void fb_cursor_show(void)
{
    struct fb_cell cell;
    uint32_t bar_h;
    uint32_t x0;
    uint32_t y0;
    uint8_t color;

    if (!g_active || g_cx >= FB_BUF_COLS || g_cy >= FB_BUF_ROWS) {
        return;
    }
    fb_cursor_hide();
    cell = g_buf[g_cy][g_cx];
    /* [CHG] 光标改成"格子底部一条下划线"，不再整格反色。
     * 整格反色会把光标所在的那个字符整个盖住，图形模式（尤其真机 2880x1800
     * fontscale 3）下按 <- -> 或 Del 时看不出光标在哪、也看不出字符动没动，
     * 很容易被当成"键没反应"。 */
    bar_h = 2u * (g_scale != 0u ? (uint32_t)g_scale : 1u);
    if (bar_h > cell_h()) {
        bar_h = cell_h();
    }
    color = cell.fg;
    if (color == cell.bg) {
        color = (uint8_t)VGA_LIGHT_GREY;
    }
    x0 = g_cx * cell_w();
    y0 = (g_cy + 1u) * cell_h();
    fill_rect(x0, y0 - bar_h, cell_w(), bar_h, g_palette[color > 15u ? 15u : color]);
    g_cur_cx = g_cx;
    g_cur_cy = g_cy;
    g_cur_drawn = 1;
}

/* Shell 命令 videomode：把当前几何报出来（也是"调分辨率生效了没有"的判据） */

static void put_u32(uint32_t v)
{
    char digits[12];
    uint32_t n = 0u;

    if (v == 0u) {
        digits[n++] = '0';
    }
    while (v != 0u) {
        digits[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n != 0u) {
        vga_putchar(digits[--n], VGA_LIGHT_GREEN, VGA_BLACK);
    }
}

int cmd_videomode(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!fb_active()) {
        vga_print("text mode 80x25 (no framebuffer from GRUB)\n",
                  VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    vga_print("framebuffer ", VGA_LIGHT_CYAN, VGA_BLACK); put_u32(fb_width());
    vga_putchar('x', VGA_LIGHT_CYAN, VGA_BLACK);          put_u32(fb_height());
    vga_print("x", VGA_LIGHT_CYAN, VGA_BLACK);            put_u32(fb_bpp());
    vga_print("  pitch ", VGA_LIGHT_CYAN, VGA_BLACK);     put_u32(fb_pitch());
    vga_print("\ntext grid ", VGA_LIGHT_CYAN, VGA_BLACK); put_u32(fb_cols());
    vga_putchar('x', VGA_LIGHT_CYAN, VGA_BLACK);          put_u32(fb_rows());
    vga_print(" cells (8x16 font)\n", VGA_LIGHT_CYAN, VGA_BLACK);
    /* [ADD] M34：一行就能看出这块帧缓冲是不是走 write-combining。
     * 0 说明固件那条 UC 的 MTRR 压着，滚屏就会很慢。 */
    vga_print("mem ", VGA_LIGHT_CYAN, VGA_BLACK);
    put_u32((uint32_t)(g_wc_bytes >> 10));
    vga_print(" of ", VGA_LIGHT_CYAN, VGA_BLACK);
    put_u32((uint32_t)(((uint64_t)g_pitch * g_h) >> 10));
    vga_print(" KB write-combining", VGA_LIGHT_CYAN, VGA_BLACK);
    if (g_wc_bytes == 0ull) {
        vga_print("  (uncached -> scrolling will be slow)", VGA_LIGHT_RED, VGA_BLACK);
    }
    vga_putchar('\n', VGA_LIGHT_CYAN, VGA_BLACK);
    return 0;
}

/* [ADD] M25 第二部分：运行时换分辨率（Bochs VBE dispi 接口）        */
/*                                                                  */
/* 为什么用这个接口：GRUB 只在启动那一刻定模式（Multiboot2 帧缓冲标签   */
/* 要嘛指定死一个模式，要嘛全交给 auto），跑起来之后想换，得自己跟显卡   */
/* 说话。x86_64 长模式下再也调不到 int 10h，QEMU 的 VGA 正好提供 Bochs  */
/* dispi 寄存器组（端口 0x1CE 索引 / 0x1CF 数据），能直接改模式。       */
/* 真机没有这套接口 -> 读 ID 不是 0xB0Cx 就直接失败，绝不乱写端口。     */

#define VBE_DISPI_INDEX_ID        0x0u
#define VBE_DISPI_INDEX_XRES      0x1u
#define VBE_DISPI_INDEX_YRES      0x2u
#define VBE_DISPI_INDEX_BPP       0x3u
#define VBE_DISPI_INDEX_ENABLE    0x4u
#define VBE_DISPI_INDEX_BANK      0x5u
#define VBE_DISPI_ENABLED         0x01u
#define VBE_DISPI_LFB_ENABLED     0x40u
#define VBE_DISPI_DISABLED        0x00u
#define VBE_DISPI_ID0             0xB0C0u

static inline void dispi_write(uint16_t index, uint16_t value)
{
    __asm__ volatile("outw %0, %1" : : "a"(index), "d"((uint16_t)0x1CE));
    __asm__ volatile("outw %0, %1" : : "a"(value), "d"((uint16_t)0x1CF));
}

static inline uint16_t dispi_read(uint16_t index)
{
    uint16_t v;
    __asm__ volatile("outw %0, %1" : : "a"(index), "d"((uint16_t)0x1CE));
    __asm__ volatile("inw %1, %0" : "=a"(v) : "d"((uint16_t)0x1CF));
    return v;
}

int fb_set_mode(uint32_t w, uint32_t h, uint32_t bpp)
{
    uint16_t id;

    if (!g_active) {
        return 0;
    }
    id = dispi_read(VBE_DISPI_INDEX_ID);
    /* 0xB0C0..0xB0C5 是 Bochs/QEMU VBE 的版本号族 */
    if (id < VBE_DISPI_ID0 || id > (VBE_DISPI_ID0 + 5u)) {
        return 0;
    }
    if (bpp != 32u && bpp != 24u && bpp != 16u) {
        return 0;
    }
    if (w == 0u || h == 0u || w > 3840u || h > 2160u) {   /* [ADD] M29：真机 2880x1800 */
        return 0;
    }

    /* [ADD] M27：先把新尺寸要用的帧缓冲映射出来，再切模式。启动时 fb_init 只按 GRUB 给的
     * 那一档建过页表（1280x800x32 约 4MB），1920x1080x32 要 1920*4*1080 约 8.3MB，不补映射就写
     * 像素的话，写到 4MB 之后立刻 #PF（error code 0x2，write + page not present），
     * 看着就是 KERNEL PANIC。paging_map_2mb_range 对映射过的 2MB 页只是覆盖重写同一项，
     * 不会重复吃 pd_pool，所以放大缩小都能反复调。 */
    if (!paging_map_2mb_range_type((uint64_t)g_phys,
                                   (uint64_t)w * (uint64_t)(bpp / 8u) * (uint64_t)h, 1)) {
        return 0;
    }

    dispi_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    dispi_write(VBE_DISPI_INDEX_XRES, (uint16_t)w);
    dispi_write(VBE_DISPI_INDEX_YRES, (uint16_t)h);
    dispi_write(VBE_DISPI_INDEX_BPP, (uint16_t)bpp);
    dispi_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

    /* 线性帧缓冲的基址和行跨距 ， 基址不变，跨距按新宽度算 */
    uint32_t old_rows = g_rows, old_cols = g_cols, old_used = g_used_rows;
    uint32_t keep, i2, x2;

    g_w = w;
    g_h = h;
    g_bpp = bpp;
    g_pitch = w * (bpp / 8u);
    g_cols = g_w / cell_w();
    g_rows = g_h / cell_h();
    g_cx = 0u;
    g_cy = 0u;
    /* 模式刚切完，显示管线还在按旧跨距扫，立刻重画会留下上一屏的残影；
     * 先空转一小会儿（约几十毫秒）等它稳定。 */
    for (volatile uint64_t spin = 0u; spin < 8000000ull; ++spin) {
        __asm__ volatile("pause");
    }
    /* 再关一次再开一次：逼显示端整屏重新扫描，避免顶部残留上一屏的残影 */
    dispi_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    dispi_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

    /* [ADD] M26 / M27：把旧屏幕真正用过的最后 keep 行搬到新屏幕，再整屏重绘。对齐方式看新屏
     * 装不装得下，不是一律贴底：keep == g_rows 时历史够多、正好填满新屏，搬最后 g_rows 行，
     * 屏幕满，没有空白；keep < g_rows 时（1280x800 换到 1920x1080 就多出 17 行）历史贴顶、
     * 光标紧跟历史最后一行。否则历史被压到最底下、中间空一大片，看着像屏坏了，
     * 1920x1080 实测就是这样。src 起点恒 >= dst 起点，正序搬不会踩到还没读的行。 */
    keep = old_used < g_rows ? old_used : g_rows;
    if (keep > FB_BUF_ROWS) {
        keep = FB_BUF_ROWS;
    }
    if (keep > old_used) {
        keep = old_used;
    }
    for (i2 = 0u; i2 < keep; ++i2) {
        uint32_t src_row = old_used - keep + i2;
        uint32_t dst_row = i2;
        for (x2 = 0u; x2 < g_cols; ++x2) {
            if (x2 < old_cols && x2 < FB_BUF_COLS && src_row < FB_BUF_ROWS) {
                g_buf[dst_row][x2] = g_buf[src_row][x2];
            } else {
                g_buf[dst_row][x2].ch = ' ';
                g_buf[dst_row][x2].fg = g_fg_idx;
                g_buf[dst_row][x2].bg = g_bg_idx;
            }
        }
    }
    /* 历史下面的空行、新屏右侧多出来的列，一起刷成空格 */
    for (i2 = 0u; i2 < g_rows && i2 < FB_BUF_ROWS; ++i2) {
        uint32_t from = (i2 < keep) ? g_cols : 0u;
        for (x2 = from; x2 < g_cols && x2 < FB_BUF_COLS; ++x2) {
            g_buf[i2][x2].ch = ' ';
            g_buf[i2][x2].fg = g_fg_idx;
            g_buf[i2][x2].bg = g_bg_idx;
        }
    }
    fb_redraw();

    /* 光标落在历史最后一行之后；历史填满整屏时就是最后一行 */
    g_used_rows = (keep < g_rows) ? keep : g_rows;
    g_cy = (keep < g_rows) ? keep : (g_rows - 1u);
    g_cx = 0u;
    return 1;
}

/* res <宽>x<高>  例：res 1024x768   也可 res 800x600 16 */
int cmd_res(int argc, char **argv)
{
    uint32_t w = 0u, h = 0u, bpp = 32u;
    const char *s;

    if (argc < 2) {
        vga_print("usage: res <width>x<height>   e.g. res 1024x768  or  res 1024*768\n",
                  VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    s = argv[1];
    while (*s >= '0' && *s <= '9') {
        w = w * 10u + (uint32_t)(*s - '0');
        ++s;
    }
    /* [ADD] M26：分隔符放宽，字母 x / X / 星号 * 都认。文档里写 1280x800，有人会照着敲
     * "×"（乘号），键盘上根本打不出来；星号随手能敲，干脆收下。 */
    if (*s != 'x' && *s != 'X' && *s != '*') {
        vga_print("res: expected <width>x<height>  (x or *)\n", VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    ++s;
    while (*s >= '0' && *s <= '9') {
        h = h * 10u + (uint32_t)(*s - '0');
        ++s;
    }
    if (argc >= 3) {
        bpp = 0u;
        for (const char *b = argv[2]; *b >= '0' && *b <= '9'; ++b) {
            bpp = bpp * 10u + (uint32_t)(*b - '0');
        }
        if (bpp == 0u) {
            bpp = 32u;
        }
    }
    if (!fb_active()) {
        vga_print("res: no framebuffer, this kernel is in text mode\n",
                  VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    if (!fb_set_mode(w, h, bpp)) {
        vga_print("res: the video device refused that mode\n",
                  VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    /* [ADD] M26：换模式后按字符缓冲整屏重绘，旧内容接在保留的历史行后面 */
    cmd_videomode(0, 0);
    return 0;
}

/* [ADD] M34：字体缩放 ， 真机唯一可用的"放大字"手段                  */
/*                                                                    */
/* 真机 Intel 核显没有 Bochs dispi 那套寄存器，res 必然被拒；而        */
/* ExitBootServices 之后内核也调不到 GOP 的 SetMode。所以分辨率只能靠  */
/* GRUB 启动时定。定了之后如果还是嫌字小（2880x1800 面板 360x112 格）， */
/* 就只能在软件层把字模放大：8x16 的每一位画成 NxN 像素块，格子变      */
/* 8Nx16N，行列数相应减少 ， 等效于把"逻辑分辨率"降低 N 倍。           */

uint32_t fb_scale(void)
{
    return g_scale;
}

int fb_set_scale(uint32_t s)
{
    uint32_t nc, nr;

    if (!g_active || s < 1u || s > 4u) {
        return 0;
    }
    if (s == g_scale) {
        return 1;
    }
    nc = g_w / (FONT_W * s);
    nr = g_h / (FONT_H * s);
    if (nc == 0u || nr == 0u || nc > FB_BUF_COLS || nr > FB_BUF_ROWS) {
        return 0;                        /* 这个倍数在这块屏上放不下 */
    }
    g_scale = s;
    g_cols = nc;
    g_rows = nr;
    g_cx = 0u;
    g_cy = 0u;
    g_used_rows = 0u;
    g_view_off = 0u;
    buf_clear();
    fill_all(g_bg);
    return 1;
}

int cmd_fontscale(int argc, char **argv)
{
    uint32_t s = 0u;
    const char *p;

    if (argc < 2) {
        if (!fb_active()) {
            vga_print("fontscale: no framebuffer (text mode has a fixed 8x16 font)\n",
                      VGA_LIGHT_RED, VGA_BLACK);
        } else {
            vga_print("usage: fontscale <1..4>   current ", VGA_LIGHT_RED, VGA_BLACK);
            put_u32(fb_scale());
            vga_putchar('\n', VGA_LIGHT_RED, VGA_BLACK);
        }
        return 0;
    }
    for (p = argv[1]; *p >= '0' && *p <= '9'; ++p) {
        s = s * 10u + (uint32_t)(*p - '0');
    }
    if (!fb_active()) {
        vga_print("fontscale: no framebuffer, this kernel is in text mode\n",
                  VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    if (!fb_set_scale(s)) {
        vga_print("fontscale: cannot use ", VGA_LIGHT_RED, VGA_BLACK);
        put_u32(s);
        vga_print(" on this screen (1..4, must fit)\n", VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    vga_print("fontscale ", VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32(fb_scale());
    vga_print("  grid ", VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32(fb_cols());
    vga_putchar('x', VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32(fb_rows());
    vga_print(" cells\n", VGA_LIGHT_GREEN, VGA_BLACK);
    return 0;
}

uint64_t fb_wc_bytes(void)
{
    return g_wc_bytes;
}

/* [ADD] M34：`bench` ， 往显存里成片写 32 位字，用 RDTSC 数周期。
 * 判断 WC 是否生效看 cycles/byte：WC 大约 1~3，UC 会到几十上百。 */
int cmd_bench(int argc, char **argv)
{
    volatile uint32_t *p;
    uint64_t bytes, words, i, t0, t1, cycles, per_byte_x100;
    uint32_t lo, hi;

    if (!fb_active()) {
        vga_print("bench: no framebuffer\n", VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    bytes = (uint64_t)g_pitch * (uint64_t)g_h;
    words = bytes / 4ull;
    p = (volatile uint32_t *)(void *)g_base;

    __asm__ volatile("mfence" : : : "memory");
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    t0 = ((uint64_t)hi << 32) | (uint64_t)lo;
    for (i = 0ull; i < words; ++i) {
        p[i] = 0x00336699u;
    }
    __asm__ volatile("mfence" : : : "memory");
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    t1 = ((uint64_t)hi << 32) | (uint64_t)lo;
    cycles = t1 - t0;
    per_byte_x100 = (bytes != 0ull) ? (cycles * 100ull / bytes) : 0ull;

    vga_print("bench: wrote ", VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32((uint32_t)(bytes >> 10));
    vga_print(" KB to the framebuffer in ", VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32((uint32_t)(cycles >> 10));
    vga_print("K cycles -> ", VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32((uint32_t)(per_byte_x100 / 100ull));
    vga_putchar('.', VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32((uint32_t)(per_byte_x100 % 100ull));
    vga_print(" cycles/byte   WC bytes ", VGA_LIGHT_GREEN, VGA_BLACK);
    put_u32((uint32_t)(g_wc_bytes >> 10));
    vga_print(" KB\n", VGA_LIGHT_GREEN, VGA_BLACK);
    vga_print("  (<10 = write-combining is on;  >50 = still uncached)\n",
              VGA_LIGHT_GREY, VGA_BLACK);

    fb_redraw();
    return 0;
}

int cmd_memtype(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    mtrr_dump();
    vga_print("fb: phys ", VGA_LIGHT_CYAN, VGA_BLACK);
    put_u32(g_phys);
    vga_print("  WC-covered ", VGA_LIGHT_CYAN, VGA_BLACK);
    put_u32((uint32_t)(g_wc_bytes >> 10));
    vga_print(" KB of ", VGA_LIGHT_CYAN, VGA_BLACK);
    put_u32((uint32_t)(((uint64_t)g_pitch * g_h) >> 10));
    vga_print(" KB\n", VGA_LIGHT_CYAN, VGA_BLACK);
    if (g_wc_bytes == 0ull) {
        vga_print("  ! no WC MTRR was installed — framebuffer writes stay uncached\n",
                  VGA_YELLOW, VGA_BLACK);
    }
    return 0;
}

/* [ADD] M34：`wc on|off` —— 把"改内存类型"从引导早期挪到用户显式触发。
 *
 * 真机上连续两次因为这段黑屏：PAT 改成 WC、MTRR 再罩一层，任何一步踩到
 * 固件/显卡的其它 MMIO 区域都会让显示管线直接不扫屏，而那时内核连一行日志
 * 都没打出来，根本没法定位。所以默认永远不开，用户进来之后自己开：
 * 万一黑了，断电重来就回到安全状态，不用重烧 U 盘。
 */
int cmd_wc(int argc, char **argv)
{
    uint64_t bytes;

    if (!fb_active()) {
        vga_print("wc: no framebuffer (text mode)\n", VGA_LIGHT_RED, VGA_BLACK);
        return 0;
    }
    bytes = (uint64_t)g_pitch * (uint64_t)g_h;
    if (argc < 2) {
        vga_print("usage: wc on | wc off    (write-combining for the framebuffer)\n",
                  VGA_LIGHT_CYAN, VGA_BLACK);
        cmd_videomode(0, 0);
        return 0;
    }
    if (argv[1][0] == 'o' && argv[1][1] == 'n' && argv[1][2] == 0) {
        (void)paging_map_2mb_range_type((uint64_t)g_phys, bytes, 1);
        g_wc_bytes = mtrr_wc_range((uint64_t)g_phys, bytes);
        vga_print("wc on: PAT entry 4 = WC, page PAT bit set\n",
                  VGA_LIGHT_GREEN, VGA_BLACK);
        if (g_wc_bytes == 0ull) {
            vga_print("  note: a firmware MTRR already covers this range; "
                      "left untouched,\n  so the effective type may still be UC. "
                      "Run bench to see.\n", VGA_YELLOW, VGA_BLACK);
        }
        cmd_videomode(0, 0);
        return 0;
    }
    if (argv[1][0] == 'o' && argv[1][1] == 'f' && argv[1][2] == 'f' &&
        argv[1][3] == 0) {
        (void)paging_map_2mb_range_type((uint64_t)g_phys, bytes, 0);
        g_wc_bytes = 0ull;
        vga_print("wc off: framebuffer is back to the default memory type\n",
                  VGA_LIGHT_GREEN, VGA_BLACK);
        return 0;
    }
    vga_print("usage: wc on | wc off\n", VGA_LIGHT_RED, VGA_BLACK);
    return 0;
}

/* [ADD] M35：往回 / 往前翻 rows 行（PgUp / PgDn）。返回新的偏移。 */
int32_t fb_view_scroll(int32_t rows)
{
    int32_t want;

    if (!g_active) {
        return 0;
    }
    want = (int32_t)g_view_off + rows;
    if (want < 0) {
        want = 0;
    }
    if ((uint32_t)want > g_hist_count) {
        want = (int32_t)g_hist_count;
    }
    if ((uint32_t)want != g_view_off) {
        g_view_off = (uint32_t)want;
        fb_redraw();
    }
    return want;
}

void fb_view_live(void)
{
    fb_cursor_hide();   /* [ADD] M36：重画/滚屏前先把软件光标还原，免得留下色块 */
    if (g_active && g_view_off != 0u) {
        g_view_off = 0u;
        fb_redraw();
    }
}

uint32_t fb_view_offset(void)
{
    return g_view_off;
}

uint32_t fb_history_lines(void)
{
    return g_hist_count;
}

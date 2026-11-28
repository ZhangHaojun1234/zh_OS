/* vga.c - VGA 80x25 彩色文本：滚屏和硬件光标 */

#include "vga.h"
#include "fb.h"   /* [ADD] M25：图形模式下转发到 fb.c */

/*
 * [N6] COM1 镜像。内核原来只往 VGA/帧缓冲写字，QEMU 用 -serial file: 抓到的
 * 永远是 0 字节，排查 chrome 这种"卡住还没提示"的场景只能靠截图猜。
 * 这里在唯一的输出口 vga_putchar 上挂一路 16550 串口，屏幕上出现的每个字符
 * 同时进 build/qemu_serial.log，之后可以直接 grep。
 * 115200 8N1，轮询发送；串口不存在时 inb 返回 0xFF，探测失败就彻底关闭。
 */
#define COM1_PORT 0x3F8u

static inline void outb_com1(uint16_t port, uint8_t v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint8_t inb_com1(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static int g_com1_state;   /* 0 = 未探测，1 = 可用，-1 = 不存在 */

static void com1_probe(void)
{
    uint8_t i;
    outb_com1(COM1_PORT + 1u, 0x00u);            /* 关中断 */
    outb_com1(COM1_PORT + 3u, 0x80u);            /* 开 DLAB */
    outb_com1(COM1_PORT + 0u, 0x01u);            /* 115200: divisor = 1 */
    outb_com1(COM1_PORT + 1u, 0x00u);
    outb_com1(COM1_PORT + 3u, 0x03u);            /* 8N1 */
    outb_com1(COM1_PORT + 2u, 0xC7u);            /* FIFO 打开、清空 */
    outb_com1(COM1_PORT + 4u, 0x0Bu);            /* DTR|RTS|OUT2 */
    /* 不做回环自检：QEMU 的 -serial file: 后端对 MCR 回环的响应并不总是
     * 走 16550 的 loopback 通路，探测会把可用串口误判成不存在。
     * 发送用轮询 + 超时兜底，端口不存在时 outb 也只是无害的写。 */
    g_com1_state = 1;
}

static void com1_putchar(char c)
{
    int guard;
    if (g_com1_state == 0) {
        com1_probe();
    }
    if (g_com1_state < 0) {
        return;
    }
    /* [N6] 这里必须"宁可丢字符也不能停"：FIFO 满的时候 THRE 会一直不置位，
     * 早先写的 200000 次轮询在 -serial file: 下能把一次输出拖到几百毫秒，
     * chrome 跑到一半看起来就像整机卡死。给 64 次机会，等不到就直接写。 */
    guard = 64;
    while ((inb_com1(COM1_PORT + 5u) & 0x20u) == 0u && guard > 0) {
        --guard;
    }
    outb_com1(COM1_PORT + 0u, (uint8_t)c);
}


/*
 * VGA 彩色文本模式驱动（80x25，16 色）
 *
 * 显存位于物理地址 0xB8000，每个字符占 2 字节：
 *   低字节 = 字符码（CP437）
 *   高字节 = 属性：高 4 位背景色，低 4 位前景色
 * 0xB8000 已被 boot/boot.asm 与 kernel/paging.c 恒等映射到低 1GB 内，可直接访问。
 */

#define VGA_MEMORY_ADDR  0xB8000u
#define VGA_CRTC_INDEX   0x3D4u
#define VGA_CRTC_DATA    0x3D5u

#define CRTC_CURSOR_HIGH  0x0Eu
#define CRTC_CURSOR_LOW   0x0Fu
#define CRTC_CURSOR_START 0x0Au
#define CRTC_CURSOR_END   0x0Bu

#define TAB_WIDTH 4u

static volatile uint16_t *const vga_buffer = (volatile uint16_t *)VGA_MEMORY_ADDR;

static uint32_t vga_row;
static uint32_t vga_col;
static enum vga_color vga_bg = VGA_BLACK;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline uint16_t make_cell(char c, enum vga_color fg, enum vga_color bg)
{
    const uint8_t attr = (uint8_t)((uint8_t)fg | (uint8_t)((uint8_t)bg << 4));
    return (uint16_t)((uint8_t)c | (uint16_t)((uint16_t)attr << 8));
}

static void update_cursor(void)
{
    const uint16_t pos = (uint16_t)(vga_row * VGA_WIDTH + vga_col);
    outb(VGA_CRTC_INDEX, CRTC_CURSOR_LOW);
    outb(VGA_CRTC_DATA, (uint8_t)(pos & 0xFFu));
    outb(VGA_CRTC_INDEX, CRTC_CURSOR_HIGH);
    outb(VGA_CRTC_DATA, (uint8_t)((pos >> 8) & 0xFFu));
}

static void set_cursor_shape(void)
{
    outb(VGA_CRTC_INDEX, CRTC_CURSOR_START);
    outb(VGA_CRTC_DATA, 14);
    outb(VGA_CRTC_INDEX, CRTC_CURSOR_END);
    outb(VGA_CRTC_DATA, 15);
}

void vga_clear(enum vga_color fg, enum vga_color bg)
{
    /* [ADD] M25：有帧缓冲时整块显存改由 fb.c 画（文本模式那段原样保留） */
    if (fb_active()) {
        fb_clear(fg, bg);
        return;
    }
    vga_bg = bg;
    vga_row = 0;
    vga_col = 0;

    const uint16_t blank = make_cell(' ', fg, bg);
    for (uint32_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i) {
        vga_buffer[i] = blank;
    }
    update_cursor();
}

void vga_init(void)
{
    vga_clear(VGA_LIGHT_GREY, VGA_BLACK);
    set_cursor_shape();
    vga_set_cursor(0, 0);
}

void vga_scroll(void)
{
    for (uint32_t row = 1; row < VGA_HEIGHT; ++row) {
        for (uint32_t col = 0; col < VGA_WIDTH; ++col) {
            vga_buffer[(row - 1) * VGA_WIDTH + col] = vga_buffer[row * VGA_WIDTH + col];
        }
    }

    const uint16_t blank = make_cell(' ', VGA_LIGHT_GREY, vga_bg);
    for (uint32_t col = 0; col < VGA_WIDTH; ++col) {
        vga_buffer[(VGA_HEIGHT - 1) * VGA_WIDTH + col] = blank;
    }

    if (vga_row > 0) {
        --vga_row;
    }
}

/* [ADD] M36：行内编辑用，只移动光标不擦字符；帧缓冲和文本模式各走各的 */
void vga_move_cursor(int dx)
{
    if (fb_active()) {
        fb_move_cursor(dx);
        return;
    }
    if (dx < 0) {
        uint32_t n = (uint32_t)(-dx);
        while (n-- > 0u && vga_col > 0u) {
            --vga_col;
        }
    } else {
        uint32_t n = (uint32_t)dx;
        while (n-- > 0u && vga_col + 1u < VGA_WIDTH) {
            ++vga_col;
        }
    }
    update_cursor();
}

void vga_set_cursor(uint32_t row, uint32_t col)
{
    if (row >= VGA_HEIGHT) {
        row = VGA_HEIGHT - 1;
    }
    if (col >= VGA_WIDTH) {
        col = VGA_WIDTH - 1;
    }
    vga_row = row;
    vga_col = col;
    update_cursor();
}

/* [ADD] M52.1：输出接管钩子，供桌面 Terminal 截获完整 Shell 命令的输出。 */
static vga_output_hook_t g_output_hook = 0;

void vga_set_output_hook(vga_output_hook_t hook)
{
    g_output_hook = hook;
}

void vga_putchar(char c, enum vga_color fg, enum vga_color bg)
{
    com1_putchar(c);          /* [N6] 串口镜像放在最前，hook/fb 提前返回也不漏 */

    if (g_output_hook != 0) {
        g_output_hook(c, fg, bg);
        return;
    }

    /* [ADD] M25：同上，字符交给 fb 的 8x16 点阵渲染 */
    if (fb_active()) {
        fb_putchar(c, fg, bg);
        return;
    }
    vga_bg = bg;

    switch (c) {
    case '\n':
        vga_col = 0;
        ++vga_row;
        break;
    case '\r':
        vga_col = 0;
        break;
    case '\t':
        vga_col = (vga_col + TAB_WIDTH) & ~(TAB_WIDTH - 1);
        if (vga_col >= VGA_WIDTH) {
            vga_col = 0;
            ++vga_row;
        }
        break;
    case '\b':
        if (vga_col > 0) {
            --vga_col;
        } else if (vga_row > 0) {
            --vga_row;
            vga_col = VGA_WIDTH - 1;
        }
        vga_buffer[vga_row * VGA_WIDTH + vga_col] = make_cell(' ', fg, bg);
        break;
    default:
        vga_buffer[vga_row * VGA_WIDTH + vga_col] = make_cell(c, fg, bg);
        if (++vga_col >= VGA_WIDTH) {
            vga_col = 0;
            ++vga_row;
        }
        break;
    }

    while (vga_row >= VGA_HEIGHT) {
        vga_scroll();
    }
    update_cursor();
}

void vga_print(const char *s, enum vga_color fg, enum vga_color bg)
{
    while (*s != '\0') {
        vga_putchar(*s++, fg, bg);
    }
}

void vga_println(const char *s, enum vga_color fg, enum vga_color bg)
{
    vga_print(s, fg, bg);
    vga_putchar('\n', fg, bg);
}

/* mouse.c - PS/2 鼠标：8042 AUX 口初始化 + IRQ12 三字节包解析 */

#include "mouse.h"

#include "fb.h"
#include "pic.h"

#define PS2_DATA   0x60u
#define PS2_STATUS 0x64u
#define PS2_CMD    0x64u

static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(uint16_t port, uint8_t v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

/* 等 8042 输入缓冲空（可以写命令） */
static int wait_write(void)
{
    for (uint32_t i = 0u; i < 100000u; ++i) {
        if ((inb(PS2_STATUS) & 0x02u) == 0u) {
            return 1;
        }
    }
    return 0;
}

/* 等 8042 输出缓冲满（有数据可读） */
static int wait_read(void)
{
    for (uint32_t i = 0u; i < 100000u; ++i) {
        if ((inb(PS2_STATUS) & 0x01u) != 0u) {
            return 1;
        }
    }
    return 0;
}

static void ctrl_write(uint8_t cmd)
{
    if (wait_write()) {
        outb(PS2_CMD, cmd);
    }
}

/* 发给 AUX 口（鼠标）的命令：先 0xD4 告诉 8042 下一字节去 AUX */
static void aux_write(uint8_t val)
{
    ctrl_write(0xD4u);
    if (wait_write()) {
        outb(PS2_DATA, val);
    }
}

static uint8_t aux_read(void)
{
    if (wait_read()) {
        return inb(PS2_DATA);
    }
    return 0xFFu;
}

static int g_present;
static int g_cycle;                    /* 拼到第几字节 */
static uint8_t g_pkt[3];
static uint32_t g_packets;
static uint32_t g_bytes;
static uint32_t g_desync;              /* [ADD] M43：丢包/错位次数，诊断用 */
static uint8_t g_id;                   /* [ADD] M43：0xF2 读到的设备 ID */
static int g_is4;                      /* [ADD] M43：滚轮鼠标（4 字节包），第 4 字节是滚轮 */
static int32_t g_wheel;                /* [ADD] M46：攒着还没被行编辑器取走的滚轮量 */
static uint32_t g_wheel_events;        /* [ADD] M46：收到过多少次滚轮字节（诊断用） */

static int32_t g_x;
static int32_t g_y;
static uint8_t g_buttons;

/* 把 8042 输出缓冲里残留的 AUX 字节读干净。
 * 复位（0xF6）之后鼠标会连发 ACK(0xFA) + 自检通过(0xAA) + 设备 ID(0x00)，
 * 以前只读了 ACK，剩下两字节留在缓冲里，被 IRQ12 当成包数据 → 开局就错位。 */
static void aux_drain(void)
{
    for (uint32_t i = 0u; i < 16u; ++i) {
        if ((inb(PS2_STATUS) & 0x01u) == 0u) {
            return;                        /* 没有数据了 */
        }
        if ((inb(PS2_STATUS) & 0x20u) == 0u) {
            return;                        /* 是键盘的数据，别抢 */
        }
        (void)inb(PS2_DATA);
    }
}

int mouse_init(void)
{
    uint8_t cfg;
    uint8_t ack;

    g_present = 0;
    g_cycle = 0;
    g_packets = 0;
    g_bytes = 0;
    g_desync = 0;
    g_id = 0u;
    g_is4 = 0;
    g_wheel = 0;
    g_wheel_events = 0u;
    g_buttons = 0u;

    ctrl_write(0xA8u);                 /* 打开 AUX 口 */
    ctrl_write(0x20u);                 /* 读 8042 配置字节 */
    if (!wait_read()) {
        return 0;
    }
    cfg = inb(PS2_DATA);
    cfg = (uint8_t)(cfg | 0x02u);      /* 允许 IRQ12 */
    cfg = (uint8_t)(cfg & ~0x20u);     /* 打开 AUX 时钟 */
    ctrl_write(0x60u);
    if (wait_write()) {
        outb(PS2_DATA, cfg);
    }

    aux_write(0xF6u);                  /* 恢复默认参数（同时把 4 字节滚轮模式复位） */
    ack = aux_read();
    if (ack != 0xFAu) {
        return 0;                      /* 没有鼠标（或 AUX 不支持） */
    }
    aux_drain();                       /* [ADD] M43：吃掉 0xAA 自检码和 0x00 设备 ID */

    /* [ADD] M46：先试着打开滚轮（IntelliMouse 魔法序列 200/100/80），
     * 成功的话设备会进 4 字节包模式，0xF2 读到的 ID 也会变成 0x03/0x04。
     * 普通 3 字节鼠标对这三条命令只会回 ACK，ID 仍是 0x00，不影响原来的解析。 */
    aux_write(0xF3u); (void)aux_read(); aux_write(0xC8u); (void)aux_read();
    aux_write(0xF3u); (void)aux_read(); aux_write(0x64u); (void)aux_read();
    aux_write(0xF3u); (void)aux_read(); aux_write(0x50u); (void)aux_read();
    aux_drain();

    /* [ADD] M43：问一下设备 ID。0x03/0x04 = 滚轮/五键鼠标，数据是 4 字节一包，
     * 还按 3 字节解析会一直"错位"，表现就是快速移动时指针乱跳、走反方向。
     * 读不到就当普通 3 字节鼠标。 */
    aux_write(0xF2u);
    (void)aux_read();                  /* 0xFA */
    g_id = aux_read();
    if (g_id == 0x03u || g_id == 0x04u) {
        g_is4 = 1;
    }

    aux_write(0xF3u);                  /* 设置采样率 */
    (void)aux_read();
    /* [FIX] M43：以前是 0x0A（10 包/秒）。10pps 下一甩手就只有一个大位移包，
     * 很容易触发溢出位（位移被丢掉），手感就是"卡一下 / 走反"。改成 100pps。 */
    aux_write(0x64u);                  /* 100 包/秒 */
    (void)aux_read();

    aux_write(0xE6u);                  /* 1:1 比例 */
    (void)aux_read();

    aux_write(0xF4u);                  /* 打开数据上报 */
    if (aux_read() != 0xFAu) {
        return 0;
    }
    aux_drain();

    g_x = (int32_t)fb_width() / 2;
    g_y = (int32_t)fb_height() / 2;
    fb_pointer_move_to(g_x, g_y);       /* 把指针位置同步到屏幕中心 */

    pic_clear_mask(2);                 /* 从片级联 */
    pic_clear_mask(12);                /* IRQ12 = PS/2 鼠标 */

    g_present = 1;
    return 1;
}

/* 3 字节包到屏幕坐标；Y 轴要取反（PS/2 向上为正） */
static void apply_packet(void)
{
    int32_t dx = (int32_t)(int8_t)g_pkt[1];
    int32_t dy = (int32_t)(int8_t)g_pkt[2];
    uint8_t flags = g_pkt[0];

    /* [FIX] M43：溢出不是"没动"，只是位移超过了 8 位能表示的范围。
     * 以前溢出就把整轴清零，快速移动时那一轴直接丢帧，手感就是卡住甚至走反；
     * 现在按符号位钳到 ±127，方向和速度都还在。
     * bit6 = X 溢出，bit7 = Y 溢出；bit4 / bit5 分别是 X / Y 的符号位（1 = 负）。 */
    if ((flags & 0x40u) != 0u) {
        dx = ((flags & 0x10u) != 0u) ? -127 : 127;
    }
    if ((flags & 0x80u) != 0u) {
        dy = ((flags & 0x20u) != 0u) ? -127 : 127;
    }

    g_x += dx;
    g_y -= dy;

    if (fb_width() > 0u) {
        if (g_x < 0) {
            g_x = 0;
        }
        if (g_x >= (int32_t)fb_width()) {
            g_x = (int32_t)fb_width() - 1;
        }
        if (g_y < 0) {
            g_y = 0;
        }
        if (g_y >= (int32_t)fb_height()) {
            g_y = (int32_t)fb_height() - 1;
        }
    }

    g_buttons = (uint8_t)(flags & 0x07u);
    ++g_packets;
    fb_pointer_move_to(g_x, g_y);
}

void mouse_handle_irq(void)
{
    uint8_t status;
    uint8_t data;

    status = inb(PS2_STATUS);
    if ((status & 0x01u) == 0u) {
        return;                        /* 没数据 */
    }
    if ((status & 0x20u) == 0u) {
        return;                        /* 这是键盘的数据，留给 IRQ1 去读，别抢 */
    }

    data = inb(PS2_DATA);
    ++g_bytes;

    switch (g_cycle) {
    case 0u:
        if ((data & 0x08u) == 0u) {
            ++g_desync;                /* [ADD] M43：包头 bit3 必须是 1，否则是错位 */
            return;                    /* 不同步，继续找第一个字节 */
        }
        g_pkt[0] = data;
        g_cycle = 1;
        break;
    case 1u:
        g_pkt[1] = data;
        g_cycle = 2;
        break;
    case 2u:
        g_pkt[2] = data;
        if (g_is4) {
            g_cycle = 3;               /* [ADD] M43：滚轮鼠标还有第 4 字节（滚轮），要等它 */
        } else {
            g_cycle = 0;
            apply_packet();
        }
        break;
    default:
        g_cycle = 0;                   /* [ADD] M43/M46：第 4 字节是滚轮 */
        if (data != 0u) {
            g_wheel += (int32_t)(int8_t)data;   /* 正 = 往上滚，负 = 往下滚 */
            ++g_wheel_events;
        }
        apply_packet();
        break;
    }
}

int mouse_present(void) { return g_present; }
uint32_t mouse_packets(void) { return g_packets; }
uint32_t mouse_bytes(void) { return g_bytes; }
uint32_t mouse_desync(void) { return g_desync; }   /* [ADD] M43 */
uint8_t mouse_device_id(void) { return g_id; }     /* [ADD] M43 */

/* [ADD] M46：取走攒下的滚轮量（正 = 上滚），取完清零。
 * 不在中断里直接滚屏：滚屏要动帧缓冲，留给行编辑器在任务上下文里做。 */
int32_t mouse_wheel_take(void)
{
    int32_t v = g_wheel;

    g_wheel = 0;
    return v;
}

uint32_t mouse_wheel_events(void) { return g_wheel_events; }

void mouse_state(int32_t *x, int32_t *y, uint8_t *buttons)
{
    if (x != 0) {
        *x = g_x;
    }
    if (y != 0) {
        *y = g_y;
    }
    if (buttons != 0) {
        *buttons = g_buttons;
    }
}

void mouse_set_enabled(int on)
{
    fb_pointer_set_enabled(on);
}

int mouse_enabled(void)
{
    return fb_pointer_enabled();
}

/* kernel.c - 内核主入口：初始化各子系统，最后落到登录加 shell 循环 */

#include <stdint.h>

#include "gdt.h"
#include "idt.h"
#include "isr.h"
#include "keyboard.h"
#include "login.h"
#include "paging.h"
#include "pic.h"
#include "shell.h"
#include "users.h"
#include "version.h"
#include "vga.h"
#include "../mm/heap.h"  // [ADD]
#include "pit.h"  // [ADD]
#include "history.h"  // [ADD]
#include "../fs/ramfs.h"
#include "../fs/initrd.h"   // [ADD] M8：initrd（把 ELF 铺进 /bin）
#include "../mm/phys.h"  // [ADD]  M3 物理内存：Multiboot2 内存图 + 页帧位图分配器
#include "fb.h"  // [ADD] M25：Multiboot2 帧缓冲（图形模式 + 点阵字体）
#include "ata.h"  // [ADD]  B 组第 2 个功能：ATA PIO 驱动
#include "acpi.h"
#include "e1000.h"
#include "smp.h"  // [ADD] M38：ACPI 表发现（MCFG/ECAM）
#include "ahci.h"  // [ADD] M31：AHCI（SATA）
#include "nvme.h"  // [ADD] M32：NVMe（PCIe SSD）
#include "xhci.h"  // [ADD] M33：USB（xHCI + HID 键盘）
#include "mouse.h"  // [ADD] M37：PS/2 鼠标
#include "users_persist.h"  // [ADD]  B 组第 2 个功能：用户表持久化
// [ADD] 本文件已有 static klog(enum log_level,...)，不能包含 klog.h，改用别名声明
extern void klog_init(void); // [ADD]
extern void klog_ring(const char *fmt, ...); // [ADD]
#include "tss.h"  // [ADD]  M1 用户态：含 DPL=3 用户段的 GDT + TSS
#include "syscall.h"  // [ADD]  M2 系统调用：int 0x80 门与分发器
#include "syscall64.h"  // [ADD]  N1.1：x86_64 syscall/sysret 入口

/*
 * 内核入口。执行状态是这样：GRUB（multiboot2）把控制权交给 boot/boot.asm 的 _start 时
 * CPU 还在 32 位保护模式，boot.asm 自己建临时页表、开 PAE/LME/分页、远跳进长模式。
 * 所以进 kernel_main 时长模式已经起来了，GDT 和页表在这函数里重建（gdt_init / paging_init）。
 * 显示风格照 Linux 内核控制台来：纯文本、不要艺术字，只用 4 种颜色区分级别（浅灰 info /
 * 亮绿 ok / 黄 warn / 亮红 err），时间戳等 PIT 就绪后再加。
 * 第 5 步的工作是：中断和键盘就绪之后载入账户表（user_init），开中断，然后进
 * "登录 -> Shell -> logout -> 重新登录"的无限循环。login_screen() 管清屏和认证，
 * shell_run() 管彩色提示符和命令执行，内核本身不再解析任何用户输入。
 */

#ifndef ZH_VGA_SELFTEST
#define ZH_VGA_SELFTEST 0
#endif

/* 版本号统一由 kernel/version.h 提供（ZH_OS_VERSION_TEXT）。 */

/* Linux printk 风格的日志级别：只用少数几种颜色 */
enum log_level {
    LOG_INFO = 0, /* 浅灰：普通信息，绝大多数输出 */
    LOG_OK,       /* 亮绿：成功 */
    LOG_WARN,     /* 黄：警告 */
    LOG_ERR       /* 亮红：错误 */
};

static enum vga_color level_color(enum log_level level)
{
    switch (level) {
    case LOG_OK:
        return VGA_LIGHT_GREEN;
    case LOG_WARN:
        return VGA_YELLOW;
    case LOG_ERR:
        return VGA_LIGHT_RED;
    case LOG_INFO:
    default:
        return VGA_LIGHT_GREY;
    }
}

/* 输出固定宽度十六进制数（0x + 16 位小写）。 */
static void klog_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buf[19];

    buf[0] = '0';
    buf[1] = 'x';
    for (uint32_t i = 0; i < 16; ++i) {
        buf[2 + i] = digits[(value >> (60 - 4 * i)) & 0xFu];
    }
    buf[18] = '\0';

    vga_print(buf, VGA_LIGHT_GREY, VGA_BLACK);
}

static void klog(enum log_level level, const char *message)
{
    vga_println(message, level_color(level), VGA_BLACK);
}

/* 第 5 步：字符串工具与十进制输出分别由 users/、shell/ 本地实现。 */

/* 首行 banner，格式参考 Linux 的 "Linux version ..." 行 */
static void print_banner(void)
{
    /* 首行以统一版本号开头：zh_OS 1.0 (x86_64) */
    /* [N13] 再跟一段源码指纹，同一个 1.0 的不同构建靠它区分。 */
    vga_print(ZH_OS_VERSION_TEXT " build " ZH_OS_SRC_HASH " (", VGA_WHITE, VGA_BLACK);
#if defined(__clang__)
    vga_print("clang ", VGA_WHITE, VGA_BLACK);
    vga_print(__clang_version__, VGA_WHITE, VGA_BLACK);
#elif defined(__GNUC__)
    vga_print("gcc ", VGA_WHITE, VGA_BLACK);
    vga_print(__VERSION__, VGA_WHITE, VGA_BLACK);
#else
    vga_print("unknown compiler", VGA_WHITE, VGA_BLACK);
#endif
    /* 单处理器内核：banner 不再声明 SMP，只写构建编号 #1。 */
    vga_print(") #1 ", VGA_WHITE, VGA_BLACK);
    vga_print(__DATE__, VGA_WHITE, VGA_BLACK);
    vga_print(" ", VGA_WHITE, VGA_BLACK);
    vga_println(__TIME__, VGA_WHITE, VGA_BLACK);
}

/*
 * 临时自检：16 种前景色各打一行。启动时默认不编译（ZH_VGA_SELFTEST=0），保持 Linux
 * 那种朴素输出。要验调色板时 ZH_VGA_SELFTEST=1 ./build.sh。第 5 步已经有 Shell 的
 * color 命令（运行时 16 色板），这里只留个编译期开关。
 */
#if ZH_VGA_SELFTEST
static void color_selftest(void)
{
    static const char *const names[16] = {
        "BLACK",      "BLUE",       "GREEN",        "CYAN",
        "RED",        "MAGENTA",    "BROWN",        "LIGHT_GREY",
        "DARK_GREY",  "LIGHT_BLUE", "LIGHT_GREEN",  "LIGHT_CYAN",
        "LIGHT_RED",  "LIGHT_MAGENTA", "YELLOW",    "WHITE",
    };

    klog(LOG_INFO, "vga: color selftest start");

    for (uint32_t i = 0; i < 16; ++i) {
        char line[80];
        uint32_t n = 0;

        line[n++] = '[';
        if (i >= 10) {
            line[n++] = (char)('0' + i / 10);
        }
        line[n++] = (char)('0' + i % 10);
        line[n++] = ']';
        line[n++] = ' ';

        const char *name = names[i];
        while (*name != '\0' && n < sizeof(line) - 1) {
            line[n++] = *name++;
        }
        while (n < 20) {
            line[n++] = ' ';
        }

        const char *sample = ": The quick brown fox jumps over the lazy dog";
        while (*sample != '\0' && n < sizeof(line) - 1) {
            line[n++] = *sample++;
        }
        line[n] = '\0';

        /* 黑色前景在黑底上不可见，该行改用浅灰背景 */
        const enum vga_color bg = (i == 0) ? VGA_LIGHT_GREY : VGA_BLACK;
        vga_println(line, (enum vga_color)i, bg);
    }

    klog(LOG_INFO, "vga: color selftest done");
}
#endif

/* 第 5 步：命令实现全部移到 shell/commands.c                          */

void kernel_main(uint32_t mb2_magic, uint32_t mb2_info)
{
    (void)mb2_magic;
    (void)mb2_info;

    gdt_init();
    tss_init(); // [ADD]  M1 用户态：7 项 GDT（+ 用户段 + TSS）+ ltr
    paging_init();

    vga_init();

    heap_init(); // [ADD]
    /* [ADD] M3：物理内存管理必须早于任何"想要真页面"的子系统的初始化。
     * 它只读 GRUB 留下的 Multiboot2 信息，不依赖堆、不依赖中断。 */
    phys_init(mb2_magic, mb2_info); // [ADD]
    /* [ADD] M25：拿 GRUB 给的 framebuffer。成了就从这一行起，屏幕上所有字符
     * 由 fb.c 用 8x16 点阵字体画，屏幕几何随分辨率变化（1280x720 -> 160x45）。 */
    (void)fb_init(mb2_info);
    klog_init(); // [ADD]
    history_init(); // [ADD]
    ramfs_init(); // [ADD]
    shell_set_cwd_fn(ramfs_get_cwd); // [ADD]
    initrd_init(); // [ADD] M8：把嵌入的 ELF 铺进 /bin，让 exec 能按路径打开
    print_banner();

    klog(LOG_INFO, "gdt: 3 entries, kernel code 0x08, kernel data 0x10");
    klog_ring("gdt: 3 entries, kernel code 0x08, kernel data 0x10"); // [ADD]

    klog(LOG_INFO, "paging: 4-level page tables, low 1GB identity-mapped (2MB pages)");
    klog_ring("paging: 4-level page tables, low 1GB identity-mapped (2MB pages)"); // [ADD]
    vga_print("paging: PML4 loaded into CR3 at ", VGA_LIGHT_GREY, VGA_BLACK);
    klog_hex(paging_get_cr3());
    vga_putchar('\n', VGA_LIGHT_GREY, VGA_BLACK);

    klog(LOG_INFO, "vga: text mode 80x25, framebuffer 0xb8000");
    klog_ring("vga: text mode 80x25, framebuffer 0xb8000"); // [ADD]
    /* [ADD] M38：ACPI 表发现。放在这里是因为 NVMe/AHCI 都要用 ECAM 读配置空间，
     * 而 ECAM 基址只有 MCFG 表里才有。找不到也继续跑，PCI 退回 0xCF8。 */
    if (acpi_init(mb2_info)) {
        klog(LOG_INFO, "acpi: RSDP found, table list ready");
        klog_ring("acpi: RSDP found, table list ready");
    } else {
        klog(LOG_INFO, "acpi: no RSDP (ACPI tables unavailable)");
        klog_ring("acpi: no RSDP (ACPI tables unavailable)");
    }
    /* [ADD] M39：解析 MADT，把"这台机器有几个核 / APIC 在哪"先弄清楚。
     * 这一步只读，不启动 AP；`smp` 命令可以看细节。 */
    if (smp_init()) {
        char smp_line[96];
        uint32_t n = smp_cpu_count();
        uint32_t k = 0u;

        smp_line[k++] = 's'; smp_line[k++] = 'm'; smp_line[k++] = 'p'; smp_line[k++] = ':';
        smp_line[k++] = ' ';
        if (n >= 100u) { smp_line[k++] = (char)('0' + (n / 100u)); n %= 100u; }
        if (k > 5u || n >= 10u) { smp_line[k++] = (char)('0' + (n / 10u)); n %= 10u; }
        smp_line[k++] = (char)('0' + n);
        smp_line[k++] = ' ';
        smp_line[k++] = 'C'; smp_line[k++] = 'P'; smp_line[k++] = 'U';
        smp_line[k++] = '('; smp_line[k++] = 's'; smp_line[k++] = ')';
        smp_line[k++] = ' ';
        smp_line[k++] = 'f'; smp_line[k++] = 'r'; smp_line[k++] = 'o'; smp_line[k++] = 'm';
        smp_line[k++] = ' '; smp_line[k++] = 'M'; smp_line[k++] = 'A'; smp_line[k++] = 'D';
        smp_line[k++] = 'T';
        smp_line[k] = '\0';
        klog(LOG_INFO, smp_line);
        klog_ring(smp_line);
    } else {
        klog(LOG_INFO, "smp: no MADT, assuming 1 CPU");
        klog_ring("smp: no MADT, assuming 1 CPU");
    }
    klog(LOG_INFO, "console [tty0] enabled");
    klog_ring("console [tty0] enabled"); // [ADD]

    klog(LOG_OK, "Long mode active.");
    klog_ring("Long mode active."); // [ADD]

#if ZH_VGA_SELFTEST
    color_selftest();
#endif

    /* 中断子系统：顺序必须是 IDT -> PIC -> 键盘驱动 -> 最后开中断 */
    idt_init();
    syscall_init(); // [ADD]  M2 系统调用：给向量 0x80 挂 DPL=3 的门
    syscall64_init(); // [ADD]  N1.1：EFER.SCE + LSTAR/FMASK，保留 int 0x80 旧路径
    klog(LOG_INFO, "idt: 256 entries, vectors 0-47 installed");
    klog_ring("idt: 256 entries, vectors 0-47 installed"); // [ADD]

    pic_init();
    klog(LOG_INFO, "pic: 8259A remapped, IRQ0-15 -> vectors 32-47");
    klog_ring("pic: 8259A remapped, IRQ0-15 -> vectors 32-47"); // [ADD]

    keyboard_init();
    /* [ADD] M37：PS/2 鼠标。没接鼠标就安静地跳过，不影响启动；
     * 有鼠标就在屏幕正中显示准星，用户可用 `mouse off` 关掉 */
    if (mouse_init()) {
        fb_pointer_set_enabled(1);
    }
    klog(LOG_INFO, "keyboard: PS/2 IRQ1 enabled, 256-byte ring buffer");
    klog_ring("keyboard: PS/2 IRQ1 enabled, 256-byte ring buffer"); // [ADD]

    pit_init(100); // [ADD]

    /* 内存态账户表：在任何登录尝试之前载入。 */
    user_init();
    klog(LOG_INFO, "users: 2 accounts in RAM (root, zh), FNV-1a 64-bit hashes");
    klog_ring("users: 2 accounts in RAM (root, zh), FNV-1a 64-bit hashes"); // [ADD]

    klog(LOG_OK, "Interrupts enabled (sti).");
    klog_ring("Interrupts enabled (sti)."); // [ADD]
    __asm__ volatile("sti");

    /*
     * 第 5 步：登录 -> Shell -> logout -> 重新登录，无限循环。login_screen() 清屏、画登录
     * 横幅、设 zh_current_user；shell_run() 管彩色提示符和命令执行；用户 logout 时
     * shell_run() 返回，这里重新进登录流程。shutdown 命令直接停机，走不到这儿。
     */
    /* B 组第 2 个功能：启动期做一次磁盘检测 + 用户表载入（仅一次）。 */
    /* [ADD] M31：先找 AHCI 控制器。找得到，后面 ata_* 就都转给 AHCI；
     * 找不到（老机器 IDE / QEMU 默认 IDE）就还是走 PIO。 */
    // [ADD] M32：NVMe 先试。真机（笔记本）的 SSD 基本都挂在 NVMe 上，
    // AHCI 只在老 SATA 盘上有用；两个都失败才退回 IDE PIO。
    if (nvme_init() == 0) {
        vga_print("[NVME] PCIe SSD up: ", VGA_BLUE, VGA_BLACK);
        vga_print(nvme_model(), VGA_BLUE, VGA_BLACK);
        vga_print("\n", VGA_BLUE, VGA_BLACK);
    } else {
        vga_print("[NVME] no NVMe controller\n", VGA_DARK_GREY, VGA_BLACK);
    }
    // [ADD] M33：USB 键盘。笔记本没有 PS/2，这一步是"能敲字"的前提。
    if (xhci_init() == 0) {
        vga_print("[USB] xHCI keyboard up\n", VGA_BLUE, VGA_BLACK);
    } else {
        vga_print("[USB] no xHCI keyboard (PS/2 only)\n", VGA_DARK_GREY, VGA_BLACK);
    }
    /* [ADD] M40：e1000 网卡（QEMU 的 -device e1000）。轮询式，不开中断；
     * 没网卡就安静跳过，`net` / `ping` 会提示 no e1000 controller。 */
    if (e1000_init() == 0) {
        if (e1000_link_up()) {
            vga_print("[NET] e1000 up, link up\n", VGA_BLUE, VGA_BLACK);
            klog_ring("net: e1000 up, link up");
        } else {
            vga_print("[NET] e1000 up, link down\n", VGA_BLUE, VGA_BLACK);
            klog_ring("net: e1000 up, link down");
        }
    } else {
        vga_print("[NET] no e1000 controller\n", VGA_DARK_GREY, VGA_BLACK);
        klog_ring("net: no e1000 controller");
    }
    if (ahci_init() == 0) {
        vga_print("[AHCI] SATA controller up\n", VGA_BLUE, VGA_BLACK);
    } else {
        vga_print("[AHCI] no SATA controller, falling back to IDE PIO\n",
                  VGA_BLUE, VGA_BLACK);
    }
    ata_init(); // [ADD] 检测主通道是否有硬盘；缓存"磁盘是否存在"标记
    users_load(); // [ADD] 从 LBA 200 尝试载入持久化账户表，失败静默保留默认
    if (ata_disk_present()) { // [ADD] 蓝字日志：有磁盘
        vga_print("[ATA] user table loaded from disk\n", VGA_BLUE, VGA_BLACK); // [ADD]
    } else { // [ADD] 蓝字日志：无磁盘（如从 ISO 启动）
        vga_print("[ATA] no disk, using defaults\n", VGA_BLUE, VGA_BLACK); // [ADD]
    } // [ADD]

    for (;;) {
        login_screen();
        ramfs_chdir("~"); // [ADD] 普通用户进自己家目录，root 进 /root；失败静默保持在 /
        shell_run();
    }
}

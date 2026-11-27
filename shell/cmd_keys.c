/* cmd_keys.c - keys：按键诊断。
 *
 * 真机上"某个键按了没反应"时，先看这里：扫描码/用法码有没有进内核。
 * 计数涨了 = 键到了，问题在上层（行编辑 / 渲染）；计数不涨 = 键根本没到驱动。
 */

#include "cmd_keys.h"

#include "keyboard.h"
#include "xhci.h"
#include "shell.h"   /* sh_print / sh_print_u32 / sh_newline */

static void put_hex2(uint32_t v)
{
    static const char hexd[] = "0123456789abcdef";
    char b[5];

    b[0] = '0';
    b[1] = 'x';
    b[2] = hexd[(v >> 4) & 0xFu];
    b[3] = hexd[v & 0xFu];
    b[4] = '\0';
    sh_print(SH_PLAIN, b);
}

int cmd_keys(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    sh_print(SH_INFO, "keys");
    sh_print(SH_PLAIN, ": ps/2 codes ");
    sh_print_u32(SH_PLAIN, keyboard_stat_ps2_codes());
    sh_print(SH_PLAIN, ", last ");
    put_hex2(keyboard_stat_last_code());

    sh_print(SH_PLAIN, " | special ");
    sh_print_u32(SH_PLAIN, keyboard_stat_special());
    sh_print(SH_PLAIN, ", del ");
    sh_print_u32(SH_PLAIN, keyboard_stat_del());

    sh_print(SH_PLAIN, " | chars ");
    sh_print_u32(SH_PLAIN, keyboard_stat_chars());

    sh_print(SH_PLAIN, " | usb ready ");
    sh_print_u32(SH_PLAIN, (uint32_t)usb_kbd_ready());
    sh_print(SH_PLAIN, " last usage ");
    put_hex2(xhci_last_key());
    sh_newline();

    return SHELL_CONTINUE;
}

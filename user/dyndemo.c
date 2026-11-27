/* dyndemo.c - N4.2b：带 PT_INTERP 的主程序。
 * 主程序本身不会执行；内核应当先把它装进来，再把控制权交给 interp。 */

__asm__(
    ".section .interp,\"a\"\n"
    ".asciz \"/lib/interp.elf\"\n"
    ".previous\n"
);

void _start(void)
{
    for (;;) {
        __asm__ volatile("hlt");
    }
}

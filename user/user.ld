/* user.ld - 用户态程序的链接脚本，把自己链到进程私有窗口的起点 0x40000000。
 * 为什么是这个地址：M5 的 vmm.c 把每进程的私有窗口固定放在 1GB 处（VMM_USER_BASE），第一页放代码。
 * 用户程序必须"生在"这个地址上，.rodata 里的字符串指针这类绝对地址，搬进进程之后才依然有效。
 * 这也是 ET_EXEC 的特点（固定装载地址），PIE 和动态链接是后来的事。 */

ENTRY(_start)

/* N4.2a：把 ELF 文件头和程序头一起装进第一个 PT_LOAD（FILEHDR PHDRS）。
 * Linux 的 AT_PHDR 指向内存里的程序头表；如果头不在任何 PT_LOAD 里，
 * glibc/ld.so 读 AT_PHDR 就会读到代码而不是 phdr。 */
PHDRS
{
    all PT_LOAD FILEHDR PHDRS FLAGS(7);
}

SECTIONS
{
    . = 0x40000000 + SIZEOF_HEADERS;

    .text : {
        *(.text*)
    } :all

    .rodata : {
        *(.rodata*)
    } :all

    .data : {
        *(.data*)
    } :all

    .bss : {
        *(COMMON)
        *(.bss*)
    } :all

    /DISCARD/ : {
        *(.comment) *(.note*) *(.eh_frame*)
    }
}

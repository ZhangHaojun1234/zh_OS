/* dyn.ld - N4.2b：带 PT_INTERP 的测试可执行文件。
 * 主程序仍是固定地址 ET_EXEC；真正的入口不跑，交给 interp 验证交棒。 */

ENTRY(_start)

PHDRS
{
    interp PT_INTERP;
    all    PT_LOAD FILEHDR PHDRS FLAGS(7);
}

SECTIONS
{
    . = 0x40000000 + SIZEOF_HEADERS;

    .interp : {
        *(.interp)
    } :interp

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

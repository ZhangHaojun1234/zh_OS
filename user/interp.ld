/* interp.ld - N4.2b：测试用 interpreter，固定装在 0x40080000。
 * 不用 ET_DYN，先把 PT_INTERP 交棒和 auxv 的 AT_BASE/AT_ENTRY 跑通。 */

ENTRY(_start)

PHDRS
{
    all PT_LOAD FILEHDR PHDRS FLAGS(7);
}

SECTIONS
{
    . = 0x40080000 + SIZEOF_HEADERS;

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

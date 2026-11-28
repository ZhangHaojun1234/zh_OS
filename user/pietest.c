/* [N6] 最小动态 PIE：ET_DYN + PT_INTERP + DT_NEEDED libc.so.6。
 * 用来隔离 elf_load_node / ld.so@1GB / 文件页按需这条通路：
 * 它要是也崩，问题在通路；它要是跑通，才轮到怀疑 chrome 本身。 */
#include <stdio.h>

int g_value = 1234;

int main(int argc, char **argv)
{
    printf("pietest: argc=%d argv0=%s g=%d\n", argc, argv[0], g_value);
    return 0;
}

/* N4.2b2b：真正动态链接的 glibc 程序。
 * 由宿主机 gcc 默认链接（会带 PT_INTERP 和 DT_NEEDED libc.so.6），
 * 内核必须装 ld.so + libc 后把控制权交给 ld.so。 */
#include <stdio.h>

int main(void)
{
    puts("N4.2b2b dynamic glibc: main() reached via ld.so");
    return 0;
}

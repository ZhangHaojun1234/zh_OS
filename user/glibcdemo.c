/* glibcdemo.c - N4.2b2a：第一个真正的静态 glibc 程序。
 * 不是 -nostdlib 自己写 _start，而是走 glibc 的 __libc_start_main。 */

#include <stdio.h>

int main(void)
{
    puts("N4.2b2a: static glibc reached main()");
    return 0;
}

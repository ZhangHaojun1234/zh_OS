/* piedemo.c - N4.1：第一个 ET_DYN（static PIE）用户程序。
 *
 * 它不是链接到固定地址 0x40000000 的 ET_EXEC，而是链接到 0；内核把它整体
 * 搬到用户窗口起点，并在进 ring3 前处理 .rela.dyn 里的 R_X86_64_RELATIVE。
 * 这里故意放一个函数指针，让链接器产生一条相对重定位；如果内核没改那条
 * 指针，调用就会跳到错误的地址。
 */

typedef unsigned long u64;

#define LX_WRITE 1ul
#define LX_EXIT  60ul

static long sys_call(u64 nr, u64 a1, u64 a2, u64 a3)
{
    long ret;

    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return ret;
}

static void say(const char *s, unsigned long n)
{
    (void)sys_call(LX_WRITE, 1u, (u64)(unsigned long)s, (u64)n);
}

static int target(void)
{
    return 7;
}

/* volatile 防止 -O2 把这次调用折成常量；这个指针必须有重定位。 */
int (*volatile g_target)(void) = target;

void _start(void)
{
    say("N4 PIE: entry reached\n", 22u);

    if (g_target() != 7) {
        say("N4 PIE FAIL: relative relocation did not run\n", 46u);
        (void)sys_call(LX_EXIT, 1u, 0u, 0u);
        for (;;) {
            __asm__ volatile("hlt");
        }
    }

    say("N4 PIE PASS: ET_DYN loaded, R_X86_64_RELATIVE applied\n", 56u);
    (void)sys_call(LX_EXIT, 0u, 0u, 0u);
    for (;;) {
        __asm__ volatile("hlt");
    }
}

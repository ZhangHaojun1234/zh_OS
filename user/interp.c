/* interp.c - N4.2b：测试用 interpreter。固定装在 0x40080000。
 * 它不负责共享库；只验证内核把 AT_BASE/AT_ENTRY/AT_PHDR 交给 interpreter。 */

typedef unsigned long u64;

#define LX_WRITE 1ul
#define LX_EXIT  60ul

#define AT_NULL   0ul
#define AT_PHDR   3ul
#define AT_PHENT  4ul
#define AT_PHNUM  5ul
#define AT_PAGESZ 6ul
#define AT_BASE   7ul
#define AT_ENTRY  9ul
#define AT_EXECFN 31ul

#define INTERP_BASE 0x40080000ul

void _start(void);
void interp_main(u64 *sp);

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

void interp_main(u64 *sp)
{
    u64 argc = sp[0];
    char **argv = (char **)(void *)(sp + 1u);
    char **envp = argv + argc + 1u;
    u64 *aux;
    u64 phdr = 0u, phent = 0u, phnum = 0u, pagesz = 0u;
    u64 base = 0u, entry = 0u, execfn = 0u;
    unsigned int phdr_type = 0u;
    int ok;

    while (*envp != (char *)0) {
        ++envp;
    }
    aux = (u64 *)(void *)(envp + 1u);
    for (; aux[0] != AT_NULL; aux += 2u) {
        switch (aux[0]) {
        case AT_PHDR:   phdr = aux[1]; break;
        case AT_PHENT:  phent = aux[1]; break;
        case AT_PHNUM:  phnum = aux[1]; break;
        case AT_PAGESZ: pagesz = aux[1]; break;
        case AT_BASE:   base = aux[1]; break;
        case AT_ENTRY:  entry = aux[1]; break;
        case AT_EXECFN: execfn = aux[1]; break;
        default: break;
        }
    }
    if (phdr != 0u) {
        phdr_type = *(volatile unsigned int *)(unsigned long)phdr;
    }

    ok = (argc >= 1u && pagesz == 4096u && phent == 56u && phnum != 0u &&
          base == INTERP_BASE && entry >= 0x40000000ul && entry < 0x40200000ul &&
          phdr >= 0x40000000ul && phdr < 0x40200000ul &&
          phdr_type == 3u && execfn != 0u);   /* 主程序第一个 phdr 是 PT_INTERP */

    if (ok) {
        say("N4.2b PASS\n", 11u);
        (void)sys_call(LX_EXIT, 0u, 0u, 0u);
    } else {
        say("N4.2b FAIL: interp handoff layout is wrong\n", 44u);
        (void)sys_call(LX_EXIT, 1u, 0u, 0u);
    }
    for (;;) {
        __asm__ volatile("hlt");
    }
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile("mov %rsp, %rdi\n\tcall interp_main\n\thlt");
}

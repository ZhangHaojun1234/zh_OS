/* auxdemo.c - N4.2a：从内核铺好的 Linux 初始栈读取 argc/argv/auxv。 */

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

void _start(void);
void aux_main(u64 *sp);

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

void aux_main(u64 *sp)
{
    u64 argc = sp[0];
    char **argv = (char **)(void *)(sp + 1u);
    char **envp = argv + argc + 1u;
    u64 *aux;
    u64 entry = 0u, phdr = 0u, phnum = 0u, phent = 0u, base = 1u, pagesz = 0u;
    u64 execfn = 0u;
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

    ok = (argc == 1u && pagesz == 4096u && phent == 56u && phnum != 0u &&
          phdr != 0u && entry == (u64)(unsigned long)&_start &&
          base == 0u && execfn != 0u);
    if (phdr != 0u) {
        /* AT_PHDR 必须真的指向内存里的程序头表，而不是文件偏移或别的地方。 */
        phdr_type = *(volatile unsigned int *)(unsigned long)phdr;
        ok = ok && (phdr_type == 1u);   /* p_type == PT_LOAD */
    }

    if (ok) {
        say("N4.2a PASS\n", 11u);
        (void)sys_call(LX_EXIT, 0u, 0u, 0u);
    } else {
        say("N4.2a FAIL: initial stack layout is wrong\n", 42u);
        (void)sys_call(LX_EXIT, 1u, 0u, 0u);
    }
    for (;;) {
        __asm__ volatile("hlt");
    }
}

/* C 函数一进来就有 push rbp，读到的 rsp 已经不是初始栈顶。
 * 用 naked 壳先把初始 rsp 原样交给 aux_main。 */
__attribute__((naked)) void _start(void)
{
    __asm__ volatile("mov %rsp, %rdi\n\tcall aux_main\n\thlt");
}

/* cmd_syscall64.c - N1.1：用 syscall 指令进内核再回 ring3 */

#include "cmd_syscall64.h"

#include "shell.h"
#include "../kernel/syscall64.h"

int cmd_syscall64(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_self_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64task(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_task_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64linux(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_linux_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64thread(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_thread_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64futex(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_futex_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64tls(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_tls_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64mmap(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_mmap_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64file(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_file_test();

    return SHELL_CONTINUE;
}

int cmd_syscall64memfd(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    syscall64_memfd_test();

    return SHELL_CONTINUE;
}

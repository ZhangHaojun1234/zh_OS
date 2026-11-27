/* cmd_syscall64.h - N1.1 x86_64 syscall 自检命令 */

#ifndef ZH_OS_CMD_SYSCALL64_H
#define ZH_OS_CMD_SYSCALL64_H

int cmd_syscall64(int argc, char **argv);
int cmd_syscall64task(int argc, char **argv);
int cmd_syscall64linux(int argc, char **argv);
int cmd_syscall64thread(int argc, char **argv);
int cmd_syscall64futex(int argc, char **argv);
int cmd_syscall64tls(int argc, char **argv);
int cmd_syscall64mmap(int argc, char **argv);
int cmd_syscall64file(int argc, char **argv);
int cmd_syscall64memfd(int argc, char **argv);

#endif

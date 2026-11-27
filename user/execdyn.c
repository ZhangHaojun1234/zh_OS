/* N5.3 正式验收：动态 glibc 程序经过 fork + execve 后由 ld.so 装起来，
 * 真正进入 glibc 的 main()，子进程 exit(7)，父进程 wait4 收到 7。 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

static const char kpath[] = "/bin/execdyn.elf";

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "child") == 0) {
        printf("N5.3 child: in glibc main, argc=%d argv[0]=%s, exit 7\n",
               argc, argv[0]);
        fflush(stdout);
        _exit(7);
    }

    printf("N5.3 parent: in glibc main, fork+execve %s\n", kpath);
    fflush(stdout);

    long pid = fork();
    if (pid == 0) {
        char *args[3];
        args[0] = (char *)"execdyn";
        args[1] = (char *)"child";
        args[2] = (char *)0;
        execve(kpath, args, (char **)0);
        printf("N5.3 child: execve failed\n");
        fflush(stdout);
        _exit(98);
    }
    if (pid < 0) {
        printf("N5.3 parent: fork failed\n");
        fflush(stdout);
        return 97;
    }

    int st = 0;
    long r = waitpid((int)pid, &st, 0);
    printf("N5.3 parent: waitpid=%ld status=%d code=%d\n",
           r, st, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 7) {
        printf("N5.3 PASS: Linux execve dynamic ELF + wait4 OK\n");
        fflush(stdout);
        return 0;
    }
    printf("N5.3 FAIL: exit code=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    fflush(stdout);
    return 1;
}

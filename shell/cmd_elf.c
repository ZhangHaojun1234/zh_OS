/* cmd_elf.c - M6 的 elf 命令：解析嵌进来的 hello.elf，装载、进 ring3 跑、回来校验 */

#include "cmd_elf.h"

#include "shell.h"
#include "../kernel/elf.h"
#include "../kernel/syscall.h"   /* [ADD] M7：syscall_set_write_log() */
#include "../fs/ramfs.h"   /* [ADD] M8：按路径读 ELF */
#include "../kernel/task.h"
#include "../kernel/syscall64.h"   /* [N4] 普通 ELF 走 Linux ABI */
#include "../kernel/vmm.h"         /* [N6] vmm_file_fault_count() */
#include "../fs/pakfs.h"           /* [N6] 磁盘 pak 镜像挂载 */
#include "../drivers/ata.h"        /* [N6] ata_read_sector_slave 诊断 */
#include "../drivers/pit.h"        /* [N6] tick 打点：量装载/运行各花多久 */

/*
 * build.sh 用 ld -r -b binary hello.elf 把这个 ELF 原样嵌成内核里的一个目标文件，链接器会
 * 自动生成三个符号：_start / _end / _size。相当于 Linux 的 initrd，内核镜像里带着文件内容，
 * 但没有文件系统。
 */
extern const uint8_t _binary_hello_elf_start[];
extern const uint8_t _binary_hello_elf_end[];
extern const uint8_t _binary_forkdemo_elf_start[];
extern const uint8_t _binary_forkdemo_elf_end[];
extern const uint8_t _binary_piedemo_elf_start[];   /* [ADD] N4.1 */
extern const uint8_t _binary_piedemo_elf_end[];
extern const uint8_t _binary_pietest_elf_start[];   /* [ADD] N6：动态 PIE 隔离实验 */
extern const uint8_t _binary_pietest_elf_end[];
extern const uint8_t _binary_auxdemo_elf_start[];   /* [ADD] N4.2a */
extern const uint8_t _binary_auxdemo_elf_end[];
extern const uint8_t _binary_dyndemo_elf_start[];   /* [ADD] N4.2b */
extern const uint8_t _binary_dyndemo_elf_end[];
extern const uint8_t _binary_interp_elf_start[];    /* [ADD] N4.2b */
extern const uint8_t _binary_interp_elf_end[];
extern const uint8_t _binary_glibcdemo_elf_start[]; /* [ADD] N4.2b2a */
extern const uint8_t _binary_glibcdemo_elf_end[];
extern const uint8_t _binary_dynglibc_elf_start[];  /* [ADD] N4.2b2b2 */
extern const uint8_t _binary_dynglibc_elf_end[];
extern const uint8_t _binary_pthreaddemo_elf_start[]; /* [ADD] N5.1 */
extern const uint8_t _binary_pthreaddemo_elf_end[];
extern const uint8_t _binary_pthreadbig_elf_start[];  /* [ADD] N5.2 */
extern const uint8_t _binary_pthreadbig_elf_end[];
extern const uint8_t _binary_mmapbig_elf_start[];     /* [ADD] N5.2d */
extern const uint8_t _binary_mmapbig_elf_end[];
extern const uint8_t _binary_execdyn_elf_start[];     /* [ADD] N5.3 */
extern const uint8_t _binary_execdyn_elf_end[];
extern const uint8_t _binary_nettest_elf_start[];     /* [ADD] N5.4a */
extern const uint8_t _binary_nettest_elf_end[];
extern const uint8_t _binary_dnstest_elf_start[];     /* [ADD] N5.4b */
extern const uint8_t _binary_dnstest_elf_end[];
extern const uint8_t _binary_eventtest_elf_start[];   /* [ADD] N5.4c */
extern const uint8_t _binary_eventtest_elf_end[];
extern const uint8_t _binary_timerfdtest_elf_start[]; /* [ADD] N5.4d */
extern const uint8_t _binary_timerfdtest_elf_end[];
extern const uint8_t _binary_sigtest_elf_start[];      /* [ADD] N5.4d */
extern const uint8_t _binary_sigtest_elf_end[];
extern const uint8_t _binary_minitest_elf_start[];     /* [ADD] N5.5 */
extern const uint8_t _binary_minitest_elf_end[];
extern const uint8_t _binary_n6sys_elf_start[];        /* [ADD] N6 */
extern const uint8_t _binary_n6sys_elf_end[];
extern const uint8_t _binary_filemap_elf_start[];      /* [ADD] N6 文件页按需 */
extern const uint8_t _binary_filemap_elf_end[];
extern const uint8_t _binary_ptest_elf_start[];       /* [ADD] N5.5b */
extern const uint8_t _binary_ptest_elf_end[];
extern void socket_debug(int on);                     /* [ADD] N5.4b */
extern const uint8_t _binary_ldso_elf_start[];      /* [ADD] N4.2b2b2 */
extern const uint8_t _binary_ldso_elf_end[];
extern const uint8_t _binary_libc_elf_start[];      /* [ADD] N4.2b2b2 */
extern const uint8_t _binary_libc_elf_end[];

static void show_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buf[19];
    uint32_t i;

    buf[0] = '0';
    buf[1] = 'x';
    for (i = 0u; i < 16u; ++i) {
        buf[2u + i] = digits[(value >> (60u - 4u * i)) & 0xFu];
    }
    buf[18] = '\0';
    sh_print(SH_PLAIN, buf);
}

/* [M7] `elf fork`：跑 forkdemo.elf，验证 fork / wait / 地址空间复制   */

static int run_forkdemo(void)
{
    const uint8_t *blob = _binary_forkdemo_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_forkdemo_elf_end - _binary_forkdemo_elf_start);
    elf_image_t img;
    const task_t *t;
    uint32_t forks;
    uint32_t waits;
    int pid;

    task_reset();
    syscall_set_write_log(0);      /* 演示程序要打十几行，关掉逐行内核日志 */

    info("M7 fork/wait demo: loading an ELF that forks and waits");
    sh_print(SH_PLAIN, "  source    : build/forkdemo.elf (user/forkdemo.c, compiled by gcc)");
    sh_newline();
    sh_print(SH_PLAIN, "  blob      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)size);
    sh_print(SH_PLAIN, " bytes");
    pid = task_create_elf("forkdemo", blob, size, &img);
    if (pid < 0) {
        err("elf fork: could not create the parent process");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  load      : segments=");
    sh_print_u32(SH_PLAIN, img.segments);
    sh_print(SH_PLAIN, "  pages=");
    sh_print_u32(SH_PLAIN, img.pages);
    sh_print(SH_PLAIN, "  .bss=");
    sh_print_u32(SH_PLAIN, img.has_bss);
    sh_newline();
    sh_print(SH_PLAIN, "  entry     : ");
    show_hex64(img.entry);
    sh_print(SH_PLAIN, "   stack top ");
    show_hex64(VMM_USER_BASE + VMM_USER_SPAN - 16u);
    sh_newline();
    plain("run: parent forks twice, each child exits with its own code,");
    plain("     and wait() blocks the parent until the child is gone.");

    task_run_all();

    t = task_lookup((uint32_t)pid);
    forks = task_fork_count();
    waits = task_wait_count();
    syscall_set_write_log(1);

    if (t == (const task_t *)0) {
        err("elf fork: the parent TCB vanished");
        return SHELL_CONTINUE;
    }

    sh_print(SH_PLAIN, "  after run        : state=");
    sh_print(SH_PLAIN, (t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, "  exit code=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->exit_code);
    sh_print(SH_PLAIN, "  forks=");
    sh_print_u32(SH_PLAIN, forks);
    sh_print(SH_PLAIN, "  waits=");
    sh_print_u32(SH_PLAIN, waits);
    sh_print(SH_PLAIN, "  faults=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->fault_vector);
    sh_newline();

    if (t->fault_vector != 0u) {
        err("elf fork: the parent died on an exception — see `tasks`");
        return SHELL_CONTINUE;
    }
    if (forks < 2u || waits < 2u) {
        err("elf fork: expected at least 2 forks and 2 waits");
        return SHELL_CONTINUE;
    }
    if (t->state != TASK_DEAD || t->exit_code != 0) {
        err("elf fork: the parent did not exit cleanly with 0");
        return SHELL_CONTINUE;
    }

    ok("M7 PASS: fork duplicated a process (address space + register frame),");
    plain("         the parent blocked in wait(), children ran and exited 11 / 22,");
    plain("         and the parent collected both codes before exiting 0.");
    return SHELL_CONTINUE;
}

/* [M8] `elf exec`：按路径从 ramfs 装载，然后让它自己 exec 掉自己      */

static uint8_t g_file_buf[64u * 1024u];

static int run_execdemo(void)
{
    const char *path = "/bin/execdemo.elf";
    uint64_t len = 0u;
    elf_image_t img;
    const task_t *t;
    int rc;
    int pid;

    task_reset();
    syscall_set_write_log(0);   /* 演示有十几行输出，关掉逐行 sys_write 日志 */

    info("M8 exec demo: load /bin/execdemo.elf from ramfs, it will exec /bin/hello.elf");
    rc = ramfs_read_file(path, g_file_buf, (uint64_t)sizeof(g_file_buf), &len);
    if (rc != RAMFS_OK) {
        err("elf exec: cannot open the file");
        plain(ramfs_strerror(rc));
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  opened    : ");
    sh_print(SH_PLAIN, path);
    sh_print(SH_PLAIN, "  ");
    sh_print_u32(SH_PLAIN, (uint32_t)len);
    sh_println(SH_PLAIN, " bytes  (read by path, no fd table yet)");

    pid = task_create_elf("execdemo", g_file_buf, len, &img);
    if (pid < 0) {
        err("elf exec: could not create the process");
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  created   : pid ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_print(SH_PLAIN, "  entry ");
    show_hex64(img.entry);
    sh_print(SH_PLAIN, "  pages ");
    sh_print_u32(SH_PLAIN, img.pages);
    sh_newline();
    plain("run: the process will print its pid, then replace itself via exec()");

    task_run_all();

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0) {
        err("elf exec: the TCB vanished");
        return SHELL_CONTINUE;
    }

    sh_print(SH_PLAIN, "  after run        : pid ");
    sh_print_u32(SH_PLAIN, t->pid);
    sh_print(SH_PLAIN, "  state=");
    sh_print(SH_PLAIN, (t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, "  exit code=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->exit_code);
    sh_print(SH_PLAIN, "  execs=");
    sh_print_u32(SH_PLAIN, task_exec_count());
    sh_print(SH_PLAIN, "  faults=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->fault_vector);
    sh_newline();

    if (t->fault_vector != 0u) {
        err("elf exec: the task died on an exception");
        return SHELL_CONTINUE;
    }
    if (task_exec_count() < 1u) {
        err("elf exec: exec() was never performed");
        return SHELL_CONTINUE;
    }
    if (t->exit_code != 42) {
        err("elf exec: exit code is not 42 — the NEW image did not run");
        return SHELL_CONTINUE;
    }

    ok("M8 PASS: exec() opened an ELF by path from ramfs, built a fresh");
    plain("         space, replaced the running image in place (same pid), and the");
    plain("         new program exited 42 -- the old program never came back.");
    return SHELL_CONTINUE;
}

/* [N4.1] `elf pie`：装载一个 ET_DYN，内核处理相对重定位后进 ring3。 */
static int run_piedemo(void)
{
    const uint8_t *blob = _binary_piedemo_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_piedemo_elf_end - _binary_piedemo_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);

    info("N4.1 PIE: load an ET_DYN (static PIE) and apply relative relocations");
    sh_print(SH_PLAIN, "  source    : build/piedemo.elf (user/piedemo.c)");
    sh_newline();
    sh_print(SH_PLAIN, "  blob      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)size);
    sh_println(SH_PLAIN, " bytes");

    pid = task_create_elf("piedemo", blob, size, &img);
    if (pid < 0) {
        err("elf pie: could not create the PIE process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    sh_print(SH_PLAIN, "  load      : ET_DYN=");
    sh_print_u32(SH_PLAIN, img.is_pie);
    sh_print(SH_PLAIN, "  bias=");
    show_hex64(img.load_bias);
    sh_print(SH_PLAIN, "  entry=");
    show_hex64(img.entry);
    sh_print(SH_PLAIN, "  relocs=");
    sh_print_u32(SH_PLAIN, img.relocs);
    sh_print(SH_PLAIN, "  unsupported=");
    sh_print_u32(SH_PLAIN, img.unsupported_relocs);
    sh_newline();
    plain("run: the PIE checks a function pointer that only works after RELATIVE relocation");

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);

    t = task_lookup((uint32_t)pid);
    syscall_set_write_log(1);
    if (t == (const task_t *)0) {
        err("elf pie: the TCB vanished");
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  after run        : state=");
    sh_print(SH_PLAIN, (t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, "  exit code=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->exit_code);
    sh_print(SH_PLAIN, "  faults=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->fault_vector);
    sh_newline();

    if (t->fault_vector != 0u) {
        err("elf pie: the PIE died on an exception");
        return SHELL_CONTINUE;
    }
    if (img.is_pie == 0u || img.relocs == 0u) {
        err("elf pie: loader did not identify/handle the PIE relocation");
        return SHELL_CONTINUE;
    }
    if (t->state != TASK_DEAD || t->exit_code != 0) {
        err("elf pie: the PIE did not exit 0");
        return SHELL_CONTINUE;
    }

    ok("N4.1 PASS: ET_DYN loaded at a bias, R_X86_64_RELATIVE applied, PIE exited 0");
    return SHELL_CONTINUE;
}

/* [N4.2a] `elf aux`：验证 Linux 初始栈（argc/argv/envp/auxv）。 */
static int run_auxdemo(void)
{
    const uint8_t *blob = _binary_auxdemo_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_auxdemo_elf_end - _binary_auxdemo_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N4.2a initial stack: argc/argv/envp/auxv");
    pid = task_create_elf("auxdemo", blob, size, &img);
    if (pid < 0) {
        err("elf aux: could not create the process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  entry=");
    show_hex64(img.entry);
    sh_print(SH_PLAIN, "  phdr=");
    show_hex64(img.phdr);
    sh_print(SH_PLAIN, "  phnum=");
    sh_print_u32(SH_PLAIN, img.phnum);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        err("elf aux: initial stack test did not exit 0");
        return SHELL_CONTINUE;
    }
    ok("N4.2a PASS: argc/argv/envp/auxv laid out on the Linux initial stack");
    return SHELL_CONTINUE;
}

/* [N4.2b] `elf dyn`：主程序带 PT_INTERP，内核先装 interp，再从 interp 入口进 ring3。 */
static int run_dyndemo(void)
{
    const uint8_t *blob = _binary_dyndemo_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_dyndemo_elf_end - _binary_dyndemo_elf_start);
    const uint8_t *interp = _binary_interp_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_interp_elf_end - _binary_interp_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N4.2b PT_INTERP: load main, then hand control to /lib/interp.elf");
    pid = task_create_elf_dyn("dyndemo", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf dyn: could not create the process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  main entry=");
    show_hex64(img.main_entry);
    sh_print(SH_PLAIN, "  interp base=");
    show_hex64(img.interp_base);
    sh_print(SH_PLAIN, "  interp entry=");
    show_hex64(img.interp_entry);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        err("elf dyn: interpreter handoff did not exit 0");
        return SHELL_CONTINUE;
    }
    ok("N4.2b PASS: PT_INTERP loaded, AT_BASE/AT_ENTRY handed to the interpreter");
    return SHELL_CONTINUE;
}

/* [N4.2b2a] `elf glibc`：真正的静态 glibc 程序，验证 __libc_start_main。 */
static int run_glibcdemo(void)
{
    const uint8_t *blob = _binary_glibcdemo_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_glibcdemo_elf_end - _binary_glibcdemo_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N4.2b2a static glibc: linking libc.a, running __libc_start_main");
    pid = task_create_elf("glibcdemo", blob, size, &img);
    if (pid < 0) {
        err("elf glibc: could not create the process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  entry=");
    show_hex64(img.entry);
    sh_print(SH_PLAIN, "  segments=");
    sh_print_u32(SH_PLAIN, img.segments);
    sh_print(SH_PLAIN, "  pages=");
    sh_print_u32(SH_PLAIN, img.pages);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        err("elf glibc: static glibc did not exit 0");
        return SHELL_CONTINUE;
    }
    ok("N4.2b2a PASS: static glibc reached main() and returned 0");
    return SHELL_CONTINUE;
}

/* [N4.2b2b2] `elf so`：真正动态链接的 glibc 程序，带真 ld.so 交棒。
 * 这一版先看 ld.so 能不能起来；libc 的 DT_NEEDED/文件 mmap 还没接。 */
static int run_dynso(void)
{
    const uint8_t *blob = _binary_dynglibc_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_dynglibc_elf_end - _binary_dynglibc_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N4.2b2b2 dynamic glibc: load main + real ld.so, hand off to ld.so");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();

    /* 把嵌入的真 libc 放进 ramfs，让 ld.so 能按 /lib/libc.so.6 打开。 */
    {
        const uint64_t libc_size =
            (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
        int irc = ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size);
        if (irc != RAMFS_OK) {
            err("elf so: cannot install /lib/libc.so.6 into ramfs");
            plain(ramfs_strerror(irc));
            syscall_set_write_log(1);
            return SHELL_CONTINUE;
        }
        sh_print(SH_PLAIN, "  libc file  : /lib/libc.so.6  ");
        sh_print_u32(SH_PLAIN, (uint32_t)libc_size);
        sh_println(SH_PLAIN, " bytes");
    }

    pid = task_create_elf_dyn("dynglibc", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf so: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  main entry=");
    show_hex64(img.main_entry);
    sh_print(SH_PLAIN, "  ld.so base=");
    show_hex64(img.interp_base);
    sh_print(SH_PLAIN, "  ld.so entry=");
    show_hex64(img.interp_entry);
    sh_newline();
    sh_print(SH_PLAIN, "  ld.so blob=");
    sh_print_u32(SH_PLAIN, (uint32_t)interp_size);
    sh_print(SH_PLAIN, " bytes  main=");
    sh_print_u32(SH_PLAIN, (uint32_t)size);
    sh_println(SH_PLAIN, " bytes");

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf so: ld.so handoff did not reach clean exit 0");
        return SHELL_CONTINUE;
    }
    ok("N4.2b2b2 PASS: real ld.so loaded and the dynamic program exited 0");
    return SHELL_CONTINUE;
}

/* [N5.1] `elf pthread`：动态 glibc 的 pthread_create / join。 */
static int run_pthreaddemo(void)
{
    const uint8_t *blob = _binary_pthreaddemo_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_pthreaddemo_elf_end - _binary_pthreaddemo_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.1 pthread: dynamic glibc create/join");
    syscall64_set_trace(0);

    if (ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf pthread: cannot install /lib/libc.so.6");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("pthreaddemo", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf pthread: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  entry=");
    show_hex64(img.main_entry);
    sh_print(SH_PLAIN, "  ld.so=");
    show_hex64(img.interp_base);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        syscall64_mmap_dump();      /* [ADD] N5.5b：看 pthread 的 mmap 请求与返回 */
        err("elf pthread: thread test did not reach clean exit 0");
        return SHELL_CONTINUE;
    }
    ok("N5.1 PASS: dynamic glibc pthread_create/join reached clean exit 0");
    return SHELL_CONTINUE;
}

/* [N5.2] `elf pthreadbig`：默认 8MB 线程栈。 */
static int run_pthreadbig(void)
{
    const uint8_t *blob = _binary_pthreadbig_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_pthreadbig_elf_end - _binary_pthreadbig_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.2 pthread: default 8MB thread stack");
    syscall64_set_trace(0);

    if (ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf pthreadbig: cannot install /lib/libc.so.6");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("pthreadbig", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf pthreadbig: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  entry=");
    show_hex64(img.main_entry);
    sh_print(SH_PLAIN, "  ld.so=");
    show_hex64(img.interp_base);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf pthreadbig: default stack test did not reach clean exit 0");
        return SHELL_CONTINUE;
    }
    ok("N5.2 PASS: default 8MB pthread stack reached clean exit 0");
    return SHELL_CONTINUE;
}

/* [N5.2d] `elf mmapbig`：1GB/2GB PROT_NONE 高区保留 + mprotect + munmap。 */
static int run_mmapbig(void)
{
    const uint8_t *blob = _binary_mmapbig_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_mmapbig_elf_end - _binary_mmapbig_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.2d mmap: 16TB high arena, 1GB/2GB PROT_NONE reservations");
    syscall64_set_trace(0);

    if (ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf mmapbig: cannot install /lib/libc.so.6");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("mmapbig", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf mmapbig: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf mmapbig: high arena test did not reach clean exit 0");
        return SHELL_CONTINUE;
    }
    ok("N5.2d PASS: 16TB high VA reservations + lazy PT + mprotect + munmap OK");
    return SHELL_CONTINUE;
}

/* [N5.4a] `elf nettest`：ring3 用 glibc 的 socket 面走真实 TCP。 */
static int run_nettest(void)
{
    const uint8_t *blob = _binary_nettest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_nettest_elf_end - _binary_nettest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.4a socket: ring3 glibc socket()/connect()/send()/recv() over e1000");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf nettest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf nettest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("nettest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf nettest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf nettest: socket test did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.4a PASS: ring3 socket + TCP send/recv over e1000");
    return SHELL_CONTINUE;
}

/* [N5.4b] `elf dnstest`：glibc 的 getaddrinfo 走 UDP DNS。 */
static int run_dnstest(void)
{
    const uint8_t *blob = _binary_dnstest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_dnstest_elf_end - _binary_dnstest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.4b DNS: glibc getaddrinfo -> SOCK_DGRAM -> UDP 53 -> poll");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(1);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf dnstest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf dnstest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("dnstest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf dnstest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf dnstest: DNS test did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.4b PASS: glibc getaddrinfo over ring3 UDP + DNS");
    return SHELL_CONTINUE;
}

/* [N5.4c] `elf eventtest`：epoll + eventfd，Chromium 的消息循环底座。 */
static int run_eventtest(void)
{
    const uint8_t *blob = _binary_eventtest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_eventtest_elf_end - _binary_eventtest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.4c epoll: epoll_create1 -> epoll_ctl -> epoll_wait + eventfd");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf eventtest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf eventtest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("eventtest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf eventtest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf eventtest: epoll test did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.4c PASS: epoll + eventfd ready for the Chromium message loop");
    return SHELL_CONTINUE;
}

/* [N5.4d] `elf timerfdtest`：Chromium 的 base::Timer 底座。 */
static int run_timerfdtest(void)
{
    const uint8_t *blob = _binary_timerfdtest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_timerfdtest_elf_end - _binary_timerfdtest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.4d timerfd: create -> settime(one-shot/periodic) -> epoll -> read -> disarm");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf timerfdtest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf timerfdtest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("timerfdtest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf timerfdtest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf timerfdtest: timerfd test did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.4d PASS: timerfd ready for Chromium base::Timer");
    return SHELL_CONTINUE;
}

/* [N5.4d] `elf sigtest`：glibc sigaction / sigprocmask / sigaltstack / rt_sigreturn。 */
static int run_sigtest(void)
{
    const uint8_t *blob = _binary_sigtest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_sigtest_elf_end - _binary_sigtest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.4d signal: sigaction -> raise -> handler -> __restore_rt -> rt_sigreturn");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf sigtest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf sigtest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("sigtest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf sigtest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_print(SH_PLAIN, "  fault_rip=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_rip : 0u));
        sh_newline();
        err("elf sigtest: signal test did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.4d PASS: glibc signal delivery ready");
    return SHELL_CONTINUE;
}

/* [N5.5] `elf minitest`：Chromium 启动前置的小 syscall 面。 */
static int run_minitest(void)
{
    const uint8_t *blob = _binary_minitest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_minitest_elf_end - _binary_minitest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.5 startup: getrandom/prctl/affinity/sysinfo/getres/sleep/faccessat/dup3/ppoll");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf minitest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf minitest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("minitest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf minitest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf minitest: startup syscall test did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.5 PASS: Chromium startup syscall surface");
    return SHELL_CONTINUE;
}

/* [N6] `elf n6sys`：Chromium 启动面的第二批 syscall。
 * readv / ioctl / fcntl / dup / getcwd / statfs / mincore / capget / rlimit / time，
 * 全部走 syscall(NR_xxx) 直调，确保命中内核新加的那条路径。 */
static int run_n6sys(void)
{
    const uint8_t *blob = _binary_n6sys_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_n6sys_elf_end - _binary_n6sys_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N6 batch2: readv/ioctl/fcntl/getcwd/statfs/mincore/cap/rlimit/time");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf n6sys: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf n6sys: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("n6sys", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf n6sys: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf n6sys: startup batch 2 did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    ok("N6 PASS: Chromium startup syscall surface batch 2");
    return SHELL_CONTINUE;
}

/* [N6] `elf filemap`：文件页按需映射。程序只碰 3 页，跑完这里打印内核缺页计数：
 * 老的逐页预拷贝是 0（根本没走缺页），按需应该是 3。 */
static int run_filemap(void)
{
    const uint8_t *blob = _binary_filemap_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_filemap_elf_end - _binary_filemap_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N6 filemap: on-demand file pages (touch 3 pages of libc)");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf filemap: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf filemap: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("filemap", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf filemap: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    t = task_lookup((uint32_t)pid);
    sh_print(SH_PLAIN, "  file page faults  : ");
    sh_print_u32(SH_PLAIN, vmm_file_fault_count());
    sh_newline();

    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf filemap: on-demand file pages did not exit cleanly (expected 0)");
        return SHELL_CONTINUE;
    }
    if (vmm_file_fault_count() != 3u) {
        err("elf filemap: expected 3 file page faults, see the number above");
        return SHELL_CONTINUE;
    }
    ok("N6 PASS: on-demand file pages (3 faults for 3 touched pages)");
    return SHELL_CONTINUE;
}

/* [N6] `elf pak`：从第二块盘（IDE0 slave，LBA 0）挂 pak 镜像，验证「只建节点、
 * 内容留在盘上」这条路。读内容时 ramfs_node_read_at 现场发 ATA 读。 */
static int run_pakfs(void)
{
    int n;
    ramfs_node_t *node;
    uint64_t got;
    uint8_t buf[256];

    info("N6 pak: mount the second disk (IDE0 slave, LBA 0) at /chrome");
    {
        int mk = ramfs_register_dir("/chrome");
        sh_print(SH_PLAIN, "  mkdir /chrome     : rc=");
        sh_print_u32(SH_PLAIN, (uint32_t)mk);
        sh_newline();
    }
    {
        uint8_t raw[512];
        int rc = ata_read_sector_slave(0u, raw);
        uint32_t i;
        static const char hexd[] = "0123456789abcdef";
        char hx[3];
        sh_print(SH_PLAIN, "  ata slave lba0    : rc=");
        sh_print_u32(SH_PLAIN, (uint32_t)rc);
        sh_print(SH_PLAIN, "  hex=");
        for (i = 0u; i < 16u; ++i) {
            hx[0] = hexd[(raw[i] >> 4) & 0x0Fu];
            hx[1] = hexd[raw[i] & 0x0Fu];
            hx[2] = '\0';
            sh_print(SH_PLAIN, hx);
            sh_print(SH_PLAIN, " ");
        }
        sh_newline();
    }
    n = pakfs_mount(0u, "/chrome");
    if (n <= 0) {
        sh_print(SH_PLAIN, "  mount rc          : ");
        sh_print_u32(SH_PLAIN, (uint32_t)n);
        sh_newline();
        err("elf pak: mount failed (see the rc above: -2 disk, -3 magic, -4 count, -5 entry, -6 mkdir, -7 register)");
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  mounted files     : ");
    sh_print_u32(SH_PLAIN, (uint32_t)n);
    sh_newline();

    node = ramfs_lookup("/chrome/hello.txt");
    if (node == (ramfs_node_t *)0) {
        err("elf pak: /chrome/hello.txt missing");
        return SHELL_CONTINUE;
    }
    got = 0u;
    (void)ramfs_node_read_at(node, 0u, buf, 200u, &got);
    if (got >= sizeof(buf)) {
        got = sizeof(buf) - 1u;
    }
    buf[got] = '\0';
    sh_print(SH_PLAIN, "  hello.txt size    : ");
    sh_print_u32(SH_PLAIN, (uint32_t)node->size);
    sh_print(SH_PLAIN, "  bytes=");
    sh_print_u32(SH_PLAIN, (uint32_t)got);
    sh_newline();
    sh_print(SH_PLAIN, "  hello.txt content : ");
    sh_print(SH_PLAIN, (const char *)buf);
    sh_newline();

    node = ramfs_lookup("/chrome/big.bin");
    if (node == (ramfs_node_t *)0) {
        err("elf pak: /chrome/big.bin missing");
        return SHELL_CONTINUE;
    }
    got = 0u;
    (void)ramfs_node_read_at(node, 100000u, buf, 1u, &got);
    sh_print(SH_PLAIN, "  big.bin size      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)node->size);
    sh_print(SH_PLAIN, "  byte[100000]=");
    sh_print_u32(SH_PLAIN, (got == 1u) ? (uint32_t)buf[0] : 0u);
    sh_print(SH_PLAIN, " (want ");
    sh_print_u32(SH_PLAIN, (uint32_t)((100000u * 7u) & 0xFFu));
    sh_print(SH_PLAIN, ")");
    sh_newline();

    if (got != 1u || (uint32_t)buf[0] != ((100000u * 7u) & 0xFFu)) {
        err("elf pak: big.bin byte at 100000 is wrong");
        return SHELL_CONTINUE;
    }
    ok("N6 PASS: pak mount + disk-backed read");
    return SHELL_CONTINUE;
}

/* [N6] `elf ch`：真正的目标——把 chrome-headless-shell 从磁盘 pak 里按页装进
 * 地址空间并跑起来。装载阶段一帧都不多分配；之后每次缺页由 vmm_file_fault
 * 现场从盘上读 4KB。 */
/* [N6] 隔离实验二：真正动态链接的 PIE（ET_DYN）走 elf_load_node 通路。
 * 和 chrome 的差别只有体积（几百 KB vs 216MB），所以它崩不崩能直接
 * 判断问题出在"通路"还是"chrome 镜像本身"。 */
static int run_pietest(void)
{
    const uint8_t *blob = _binary_pietest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_pietest_elf_end - _binary_pietest_elf_start);
    const uint64_t ldso_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    ramfs_node_t *mainn;
    ramfs_node_t *interp;
    elf_image_t img;
    const task_t *t;
    int pid;

    info("N6 pietest: dynamic PIE (ET_DYN) through elf_load_node");
    (void)ramfs_register_dir("/bin2");
    if (ramfs_bind_file("/bin2/pietest", blob, size) != RAMFS_OK) {
        err("pietest: cannot bind the image");
        return SHELL_CONTINUE;
    }
    (void)ramfs_register_dir("/lib");
    (void)ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size);
    (void)ramfs_register_dir("/lib64");
    (void)ramfs_bind_file("/lib64/ld-linux-x86-64.so.2",
                          _binary_ldso_elf_start, ldso_size);
    mainn = ramfs_lookup("/bin2/pietest");
    interp = ramfs_lookup("/lib64/ld-linux-x86-64.so.2");
    if (mainn == (ramfs_node_t *)0 || interp == (ramfs_node_t *)0) {
        err("pietest: lookup failed");
        return SHELL_CONTINUE;
    }

    task_reset();
    syscall_set_write_log(0);
    pid = task_create_elf_node("pietest", mainn, interp,
                               (const char *const *)0, 0, &img);
    if (pid < 0) {
        err("pietest: could not create the process");
        plain(elf_last_error());
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  loaded    : segments=");
    sh_print_u32(SH_PLAIN, img.segments);
    sh_print(SH_PLAIN, " phnum=");
    sh_print_u32(SH_PLAIN, img.phnum);
    sh_print(SH_PLAIN, " phdr=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.phdr);
    sh_print(SH_PLAIN, " main=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.main_entry);
    sh_print(SH_PLAIN, " interp=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.interp_base);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    t = task_lookup((uint32_t)pid);
    sh_print(SH_PLAIN, "  after run : state=");
    sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, " exit=");
    sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
    sh_print(SH_PLAIN, " faults=");
    sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
    sh_print(SH_PLAIN, " filefaults=");
    sh_print_u32(SH_PLAIN, vmm_file_fault_count());
    sh_newline();
    return SHELL_CONTINUE;
}

/* [N6] 隔离实验：把已经能跑的 dynglibc（真 glibc ld.so + 真 libc）改走
 * elf_load_node 这条新通路。如果它也崩，说明问题在新通路（vmm_file_map /
 * ld.so 装在高区），和 chrome 的体量无关；如果它跑通，那就要单独查 chrome。 */
static int run_dy2(void)
{
    const uint8_t *blob = _binary_dynglibc_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_dynglibc_elf_end - _binary_dynglibc_elf_start);
    const uint64_t ldso_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    ramfs_node_t *mainn;
    ramfs_node_t *interp;
    elf_image_t img;
    const task_t *t;
    int pid;

    info("N6 dy2: dynglibc through elf_load_node (file-backed mmap + ld.so at 1GB)");
    (void)ramfs_register_dir("/bin2");
    if (ramfs_bind_file("/bin2/dynglibc", blob, size) != RAMFS_OK) {
        err("dy2: cannot bind /bin2/dynglibc");
        return SHELL_CONTINUE;
    }
    (void)ramfs_register_dir("/lib");
    (void)ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size);
    (void)ramfs_register_dir("/lib64");
    (void)ramfs_bind_file("/lib64/ld-linux-x86-64.so.2",
                          _binary_ldso_elf_start, ldso_size);

    mainn = ramfs_lookup("/bin2/dynglibc");
    interp = ramfs_lookup("/lib64/ld-linux-x86-64.so.2");
    if (mainn == (ramfs_node_t *)0 || interp == (ramfs_node_t *)0) {
        err("dy2: lookup failed");
        return SHELL_CONTINUE;
    }
    task_reset();
    syscall_set_write_log(0);
    pid = task_create_elf_node("dy2", mainn, interp,
                               (const char *const *)0, 0, &img);
    if (pid < 0) {
        err("dy2: could not create the process");
        plain(elf_last_error());
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  loaded    : segments=");
    sh_print_u32(SH_PLAIN, img.segments);
    sh_print(SH_PLAIN, " phnum=");
    sh_print_u32(SH_PLAIN, img.phnum);
    sh_print(SH_PLAIN, " phdr=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.phdr);
    sh_print(SH_PLAIN, " main=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.main_entry);
    sh_print(SH_PLAIN, " interp base=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.interp_base);
    sh_newline();

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    t = task_lookup((uint32_t)pid);
    sh_print(SH_PLAIN, "  after run : state=");
    sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, " exit=");
    sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
    sh_print(SH_PLAIN, " faults=");
    sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
    sh_print(SH_PLAIN, " filefaults=");
    sh_print_u32(SH_PLAIN, vmm_file_fault_count());
    sh_newline();
    return SHELL_CONTINUE;
}

/* [N6] chrome-headless-shell 的启动参数。--version 在 headless shell 上不生效，
 * 它会直接进交互模式从 stdin 读 CDP 命令（表现为内核停在 lx_idle_tick 的 hlt），
 * 所以这里直接给 --dump-dom + 一个 data: URL：不需要网卡，能让它把 DOM 打到
 * stdout 然后自己退出，正好是 N6 验收要看的那条路径。 */
/* [N6] 多进程对照：去掉 --single-process / --no-zygote，让 content 自己起
 * renderer 子进程。子进程拿 socketpair 的 fd 靠 fork 继承 + dup2，能验证
 * 我们的 fork/fd 传递这条路到底通不通。 */
static const char *const g_chrome_argv_mp[] = {
    "--no-sandbox",
    /* [N7] 多进程路线：不带 --single-process / --no-zygote，让 zygote 正常 fork 出
     * 独立地址空间的 renderer。这条路线在批次 19 之前被判过死刑（死在 ld.so reloc
     * 断言），批次 29 复测已经能跑到 chrome 时钟 216 秒。参数和单进程那份对齐，
     * 免得两条路线的结论互相污染。 */
    "--disable-gpu",
    "--use-angle=swiftshader",
    "--use-gl=angle",
    "--disable-vulkan-surface",
    "--disable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,AudioServiceOutOfProcess,WebBluetooth,Bluetooth",
    "--disable-audio-output",
    "--disable-background-networking",
    "--disable-component-update",
    "--disable-sync",
    "--disable-extensions",
    "--no-first-run",
    "--no-default-browser-check",
    "--disable-breakpad",
    "--disable-crash-reporter",
    "--enable-logging=stderr",
    "--log-level=0",
    "--timeout=20000",
    "--virtual-time-budget=5000",
    "--dump-dom",
    "data:text/html,<h1>zh_OS</h1>",
};

static const char *const g_chrome_argv[] = {
    "--no-sandbox",
    "--single-process",
    "--no-zygote",
    "--disable-gpu",
    /* [N7] ANGLE 就算 --disable-gpu，仍然会自己挑 Vulkan physical device
     * （串口里 angle_platform_impl.cc:39 "Preferred device ICD not found"），
     * 之后再去建 VkDevice 时没有任何 ICD JSON，整条线程就钉在那儿不动。
     * 强制走 SwiftShader，ANGLE 完全不碰 Vulkan。 */
    "--use-angle=swiftshader",
    "--use-gl=angle",
    "--disable-vulkan-surface",
    "--disable-breakpad",
    "--disable-crash-reporter",
    "--disable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,AudioServiceOutOfProcess,WebBluetooth,Bluetooth",
    "--disable-audio-output",
    "--disable-background-networking",
    "--disable-component-update",
    "--disable-sync",
    "--disable-extensions",
    "--no-first-run",
    "--no-default-browser-check",
    "--enable-logging=stderr",
    "--log-level=0",
        "--timeout=12000",
    "--virtual-time-budget=5000",
    "--dump-dom",
    "data:text/html,<h1>zh_OS</h1>",
};

/* [N6] 对照组：URL 换成 about:blank。如果连 about:blank 都卡死，说明瓶颈在
 * 浏览器启动/事件循环，不在 data: URL 的解析或页面加载。 */
static const char *const g_chrome_argv_blank[] = {
    "--no-sandbox",
    "--single-process",
    "--no-zygote",
    "--disable-gpu",
    "--disable-gpu-compositing",
    "--disable-software-rasterizer",
    "--disable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE",
    "--enable-logging=stderr",
    "--log-level=0",
    "--timeout=8000",
    "--dump-dom",
    "about:blank",
};

static int run_chrome(int do_run, int blank){
    /* [N6 b69] 打开 syscall trace 环：死前最后 64 个系统调用在任务终止时
     * 由 syscall64_trace_dump() 打出来（以前从未打开，dump 永远为空）。 */
    syscall64_set_trace(1);
    const char *const *argv_sel = (blank == 2) ? g_chrome_argv_mp
                                 : (blank ? g_chrome_argv_blank : g_chrome_argv);
    int argc_sel = (blank == 2) ? (int)(sizeof(g_chrome_argv_mp) / sizeof(g_chrome_argv_mp[0]))
                  : (blank ? (int)(sizeof(g_chrome_argv_blank) / sizeof(g_chrome_argv_blank[0]))
                           : (int)(sizeof(g_chrome_argv) / sizeof(g_chrome_argv[0])));
    int n;
    ramfs_node_t *mainn;
    ramfs_node_t *interp;
    elf_image_t img;
    const task_t *t;
    int pid;

    info("N6 chrome: mount chrome.pak (disk 2) and load chrome-headless-shell on demand");
    sh_print(SH_PLAIN, "  t_before_mount    : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    n = pakfs_mount(0u, "/chrome");
    sh_print(SH_PLAIN, "  t_after_mount     : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    if (n <= 0) {
        sh_print(SH_PLAIN, "  mount rc          : ");
        sh_print_u32(SH_PLAIN, (uint32_t)n);
        sh_newline();
        err("elf ch: mount failed (see the rc above)");
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  pak files         : ");
    sh_print_u32(SH_PLAIN, (uint32_t)n);
    sh_newline();
    /* [N6] ld.so 报 "libdl.so.2: Operation not permitted" 时，内核这边的
     * openat 只要 file_open 失败就一律返回 -1（也就是 EPERM），所以这行
     * 用来区分"文件根本没进 ramfs 树"和"进了但权限没过"。 */
    {
        ramfs_node_t *dl = ramfs_lookup("/chrome/libdl.so.2");
        sh_print(SH_PLAIN, "  t_a1_after_lookup : ");
        sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
        sh_newline();
        sh_print(SH_PLAIN, "  probe libdl       : ");
        if (dl == (ramfs_node_t *)0) {
            sh_println(SH_PLAIN, "MISSING");
        } else {
            sh_print(SH_PLAIN, "found size=");
            sh_print_u32(SH_PLAIN, (uint32_t)dl->size);
            sh_print(SH_PLAIN, " on_disk=");
            sh_print_u32(SH_PLAIN, (uint32_t)dl->on_disk);
            sh_newline();
        }
        {
            ramfs_node_t *n2 = (ramfs_node_t *)0;
            int rc2 = ramfs_open_check("/chrome/libdl.so.2", &n2);
            sh_print(SH_PLAIN, "  opencheck libdl   : rc=");
            sh_print_u32(SH_PLAIN, (uint32_t)rc2);
            sh_print(SH_PLAIN, " node=");
            sh_println(SH_PLAIN, (n2 != (ramfs_node_t *)0) ? "yes" : "no");
        }
        /* [N6] ld.so 报 "file too short"：直接把磁盘上读回来的前 8 个字节打出来。
         * 正常的 .so 开头是 7f 45 4c 46（\x7fELF）；打出 00 说明 pak 读取是空。 */
        if (dl != (ramfs_node_t *)0) {
            uint8_t probe[8];
            uint64_t outlen = 0u;
            uint32_t k;
            int rrc;
            for (k = 0u; k < 8u; ++k) {
                probe[k] = 0xEEu;
            }
            rrc = ramfs_node_read_at(dl, 0u, probe, 8u, &outlen);
            sh_print(SH_PLAIN, "  read libdl[0..8]  : rc=");
            sh_print_u32(SH_PLAIN, (uint32_t)rrc);
            sh_print(SH_PLAIN, " n=");
            sh_print_u32(SH_PLAIN, (uint32_t)outlen);
            sh_print(SH_PLAIN, " hex=");
            for (k = 0u; k < 8u; ++k) {
                sh_print_u32(SH_PLAIN, (uint32_t)probe[k]);
                sh_print(SH_PLAIN, " ");
            }
            sh_newline();
        }
    }

    mainn = ramfs_lookup("/chrome/chrome-headless-shell");
    sh_print(SH_PLAIN, "  t_a2_after_main   : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    if (mainn == (ramfs_node_t *)0) {
        err("elf ch: /chrome/chrome-headless-shell missing");
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  chrome size       : ");
    sh_print_u32(SH_PLAIN, (uint32_t)(mainn->size / 1024u));
    sh_print(SH_PLAIN, " KB");
    sh_newline();

    (void)ramfs_register_dir("/lib64");
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", _binary_ldso_elf_start,
                        _binary_ldso_elf_end - _binary_ldso_elf_start) != RAMFS_OK) {
        err("elf ch: cannot bind ld.so at /lib64");
        return SHELL_CONTINUE;
    }
    interp = ramfs_lookup("/lib64/ld-linux-x86-64.so.2");
    sh_print(SH_PLAIN, "  t_a3_after_ldso   : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();

    task_reset();
    syscall_set_write_log(0);   /* [N6] 关掉 sys_write 的逐条日志：ld.so 报错时会
                                 * 连写好几行，日志插在消息中间会把断言原文切碎。 */
    sh_print(SH_PLAIN, "  t_before_create   : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    pid = task_create_elf_node("/chrome/chrome-headless-shell", mainn, interp,
                               argv_sel, argc_sel, &img);
    if (pid < 0) {
        err("elf ch: could not create the chrome process");
        plain(elf_last_error());
        return SHELL_CONTINUE;
    }
    sh_print(SH_PLAIN, "  t_after_create    : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    /* [N6] 把建好的栈上 argv 原样读回来：chrome 报 "Multiple targets are not supported"
     * 说明它把某个开关当成了 URL（要么 argv 指针错，要么字符串被截断）。 */
    {
        const task_t *t0 = task_lookup((uint32_t)pid);
        if (t0 != (const task_t *)0) {
            uint64_t page_va = t0->user_sp & ~(uint64_t)0xFFFu;
            const uint64_t *sp =
                (const uint64_t *)(uintptr_t)(t0->stack_pa + (t0->user_sp - page_va));
            uint64_t argc = sp[0];
            uint64_t k;
            sh_print(SH_PLAIN, "  argv              : argc=");
            sh_print_u32(SH_PLAIN, (uint32_t)argc);
            sh_newline();
            for (k = 0u; k < argc && k < 8u; ++k) {
                uint64_t ava = sp[1u + k];
                const char *s = (const char *)(uintptr_t)
                    (t0->stack_pa + (ava - page_va));
                char b[41];
                uint32_t j;
                for (j = 0u; j < 40u; ++j) {
                    char c = s[j];
                    b[j] = (c == '\0' || c < 0x20 || c > 0x7E) ? '\0' : c;
                    if (b[j] == '\0') {
                        break;
                    }
                }
                b[j] = '\0';
                sh_print(SH_PLAIN, "    [");
                sh_print_u32(SH_PLAIN, (uint32_t)k);
                sh_print(SH_PLAIN, "] ");
                sh_println(SH_PLAIN, b);
            }
        }
    }
    /* 内存里 phdr[0] 的 p_vaddr。ld.so 用 AT_PHDR - p_vaddr(PHDR) 反推 l_addr，
     * 这一项如果和文件里的 0x40 不一致，整个镜像就会按 0 基址做重定位。 */
    {
        const task_t *t0 = task_lookup((uint32_t)pid);
        uint64_t pa = (t0 != (const task_t *)0)
                          ? vmm_probe(&((task_t *)t0)->space, 0x40000040u) : 0u;
        if (pa != 0u) {
            uint32_t pt = *(uint32_t *)(uintptr_t)pa;
            uint64_t pv = *(uint64_t *)(uintptr_t)(pa + 16u);
            sh_print(SH_PLAIN, "  mem phdr[0]       : type=");
            sh_print_u32(SH_PLAIN, pt);
            sh_print(SH_PLAIN, " p_vaddr=0x");
            show_hex64(pv);
            sh_newline();
        } else {
            err("elf ch: page 0x40000040 is not mapped");
        }
    }
    sh_print(SH_PLAIN, "  loaded            : segments=");
    sh_print_u32(SH_PLAIN, img.segments);
    sh_print(SH_PLAIN, " pages=");
    sh_print_u32(SH_PLAIN, img.pages);
    sh_print(SH_PLAIN, " phnum=");
    sh_print_u32(SH_PLAIN, img.phnum);
    sh_print(SH_PLAIN, " phent=");
    sh_print_u32(SH_PLAIN, img.phent);
    sh_print(SH_PLAIN, " phdr=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.phdr);
    sh_newline();
    sh_print(SH_PLAIN, "  interp            : path=");
    sh_print(SH_PLAIN, img.interp);
    sh_print(SH_PLAIN, " base=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.interp_base);
    sh_print(SH_PLAIN, " entry=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.interp_entry);
    sh_newline();
    sh_print(SH_PLAIN, "  main              : entry=0x");
    sh_print_u32(SH_PLAIN, (uint32_t)img.main_entry);
    sh_newline();
    {
        /* 直接从 pak 节点读 chrome 的 program header，确认内核看到的 p_type /
         * p_vaddr 是对的：ld.so 用 AT_PHDR 反推 l_addr = phdr - p_vaddr(PHDR)，
         * 这两项只要有一样错，整个镜像的重定位就全按 0 基址做。 */
        uint8_t pb[336];
        uint64_t g2 = 0u;
        if (ramfs_node_read_at(mainn, (uint64_t)(img.phdr - VMM_USER_BASE),
                               pb, sizeof(pb), &g2) == RAMFS_OK && g2 == sizeof(pb)) {
            uint32_t k;
            for (k = 0u; k < 3u; ++k) {
                const uint8_t *q = &pb[k * 56u];
                uint32_t pt = (uint32_t)q[0] | ((uint32_t)q[1] << 8) |
                              ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
                uint64_t pv = (uint64_t)q[16] | ((uint64_t)q[17] << 8) |
                              ((uint64_t)q[18] << 16) | ((uint64_t)q[19] << 24) |
                              ((uint64_t)q[20] << 32) | ((uint64_t)q[21] << 40) |
                              ((uint64_t)q[22] << 48) | ((uint64_t)q[23] << 56);
                sh_print(SH_PLAIN, "  phdr              : [");
                sh_print_u32(SH_PLAIN, k);
                sh_print(SH_PLAIN, "] type=");
                sh_print_u32(SH_PLAIN, pt);
                sh_print(SH_PLAIN, " vaddr=0x");
                sh_print_u32(SH_PLAIN, (uint32_t)pv);
                sh_newline();
            }
        }
    }

    if (do_run == 0) {
        /* 默认 `elf ch` 只装不跑：chrome 进事件循环后等不到事件会停在 hlt 上，
         * 30 秒的 tick 回收还在验证，先保证下载的人不会整机卡死。 */
        sh_print(SH_PLAIN, "  note              : loaded only; use 'elf cr' to actually run it\n");
        sh_print(SH_PLAIN, "  filefaults        : ");
        sh_print_u32(SH_PLAIN, vmm_file_fault_count());
        sh_newline();
        syscall64_set_linux_abi(0);
        return SHELL_CONTINUE;
    }

    /* `elf cr`：真跑。带上 syscall 环形 trace，一旦 30 秒超时被杀，
     * 内核会在 sched_tick 里把最后 20 条系统调用打出来，用来判断它到底
     * 卡在哪个等待上（futex / epoll / read / clone）。 */
    syscall64_set_verbose(0);   /* 关掉逐条 mmap/open 打印：它会把启动拖慢一个数量级 */
    vmm_fault_dbg_set(0);       /* [N6] 缺页取证打印会拖慢一个数量级；要查缺页再改 1 */
    /* [N6 b69] 保持 trace 环打开：环只有 64 条、只记不打，死后统一 dump。
     * 以前这里 set_trace(0) 会把入口刚开的环顺手清空，dump 永远为空。 */
    syscall64_set_trace(1);
    syscall64_set_linux_abi(1);
    task_watchdog_set(1);
    syscall64_idle_watchdog_set(1);
    err("cr: entering task_run_all now");
    sh_print(SH_PLAIN, "  t_run_begin       : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    task_run_all();
    err("cr: task_run_all returned");
    sh_print(SH_PLAIN, "  t_run_end         : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pit_get_ticks());
    sh_newline();
    syscall64_idle_watchdog_set(0);
    task_watchdog_set(0);
    syscall64_set_linux_abi(0);
    task_dbg_dump();
    syscall64_event_stats();

    t = task_lookup((uint32_t)pid);
    sh_print(SH_PLAIN, "  after run         : state=");
    sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, " exit=");
    sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
    sh_print(SH_PLAIN, " faults=");
    sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
    sh_newline();
    syscall64_trace_dump();
    syscall64_set_trace(0);
    return SHELL_CONTINUE;
}

/* [N5.5b] `elf ptest`：pthread 栈尺寸诊断（glibc 默认栈 vs mmap 实际）。 */
static int run_ptest(void)
{
    const uint8_t *blob = _binary_ptest_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_ptest_elf_end - _binary_ptest_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.5b pthread stack probe: attr size / pagesize / rlimit / mmap");
    syscall64_set_trace(0);
    syscall64_mmap_log_reset();
    socket_debug(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf ptest: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf ptest: cannot install ld.so / libc");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("ptest", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf ptest: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);
    ok("N5.5b ptest finished (see lines above)");
    return SHELL_CONTINUE;
}

/* [N5.3] `elf execdyn`：fork -> 子进程 Linux execve 动态 ELF -> wait4。 */
static int run_execdyn(void)
{
    const uint8_t *blob = _binary_execdyn_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_execdyn_elf_end - _binary_execdyn_elf_start);
    const uint8_t *interp = _binary_ldso_elf_start;
    const uint64_t interp_size =
        (uint64_t)(uintptr_t)(_binary_ldso_elf_end - _binary_ldso_elf_start);
    const uint64_t libc_size =
        (uint64_t)(uintptr_t)(_binary_libc_elf_end - _binary_libc_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    task_reset();
    syscall_set_write_log(0);
    info("N5.3 execve: dynamic ELF + PT_INTERP + Linux auxv stack");
    syscall64_set_trace(0);

    if (ramfs_mkdir("/lib64") != RAMFS_OK &&
        ramfs_lookup("/lib64") == (ramfs_node_t *)0) {
        err("elf execdyn: cannot create /lib64");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }
    if (ramfs_bind_file("/bin/execdyn.elf", blob, size) != RAMFS_OK ||
        ramfs_bind_file("/lib64/ld-linux-x86-64.so.2", interp, interp_size) != RAMFS_OK ||
        ramfs_bind_file("/lib/libc.so.6", _binary_libc_elf_start, libc_size) != RAMFS_OK) {
        err("elf execdyn: cannot install files");
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    pid = task_create_elf_dyn("execdyn", blob, size, interp, interp_size, &img);
    if (pid < 0) {
        err("elf execdyn: could not create the dynamic process");
        plain(elf_last_error());
        syscall_set_write_log(1);
        return SHELL_CONTINUE;
    }

    syscall64_set_linux_abi(1);
    task_run_all();
    syscall64_set_linux_abi(0);
    syscall_set_write_log(1);

    /* 主进程自己负责验收（它打印 N5.3 PASS）；shell 这边只要求主进程
     * 干净退出 0、无故障。 */
    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0 || t->fault_vector != 0u ||
        t->state != TASK_DEAD || t->exit_code != 0) {
        sh_print(SH_PLAIN, "  after run        : state=");
        sh_print(SH_PLAIN, (t != (const task_t *)0 && t->state == TASK_DEAD) ? "DEAD" : "??");
        sh_print(SH_PLAIN, "  exit code=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->exit_code : 0u));
        sh_print(SH_PLAIN, "  faults=");
        sh_print_u32(SH_PLAIN, (uint32_t)((t != (const task_t *)0) ? t->fault_vector : 0u));
        sh_newline();
        err("elf execdyn: parent did not exit cleanly (expected exit 0)");
        return SHELL_CONTINUE;
    }
    ok("N5.3: parent clean exit 0 (child exit 7 handled by the program)");
    return SHELL_CONTINUE;
}

int cmd_elf(int argc, char **argv)
{
    const uint8_t *blob = _binary_hello_elf_start;
    const uint64_t size =
        (uint64_t)(uintptr_t)(_binary_hello_elf_end - _binary_hello_elf_start);
    elf_image_t img;
    const task_t *t;
    int pid;

    /* `elf parse`：只解析不装载。目的很实际 ， VGA 文本只有 25 行，
     * 完整流程的输出会把"解析"那一段滚出屏幕，单独跑一次才看得见。 */
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'c' && argv[1][1] == 'h') {
        return run_chrome(0, 0);       /* [ADD] N6：elf ch 只装载 chrome-headless-shell */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'c' && argv[1][1] == 'r') {
        return run_chrome(1, 0);       /* [ADD] N6：elf cr 真跑（30s 后自动收回） */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'c' && argv[1][1] == 'b') {
        return run_chrome(1, 1);       /* [ADD] N6：elf cb 用 about:blank 做对照 */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'c' && argv[1][1] == 'm') {
        return run_chrome(1, 2);       /* [ADD] N6：elf cm 多进程（不传 --single-process） */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'd' && argv[1][1] == '2') {
        return run_dy2();           /* [ADD] N6：elf d2 隔离实验（同通路的小程序） */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p' && argv[1][1] == 'n') {
        return run_pietest();       /* [ADD] N6：elf pn 动态 PIE 隔离实验 */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'f' && argv[1][1] == 'i') {
        return run_filemap();       /* [ADD] N6：elf filemap 文件页按需 */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'f') {
        return run_forkdemo();      /* [ADD] M7：elf fork */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'n' && argv[1][1] == '6') {
        return run_n6sys();         /* [ADD] N6：elf n6sys */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'n') {
        return run_nettest();       /* [ADD] N5.4a：elf nettest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'e' && argv[1][1] == 'v') {
        return run_eventtest();     /* [ADD] N5.4c：elf eventtest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 't' && argv[1][1] == 'i') {
        return run_timerfdtest();   /* [ADD] N5.4d：elf timerfdtest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'd' && argv[1][1] == 'n') {
        return run_dnstest();       /* [ADD] N5.4b：elf dnstest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'e' && argv[1][5] == 'y') {
        return run_execdyn();       /* [ADD] N5.3：elf execdyn */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'e') {
        return run_execdemo();      /* [ADD] M8：elf exec */
    }

    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'a') {
        return run_auxdemo();       /* [ADD] N4.2a：elf aux */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'd') {
        return run_dyndemo();       /* [ADD] N4.2b：elf dyn */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 's' && argv[1][1] == 'i') {
        return run_sigtest();       /* [ADD] N5.4d：elf sigtest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 's') {
        return run_dynso();         /* [ADD] N4.2b2b2：elf so */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'g') {
        return run_glibcdemo();     /* [ADD] N4.2b2a：elf glibc */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'm' && argv[1][1] == 'i') {
        return run_minitest();      /* [ADD] N5.5：elf minitest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'm') {
        return run_mmapbig();       /* [ADD] N5.2d：elf mmapbig */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p' && argv[1][1] == 'a') {
        return run_pakfs();         /* [ADD] N6：elf pak 磁盘 pak 镜像 */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p' && argv[1][1] == 't' &&
        argv[1][2] == 'e') {
        return run_ptest();         /* [ADD] N5.5b：elf ptest */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p' && argv[1][1] == 't' &&
        argv[1][2] == 'h' && argv[1][3] == 'r' && argv[1][6] == 'd' &&
        argv[1][7] == 'b') {
        return run_pthreadbig();    /* [ADD] N5.2：elf pthreadbig */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p' && argv[1][1] == 't') {
        return run_pthreaddemo();   /* [ADD] N5.1：elf pthread */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p' && argv[1][1] == 'i') {
        return run_piedemo();       /* [ADD] N4.1：elf pie */
    }
    if (argc >= 2 && argv[1] != 0 && argv[1][0] == 'p') {
        info("ELF parse only (no load, no ring3): build/hello.elf");
        sh_print(SH_PLAIN, "  blob size : ");
        sh_print_u32(SH_PLAIN, (uint32_t)size);
        sh_print(SH_PLAIN, " bytes, embedded in the kernel image (no file system yet)");
        sh_newline();
        elf_report(blob, size);
        plain("next: run `elf` to load it into a process and execute it");
        return SHELL_CONTINUE;
    }

    /* 每次进来都清空 TCB，保证不是"上次那个进程还在跑"的假象 */
    task_reset();

    info("ELF loader (M6): loading an externally compiled executable");
    sh_print(SH_PLAIN, "  source    : build/hello.elf, embedded by `ld -r -b binary`");
    sh_newline();
    sh_print(SH_PLAIN, "  blob      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)size);
    sh_print(SH_PLAIN, " bytes, embedded in the kernel image (no file system yet)");
    sh_newline();

    /* 第一步：只读文件格式，证明内核真的在解析 ELF */
    plain("parse (this is what linux's load_elf_binary() starts with):");
    elf_report(blob, size);

    /* 第二步：建进程 + 按 PT_LOAD 装载 */
    pid = task_create_elf("hello", blob, size, &img);
    if (pid < 0) {
        err("elf: could not create the process");
        return SHELL_CONTINUE;
    }

    plain("load:");
    sh_print(SH_PLAIN, "  PT_LOAD segments : ");
    sh_print_u32(SH_PLAIN, img.segments);
    sh_print(SH_PLAIN, "   pages mapped: ");
    sh_print_u32(SH_PLAIN, img.pages);
    sh_print(SH_PLAIN, " (4 KB each)   .bss: ");
    sh_print_u32(SH_PLAIN, img.has_bss);
    sh_newline();
    sh_print(SH_PLAIN, "  entry            : ");
    show_hex64(img.entry);
    sh_print(SH_PLAIN, "   user stack: ");
    show_hex64(task_va_base((uint32_t)pid) + VMM_USER_SPAN - 16u);
    sh_newline();
    sh_print(SH_PLAIN, "  pid              : ");
    sh_print_u32(SH_PLAIN, (uint32_t)pid);
    sh_print(SH_PLAIN, "   cr3: ");
    show_hex64(task_cr3((uint32_t)pid));
    sh_newline();
    plain("run (ring3, rip = e_entry, own CR3, own stack):");

    /* 第三步：交给调度器，进 ring3 */
    task_run_all();

    /* 第四步：回到内核，看 TCB 里记了什么 */
    t = task_lookup((uint32_t)pid);
    if (t == (const task_t *)0) {
        err("elf: the TCB vanished after the run");
        return SHELL_CONTINUE;
    }

    sh_print(SH_PLAIN, "  after run        : state=");
    sh_print(SH_PLAIN, (t->state == TASK_DEAD) ? "DEAD" : "??");
    sh_print(SH_PLAIN, "  exit code=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->exit_code);
    sh_print(SH_PLAIN, "  ticks=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->ticks);
    sh_print(SH_PLAIN, "  fault vector=");
    sh_print_u32(SH_PLAIN, (uint32_t)t->fault_vector);
    sh_newline();

    if (t->fault_vector != 0u) {
        err("elf: the program died on an exception — see `tasks` for cr2/rip");
        return SHELL_CONTINUE;
    }
    if (t->state != TASK_DEAD) {
        err("elf: the program did not exit");
        return SHELL_CONTINUE;
    }
    if (t->exit_code != 42) {
        err("elf: exit code is not 42 (sys_exit did not carry the argument through)");
        return SHELL_CONTINUE;
    }

    ok("M6 PASS: an externally compiled ELF64 was parsed, loaded segment by segment");
    plain("         into a private 4KB page table, entered at e_entry in ring3,");
    plain("         and exited with code 42 through int 0x80.");
    return SHELL_CONTINUE;
}

/* file.h - M9 的每进程 fd 表，open/read/close 的最小实现。
 * Linux 里 fd 只是下标：fd -> struct file -> inode。这里把 struct file 缩成 zfile_t
 * { 用了没、指向哪个 ramfs 节点、读到哪了 }，每进程一张 ZH_MAX_FDS 项的表，open 返回下标 ，
 * 这也是为什么 fd 总是 0、1、2 这种小整数。 */

#ifndef ZH_OS_FILE_H
#define ZH_OS_FILE_H

#include <stdint.h>

#define ZH_MAX_FDS 256  /* [N6] 每进程最多同时打开 256 个。Chromium 启动就要 100+：
                         * 每个 socket、管道、eventfd、timerfd、memfd 都占一个。
                         * 表项 24 字节，64 个任务一共不到 400KB BSS，可以接受。 */

/* fd 表项类型：Linux 里 fd 可以指普通文件、目录、socket、epoll 等，
 * 这里用 kind 区分，node 的含意随 kind 变。 */
#define ZH_FD_FREE   0u
#define ZH_FD_FILE   1u
#define ZH_FD_DIR    2u
#define ZH_FD_SOCKET 3u
#define ZH_FD_PIPE   4u   /* [N5.5] node 指向 lx_pipe_t，off 0=读端 1=写端 */
#define ZH_FD_DEV    5u   /* [N6] 伪设备：node 里存 ZH_DEV_*（null/zero/urandom） */
#define ZH_FD_SP     6u   /* [N6] AF_UNIX socketpair：node 存槽号，off 0/1 = 端点 */
#define ZH_FD_UNIX   7u   /* [N7] AF_UNIX 命名套接字（socket/bind/listen/connect）。node 不指向
                           * 任何表：真 Linux 上没有 dbus-daemon 时 connect 就是 ECONNREFUSED，
                           * 我们照这个语义回，绝不假装连上（假装连上反而让 ProcessSingleton
                           * 以为有另一个实例在跑，直接卡死）。 */

/* [N6] 伪设备编号，存在 zfile_t.node 的低位。 */
#define ZH_DEV_NULL    1u
#define ZH_DEV_ZERO    2u
#define ZH_DEV_URANDOM 3u
#define ZH_DEV_CONSOLE 4u   /* [N6] fd 0/1/2 的控制台：写走 shell 打印，读回 EOF */
#define ZH_DEV_PROCDIR 5u   /* [N6] 合成 /proc/ 目录 fd（getdents 只回 "." ".." "self"） */
#define ZH_DEV_PROCFD  6u   /* [N6] 合成 /proc/self/fd 目录 fd（getdents 只回 "." ".."） */
#define ZH_DEV_PROCTASK 8u  /* [N6] 合成 /proc/self/task 目录 fd（只为 "." ".." "<tid>"）：
                             * Chromium 的 ThreadHelpers::IsSingleThreaded() 拿它数线程数，
                             * 以前这里 open 失败，PCHECK 直接
                             * "Check failed: . : Operation not permitted (1)" 打死 zygote。 */

typedef struct {
    uint32_t used;        /* 0 = 这个 fd 空闲 */
    uint32_t kind;        /* ZH_FD_*，决定 node 指的是什么 */
    void    *node;        /* kind=FILE/DIR 时指向 ramfs_node_t；SOCKET 时指向 socket 槽 */
    uint64_t off;         /* 当前读偏移，read 后自动前移 */
    uint32_t flags;       /* [N6] open 时的访问模式（O_RDONLY/WRONLY/RDWR），
                          * fcntl(F_GETFL) 必须如实回这个值。Chrome 建共享内存时
                          * 会 fcntl(F_GETFL)&3 跟期望的读写模式比对，对不上就
                          * "fcntl(fd, F_GETFL) failed" + NOTREACHED */
} zfile_t;

/* 把整张表清空（进程创建 / 复位时用）。 */
void file_table_init(zfile_t *tab, int n);

/* fork 时继承父进程的 fd 表（Linux 里子进程共享同一批打开的文件）。 */
void file_table_clone(zfile_t *dst, const zfile_t *src, int n);

/* 按路径打开：成功返回 fd 下标（>=0），失败 -1（不存在 / 是目录 / 没权限 / 表满）。 */
int file_open(zfile_t *tab, int n, const char *path);

/* 从 fd 当前偏移读最多 maxlen 字节进内核缓冲，返回实际读到的字节数（0 = EOF），失败 -1。 */
int64_t file_read(zfile_t *tab, int n, int fd, uint8_t *buf, uint64_t maxlen);

/* [N4.2b2b2] pread64：按显式 offset 读，不改 fd 的当前偏移。 */
int64_t file_read_at(zfile_t *tab, int n, int fd, uint8_t *buf, uint64_t maxlen,
                     uint64_t off);

/* 关闭 fd：成功 0，失败 -1（fd 非法或本来就空闲）。 */
int file_close(zfile_t *tab, int n, int fd);

/* [M10] creat：父目录可写才成功；新建或清空，返回写模式的 fd，失败 -1。 */
int file_creat(zfile_t *tab, int n, const char *path);

/* [N3] 以目录身份打开：getdents64 需要枚举目录，file_open 只收文件。 */
int file_open_dir(zfile_t *tab, int n, const char *path);

/* [N3] memfd_create：分配一个匿名文件节点并占一个 fd。 */
int file_create_anon(zfile_t *tab, int n);
int file_bind_node(zfile_t *tab, int n, void *node);
int file_dup_fd(zfile_t *tab, int n, int fd);

/* [M10] 向 fd 追加写：成功返回写入的字节数，失败 -1（fd 非法 / 只读 / 无权限）。 */
int64_t file_append(zfile_t *tab, int n, int fd, const uint8_t *buf, uint64_t len);

/* 文件大小（字节），fd 非法返回 0。 */
uint64_t file_size(zfile_t *tab, int n, int fd);

/* [N5.4] socket 层占一个 fd；node 存 socket 槽指针，成功返回 fd，表满 -1。 */
int file_alloc_socket(zfile_t *tab, int n, void *sock);

/* [N6] socketpair：占一个 fd，kind 由调用方给（ZH_FD_SP），node/off 原样存。 */
int file_alloc_kind(zfile_t *tab, int n, uint32_t kind, void *node, uint64_t off);

/* [N5.4] 查 fd 的 kind（ZH_FD_*）；node_out 非空时回填 node。非法 fd 返回 ZH_FD_FREE。 */
uint32_t file_fd_kind(zfile_t *tab, int n, int fd, void **node_out);

/* [N6] 占一个伪设备 fd：node 里存 ZH_DEV_*，read/write 由 syscall64.c 按编号分流。 */
int file_alloc_dev(zfile_t *tab, int n, uint32_t dev_id);

/* [M9] 验收用的计数器 */
uint32_t file_open_ok_count(void);
uint32_t file_open_fail_count(void);
uint32_t file_read_count(void);
uint32_t file_close_count(void);
uint32_t file_creat_count(void);    /* [M10] */
uint32_t file_write_count(void);    /* [M10] 成功 write 的次数 */
uint64_t file_bytes_written(void);  /* [M10] 累计写进文件的字节数 */

#endif /* ZH_OS_FILE_H */

/* file.c - M9 的 fd 表：把 fd 这个整数下标映射到 ramfs 节点加读偏移。
 * fd 是下标不是指针，用户态只拿到 0、1、2，拿不到内核地址，越界或伪造的一律 EINVAL。
 * 每个 fd 带自己的读偏移（对应 f_pos），read 之后前移，所以能一段一段读同一个文件。
 * 进程退出或 close 只把这一项标空闲，跟 Linux 里 close 减引用计数在这个最小模型里等价。 */

#include "file.h"
#include "ramfs.h"

/* [ADD] M9 验收计数器（`fd` 命令据此判 PASS） */
static uint32_t g_open_ok;
static uint32_t g_open_fail;
static uint32_t g_read;
static uint32_t g_close;
/* [ADD] M10 */
static uint32_t g_creat;
static uint32_t g_write;
static uint64_t g_bytes_written;

void file_table_init(zfile_t *tab, int n)
{
    int i;

    if (tab == (zfile_t *)0) {
        return;
    }
    for (i = 0; i < n; ++i) {
        tab[i].used = 0u;
        tab[i].kind = ZH_FD_FREE;
        tab[i].node = (void *)0;
        tab[i].off = 0u;
    }
    /* [N6] 0/1/2 按 Linux 习惯先占住：控制台设备。
     * 之前表里是空的，第一个 open 就拿到 fd 0，Chromium 的 fcntl(2,F_DUPFD)
     * / dup2 / poll 全按 EBADF 走；而且 read(0) 的 EOF 规则要跟 open 抢号。 */
    for (i = 0; i < n && i < 3; ++i) {
        tab[i].used = 1u;
        tab[i].kind = ZH_FD_DEV;
        tab[i].node = (void *)(uintptr_t)ZH_DEV_CONSOLE;
        tab[i].off = 0u;
    }
}

void file_table_clone(zfile_t *dst, const zfile_t *src, int n)
{
    int i;

    if (dst == (zfile_t *)0 || src == (const zfile_t *)0) {
        return;
    }
    /* 只复制"表项"：父子各自持有一份偏移，与 Linux 里 dup 语义一致 */
    for (i = 0; i < n; ++i) {
        dst[i].used = src[i].used;
        dst[i].kind = src[i].kind;
        dst[i].node = src[i].node;
        dst[i].off = src[i].off;
    }
}

static int fd_alloc(zfile_t *tab, int n)
{
    int i;

    for (i = 0; i < n; ++i) {
        if (tab[i].used == 0u) {
            tab[i].used = 1u;
            tab[i].kind = ZH_FD_FREE;
            tab[i].node = (void *)0;
            tab[i].off = 0u;
            return i;
        }
    }
    return -1;   /* 表满，相当于 Linux 的 EMFILE */
}

/* [N5.4] socket 层占一个 fd。node 存 socket 槽指针，off 不用。 */
int file_alloc_socket(zfile_t *tab, int n, void *sock)
{
    int fd;

    if (tab == (zfile_t *)0 || sock == (void *)0) {
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_SOCKET;
    tab[fd].node = sock;
    return fd;
}

/* [N6] 通用 fd 分配：kind/node/off 由调用方指定，供 socketpair 之类的新类型用。 */
int file_alloc_kind(zfile_t *tab, int n, uint32_t kind, void *node, uint64_t off)
{
    int fd;

    if (tab == (zfile_t *)0) {
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = kind;
    tab[fd].node = node;
    tab[fd].off = off;
    return fd;
}

/* [N6] 伪设备 fd：/dev/null、/dev/zero、/dev/urandom。
 * node 里只存设备编号，读写语义全在 syscall64.c 里按编号分流。 */
int file_alloc_dev(zfile_t *tab, int n, uint32_t dev_id)
{
    int fd;

    if (tab == (zfile_t *)0 || dev_id == 0u) {
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_DEV;
    tab[fd].node = (void *)(uintptr_t)dev_id;
    return fd;
}

uint32_t file_fd_kind(zfile_t *tab, int n, int fd, void **node_out)
{
    if (node_out != (void **)0) {
        *node_out = (void *)0;
    }
    if (tab == (zfile_t *)0 || fd < 0 || fd >= n || tab[fd].used == 0u) {
        return ZH_FD_FREE;
    }
    if (node_out != (void **)0) {
        *node_out = tab[fd].node;
    }
    return tab[fd].kind;
}

int file_open(zfile_t *tab, int n, const char *path)
{
    ramfs_node_t *node = (ramfs_node_t *)0;
    int rc;
    int fd;

    if (tab == (zfile_t *)0 || path == (const char *)0) {
        return -1;
    }
    /* 权限、类型检查都在 ramfs 这边做，与 `cat` 命令的规则完全一致 */
    rc = ramfs_open_check(path, &node);
    if (rc != RAMFS_OK || node == (ramfs_node_t *)0) {
        ++g_open_fail;
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_FILE;
    tab[fd].node = node;
    tab[fd].off = 0u;
    ++g_open_ok;
    return fd;
}

int64_t file_read(zfile_t *tab, int n, int fd, uint8_t *buf, uint64_t maxlen)
{
    uint64_t got = 0u;
    int rc;

    if (tab == (zfile_t *)0 || buf == (uint8_t *)0) {
        return -1;
    }
    if (fd < 0 || fd >= n || tab[fd].used == 0u || tab[fd].node == (void *)0 ||
        tab[fd].kind != ZH_FD_FILE) {
        return -1;   /* 越界、已关闭、或不是普通文件（EBADF / EISDIR） */
    }
    rc = ramfs_node_read_at((ramfs_node_t *)tab[fd].node, tab[fd].off, buf, maxlen,
                            &got);
    if (rc != RAMFS_OK) {
        return -1;
    }
    tab[fd].off += got;
    ++g_read;
    return (int64_t)got;
}

int64_t file_read_at(zfile_t *tab, int n, int fd, uint8_t *buf, uint64_t maxlen,
                     uint64_t off)
{
    uint64_t got = 0u;
    int rc;

    if (tab == (zfile_t *)0 || buf == (uint8_t *)0) {
        return -1;
    }
    if (fd < 0 || fd >= n || tab[fd].used == 0u || tab[fd].node == (void *)0 ||
        tab[fd].kind != ZH_FD_FILE) {
        return -1;
    }
    rc = ramfs_node_read_at((ramfs_node_t *)tab[fd].node, off, buf, maxlen, &got);
    if (rc != RAMFS_OK) {
        return -1;
    }
    ++g_read;
    return (int64_t)got;
}

int file_close(zfile_t *tab, int n, int fd)
{
    if (tab == (zfile_t *)0) {
        return -1;
    }
    if (fd < 0 || fd >= n || tab[fd].used == 0u) {
        return -1;
    }
    tab[fd].used = 0u;
    tab[fd].kind = ZH_FD_FREE;
    tab[fd].node = (void *)0;
    tab[fd].off = 0u;
    ++g_close;
    return 0;
}

/* [M10] creat：走 ramfs 的建文件/截断，拿到节点后分配一个 fd（写模式） */
int file_creat(zfile_t *tab, int n, const char *path)
{
    ramfs_node_t *node = (ramfs_node_t *)0;
    int rc;
    int fd;

    if (tab == (zfile_t *)0 || path == (const char *)0) {
        return -1;
    }
    rc = ramfs_create_file(path, &node);
    if (rc != RAMFS_OK || node == (ramfs_node_t *)0) {
        ++g_open_fail;
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_FILE;
    tab[fd].node = node;
    tab[fd].off = 0u;
    ++g_creat;
    return fd;
}

/* [M10] 追加写：内容真的进了 ramfs 节点的 data 区（可被别的进程再 open 读出来） */
int64_t file_append(zfile_t *tab, int n, int fd, const uint8_t *buf, uint64_t len)
{
    int rc;

    if (tab == (zfile_t *)0 || buf == (const uint8_t *)0) {
        return -1;
    }
    if (fd < 0 || fd >= n || tab[fd].used == 0u || tab[fd].node == (void *)0 ||
        tab[fd].kind != ZH_FD_FILE) {
        return -1;
    }
    rc = ramfs_node_append((ramfs_node_t *)tab[fd].node, buf, len);
    if (rc != RAMFS_OK) {
        return -1;
    }
    tab[fd].off += len;
    ++g_write;
    g_bytes_written += len;
    return (int64_t)len;
}

/* [N3] 目录 fd：node 直接存目录节点，getdents64 用 node->children 枚举。
 * 这里不做 can_read 权限裁剪，留给 VFS 权限层补齐。 */
int file_open_dir(zfile_t *tab, int n, const char *path)
{
    ramfs_node_t *node;
    int fd;

    if (tab == (zfile_t *)0 || path == (const char *)0) {
        return -1;
    }
    node = ramfs_lookup(path);
    if (node == (ramfs_node_t *)0 || node->type != RAMFS_DIR) {
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_DIR;
    tab[fd].node = node;
    tab[fd].off = 0u;
    ++g_open_ok;
    return fd;
}

/* [N3] memfd_create：匿名文件节点，fd 是唯一句柄。 */
int file_create_anon(zfile_t *tab, int n)
{
    ramfs_node_t *node;
    int fd;

    if (tab == (zfile_t *)0) {
        return -1;
    }
    node = ramfs_create_anon_file();
    if (node == (ramfs_node_t *)0) {
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_FILE;
    tab[fd].node = node;
    tab[fd].off = 0u;
    ++g_creat;
    return fd;
}

/* [N6] 复制一份 fd 表项（/proc/self/fd/<n> 用）。 */
int file_dup_fd(zfile_t *tab, int n, int fd)
{
    int i;

    if (tab == (zfile_t *)0 || fd < 0 || fd >= n || tab[fd].used == 0u) {
        return -1;
    }
    for (i = 3; i < n; ++i) {
        if (tab[i].used == 0u) {
            tab[i] = tab[fd];
            tab[i].used = 1u;
            return i;
        }
    }
    return -1;
}

/* [N6] 把已有的 ramfs 节点绑到一个新 fd 上。给 /dev/shm 用：同一个名字
 * 重复 open 必须拿到同一个节点，否则 fstat 出来的 st_ino 不一样，Chromium
 * 的 PlatformSharedMemoryRegion 会判定"读写两端 inode 不一致"直接放弃。 */
int file_bind_node(zfile_t *tab, int n, void *node)
{
    int fd;

    if (tab == (zfile_t *)0 || node == (void *)0) {
        return -1;
    }
    fd = fd_alloc(tab, n);
    if (fd < 0) {
        return -1;
    }
    tab[fd].kind = ZH_FD_FILE;
    tab[fd].node = node;
    tab[fd].off = 0u;
    return fd;
}

uint32_t file_creat_count(void)
{
    return g_creat;
}

uint32_t file_write_count(void)
{
    return g_write;
}

uint64_t file_bytes_written(void)
{
    return g_bytes_written;
}

uint64_t file_size(zfile_t *tab, int n, int fd)
{
    if (tab == (zfile_t *)0 || fd < 0 || fd >= n || tab[fd].used == 0u ||
        tab[fd].node == (void *)0 || tab[fd].kind != ZH_FD_FILE) {
        return 0u;
    }
    return ramfs_node_size((ramfs_node_t *)tab[fd].node);
}

uint32_t file_open_ok_count(void)
{
    return g_open_ok;
}

uint32_t file_open_fail_count(void)
{
    return g_open_fail;
}

uint32_t file_read_count(void)
{
    return g_read;
}

uint32_t file_close_count(void)
{
    return g_close;
}

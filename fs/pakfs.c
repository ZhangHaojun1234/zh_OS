/* pakfs.c - [N6] 只读 pak 镜像挂载。
 *
 * 镜像格式见 build/n6/pack.py：
 *   0    : "ZHPAK001" + uint32 count + uint32 reserved
 *   512  : count * 112 字节条目（name[96] + uint64 file_off + uint64 size）
 *   数据 : 每个文件 512 对齐
 *
 * 挂载时只建节点（size/off/lba），不读任何文件内容。真正读内容发生在
 * ramfs_node_read_at，它按扇区从 ata_read_sector_slave 取。这样 216MB 的
 * chrome 目录不会一次性吃内存。
 *
 * 返回码：正数 = 文件数；负数区分失败点（-1 参数、-2 磁盘读、-3 magic、
 * -4 count、-5 条目,  -6 mkdir, -7 register）。
 */

#include "pakfs.h"

#include "../drivers/ata.h"
#include "../shell/shell.h"
#include "ramfs.h"

#define PAK_MAGIC       "ZHPAK001"
#define PAK_NAME_LEN    96u
#define PAK_ENTRY_SIZE  112u
#define PAK_MAX_FILES   8192u
#define PAK_SECTOR      512u
#define PAK_PATH_MAX    256u

/* 从镜像的字节偏移读一段（内部按扇区拼）。 */
static int pak_read(uint32_t lba, uint64_t off, uint8_t *buf, uint64_t len)
{
    uint8_t sec[PAK_SECTOR];

    while (len > 0u) {
        uint32_t in_sec = (uint32_t)(off & (uint64_t)(PAK_SECTOR - 1u));
        uint64_t chunk = (uint64_t)PAK_SECTOR - (uint64_t)in_sec;
        uint64_t i;

        if (chunk > len) {
            chunk = len;
        }
        /* [N6 b67] 单次失败就整个 read() 回 -1，ld.so 那边看到的是
         * “cannot read file data: Operation not permitted”，进程直接 127 退出。
         * 实测 216MB 的 chrome 目录被 ld.so 一页页读的时候，偶发一次
         * 状态位没跟上就会毁掉整次启动，所以这里重试三次再认输。 */
        {
            uint32_t want_lba = (uint32_t)(lba + (off >> 9));
            int ok = 0;
            uint32_t tries;

            for (tries = 0u; tries < 3u; ++tries) {
                if (ata_read_sector_slave(want_lba, sec) == ATA_OK) {
                    ok = 1;
                    break;
                }
                ata_read_sector_slave(0u, sec);   /* 清一次错误状态再重试 */
            }
            if (ok == 0) {
                sh_print(SH_PLAIN, "  [pak] read fail lba=");
                sh_print_u32(SH_PLAIN, want_lba);
                sh_print(SH_PLAIN, " off=0x");
                sh_print_u32(SH_PLAIN, (uint32_t)off);
                sh_newline();
                return -1;
            }
        }
        for (i = 0u; i < chunk; ++i) {
            buf[i] = sec[in_sec + i];
        }
        buf += chunk;
        off += chunk;
        len -= chunk;
    }
    return 0;
}

static int pak_mkdirs(const char *full)
{
    char tmp[PAK_PATH_MAX];
    uint32_t i;
    uint32_t len = 0u;

    while (len + 1u < (uint32_t)sizeof(tmp) && full[len] != '\0') {
        tmp[len] = full[len];
        ++len;
    }
    tmp[len] = '\0';

    for (i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            int err;
            tmp[i] = '\0';
            err = ramfs_register_dir(tmp);
            tmp[i] = '/';
            if (err != RAMFS_OK && err != RAMFS_ERR_EXIST) {
                return err;
            }
        }
    }
    /* 最末一级也要建：上面的循环只处理中间层级，"/chrome" 这种单段路径
     * 一个 '/' 都没有（首位除外），不补这一步挂载点永远是空的。 */
    {
        int err = ramfs_register_dir(tmp);
        if (err != RAMFS_OK && err != RAMFS_ERR_EXIST) {
            return err;
        }
    }
    return RAMFS_OK;
}

int pakfs_mount(uint32_t lba, const char *mount_path)
{
    uint8_t sec[PAK_SECTOR];
    uint8_t entry[PAK_ENTRY_SIZE];
    uint32_t count;
    uint32_t i;

    if (mount_path == (const char *)0 || mount_path[0] != '/') {
        return -1;
    }
    if (ata_read_sector_slave(lba, sec) != ATA_OK) {
        return -2;
    }
    for (i = 0u; i < 8u; ++i) {
        if (sec[i] != (uint8_t)PAK_MAGIC[i]) {
            return -3;
        }
    }
    count = (uint32_t)sec[8] | ((uint32_t)sec[9] << 8) |
            ((uint32_t)sec[10] << 16) | ((uint32_t)sec[11] << 24);
    if (count == 0u || count > PAK_MAX_FILES) {
        return -4;
    }

    if (pak_mkdirs(mount_path) != RAMFS_OK) {
        return -6;
    }

    for (i = 0u; i < count; ++i) {
        char name[PAK_NAME_LEN + 1u];
        char path[PAK_PATH_MAX];
        uint64_t off = 0u;
        uint64_t size = 0u;
        uint32_t k;

        if (pak_read(lba, (uint64_t)PAK_SECTOR + (uint64_t)i * PAK_ENTRY_SIZE,
                     entry, PAK_ENTRY_SIZE) != 0) {
            return -5;
        }
        for (k = 0u; k < PAK_NAME_LEN; ++k) {
            name[k] = (char)entry[k];
        }
        name[PAK_NAME_LEN] = '\0';
        for (k = PAK_NAME_LEN; k < PAK_NAME_LEN + 8u; ++k) {
            off |= ((uint64_t)entry[k]) << ((k - PAK_NAME_LEN) * 8u);
        }
        for (k = PAK_NAME_LEN + 8u; k < PAK_ENTRY_SIZE; ++k) {
            size |= ((uint64_t)entry[k]) << ((k - PAK_NAME_LEN - 8u) * 8u);
        }
        if (name[0] == '\0') {
            continue;
        }

        /* 拼 "/chrome/rel/path" */
        {
            uint32_t p = 0u;
            uint32_t n = 0u;
            while (mount_path[p] != '\0' && p + 1u < PAK_PATH_MAX) {
                path[p] = mount_path[p];
                ++p;
            }
            if (p > 0u && path[p - 1u] != '/' && p + 1u < PAK_PATH_MAX) {
                path[p] = '/';
                ++p;
            }
            while (name[n] != '\0' && p + 1u < PAK_PATH_MAX) {
                path[p] = name[n];
                ++p;
                ++n;
            }
            path[p] = '\0';
        }

        /* 父目录逐级建好（最后一个 '/' 之前） */
        {
            uint32_t cut = 0u;
            uint32_t q;
            char parent[PAK_PATH_MAX];
            for (q = 0u; path[q] != '\0'; ++q) {
                if (path[q] == '/') {
                    cut = q;
                }
            }
            if (cut == 0u) {
                continue;
            }
            for (q = 0u; q < cut; ++q) {
                parent[q] = path[q];
            }
            parent[cut] = '\0';
            if (pak_mkdirs(parent) != RAMFS_OK) {
                return -6;
            }
        }

        if (ramfs_register_disk_file(path, off, size, lba) != RAMFS_OK) {
            return -7;
        }
    }
    return (int)count;
}

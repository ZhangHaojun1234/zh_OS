/* pakfs.h - [N6] 只读磁盘 pak 镜像（chrome-headless-shell 这类大文件从磁盘按需读）。 */

#ifndef ZH_OS_FS_PAKFS_H
#define ZH_OS_FS_PAKFS_H

#include <stdint.h>

/* 把 lba 处的 pak 镜像挂到 mount_path（自动建目录，可重复调用）。
 * 返回挂载的文件数（>0），-1 表示磁盘读失败 / 镜像不是 pak 格式。 */
int pakfs_mount(uint32_t lba, const char *mount_path);

#endif

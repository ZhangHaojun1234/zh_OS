/* cmd_wget.c - M48：`wget` 命令，HTTP 下载到 ext2。
 * 用法：wget <http://host[:port]/path> [ext2_path]（默认 /download.bin）
 *       wget -n <url>   只测网络吞吐，不写盘（M48c）
 */

#include "cmd_wget.h"

#include <stdint.h>

#include "../drivers/e1000.h"
#include "../drivers/http.h"
#include "../fs/ext2.h"
#include "shell.h"

int cmd_wget(int argc, char **argv)
{
    const char *url;
    const char *save = "/download.bin";
    uint64_t len = 0u;
    int sink_only = 0;

    if (argc >= 2 && argv[1][0] == '-' && argv[1][1] == 'n' && argv[1][2] == '\0') {
        sink_only = 1;
        if (argc < 3) {
            plain("usage: wget -n <http://host[:port]/path>");
            return SHELL_CONTINUE;
        }
        url = argv[2];
        save = (const char *)0;
    } else {
        if (argc < 2) {
            plain("usage: wget <http://host[:port]/path> [ext2_path]");
            return SHELL_CONTINUE;
        }
        url = argv[1];
        if (argc >= 3) {
            save = argv[2];
        }
    }

    if (!e1000_present()) {
        err("wget: no e1000 controller");
        return SHELL_CONTINUE;
    }
    if (!sink_only && ext2_mounted() == 0) {
        plain("wget: ext2 not mounted, mounting primary master ...");
        if (ext2_mount() != EXT2_OK) {
            err("wget: ext2 mount failed");
            return SHELL_CONTINUE;
        }
    }

    if (net_http_get(url, save, &len, 8000u) != 0) {
        err("wget: failed");
        return SHELL_CONTINUE;
    }

    if (sink_only) {
        ok("wget: network test finished");
    } else {
        ok("wget: finished");
    }
    sh_print(SH_PLAIN, "  bytes saved : ");
    sh_print_u32(SH_OK, (uint32_t)len);
    sh_newline();

    return SHELL_CONTINUE;
}
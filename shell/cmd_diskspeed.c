/* cmd_diskspeed.c - M49：ext2 写盘吞吐基准（不经过网络，纯磁盘 + 分配开销） */

#include "cmd_diskspeed.h"

#include <stdint.h>

#include "../drivers/pit.h"
#include "../fs/ext2.h"
#include "shell.h"

static void pattern_fill(uint64_t off, uint8_t *buf, uint32_t n, void *ctx)
{
    uint32_t i;
    (void)ctx;
    for (i = 0u; i < n; ++i) {
        buf[i] = (uint8_t)(off + (uint64_t)i);
    }
}

static void print_u32_line(const char *pre, uint32_t v)
{
    static char buf[64];
    uint32_t n = 0u, t = 0u;
    char tmp[10];
    while (*pre != '\0' && n + 1u < sizeof(buf)) { buf[n++] = *pre++; }
    if (v == 0u) { tmp[t++] = '0'; }
    while (v != 0u) { tmp[t++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (t != 0u) { buf[n++] = tmp[--t]; }
    buf[n] = '\0';
    sh_println(SH_ERR, buf);
}

static uint32_t parse_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0u;
    int digits = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        ++s;
        digits = 1;
        if (v > 1024u) {
            return 1;
        }
    }
    if (!digits || *s != '\0') {
        return 1;
    }
    *out = v;
    return 0;
}

int cmd_diskspeed(int argc, char **argv)
{
    uint32_t mb = 8u;
    uint64_t len;
    uint64_t t0, elapsed;
    uint32_t ino = 0u, blocks = 0u, ptrs = 0u, i1 = 0u, i2 = 0u, i3 = 0u;
    int rc;
    uint32_t v;

    if (argc >= 2) {
        if (parse_u32(argv[1], &v) != 0 || v == 0u) {
            err("usage: diskspeed [MB]   (1..1024)");
            return SHELL_CONTINUE;
        }
        mb = v;
    }
    if (ext2_mounted() == 0) {
        plain("diskspeed: mounting ext2 ...");
        if (ext2_mount() != EXT2_OK) {
            err("diskspeed: ext2 mount failed");
            return SHELL_CONTINUE;
        }
    }
    {
        uint64_t old = 0u;
        if (ext2_size("/speed.bin", &old) == 0) {
            uint32_t di = 0u, df = 0u;
            (void)ext2_unlink("/speed.bin", &di, &df);
        }
    }

    len = (uint64_t)mb * 1024ull * 1024ull;
    plain("diskspeed: writing ... ");
    sh_print_u32(SH_PLAIN, mb);
    sh_println(SH_PLAIN, " MB to /speed.bin");

    t0 = pit_get_ticks();
    rc = ext2_create_stream("/speed.bin", len, pattern_fill, (void *)0,
                            &ino, &blocks, &ptrs, &i1, &i2, &i3);
    elapsed = pit_get_ticks() - t0;

    if (rc != EXT2_OK) {
        print_u32_line("diskspeed: ext2 create failed, rc=", (uint32_t)(0u - (uint32_t)rc));
        return SHELL_CONTINUE;
    }
    ok("diskspeed: done");
    plain("  elapsed_ms : ");
    sh_print_u32(SH_PLAIN, (uint32_t)(elapsed * 10u));
    sh_newline();
    plain("  blocks     : ");
    sh_print_u32(SH_PLAIN, blocks);
    sh_newline();
    plain("  speed KB/s : ");
    if (elapsed > 0u) {
        uint64_t kbs = (uint64_t)mb * 1024ull * 100ull / elapsed;
        sh_print_u32(SH_OK, (uint32_t)kbs);
    } else {
        plain("--");
    }
    sh_newline();
    return SHELL_CONTINUE;
}
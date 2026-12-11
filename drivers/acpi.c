/* acpi.c - M38: ACPI 表发现
 *
 * 真机上"找不到 NVMe"的根因不是 NVMe 驱动，而是配置空间：老式 0xCF8/0xCFC 只能访问
 * 0000:00-FF 这一段，现代笔记本的 NVMe / 显卡基本都在 PCIe 的 ECAM 上，而且不少固件
 * 干脆不实现 0xCF8 那套（读回来全是 0xFF 或 0）。要拿到 ECAM 基址，只能读 ACPI 的
 * MCFG 表；要找到 MCFG，只能顺着 RSDP -> XSDT 走。
 *
 * 表发现本身只读；另外从 FADT/DSDT 解析 S5 关机所需的 PM1a_CNT_BLK 与 SLP_TYP，
 * 由 acpi_poweroff() 写 SLP_EN 触发软关机（不碰 SMI_CMD，不切换 ACPI 模式）。
 */

#include "acpi.h"

#include "paging.h"

#define MB2_TAG_ACPI 14u

static inline uint32_t rd_u32(uint32_t addr)
{
    return *(volatile uint32_t *)(uintptr_t)addr;
}

static inline uint8_t rd_u8(uint32_t addr)
{
    return *(volatile uint8_t *)(uintptr_t)addr;
}

static int g_present;
static uint32_t g_rsdp;
static uint64_t g_mb2_raw;      /* Multiboot2 ACPI 标签里给的原始地址（调试用） */
static int      g_from_mb2;
static uint8_t g_rev;
static char g_oem[7];
static uint32_t g_tables[ACPI_MAX_TABLES];
static uint32_t g_table_count;

/* S5 关机：端口来自 FADT，SLP_TYP 来自 DSDT 的 _S5_ 对象 */
static uint16_t g_s5_port;
static uint8_t  g_s5_type = 7u;         /* 固件不提供 _S5_ 时的常见值 */
static int      g_s5_ready;

static void copy4(char *dst, const char *src)
{
    for (uint32_t i = 0u; i < 4u; ++i) {
        dst[i] = src[i];
    }
    dst[4] = '\0';
}

static int sig_eq(const char *a, const char *b)
{
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/* 把一段物理地址映射成恒等可读，返回同样的地址 */
static uint32_t map_phys(uint32_t addr, uint32_t len)
{
    uint64_t start = (uint64_t)(addr & ~0xFFFu);
    uint64_t bytes = (uint64_t)len + (uint64_t)(addr - (uint32_t)start) + 0xFFFu;

    (void)paging_map_2mb_range(start, bytes);
    return addr;
}

/* RSDP：前 20 字节的和必须为 0；rev >= 2 时整张表（36 字节）的和也要为 0 */
static int rsdp_valid(uint32_t addr)
{
    uint32_t sum = 0u;

    addr = map_phys(addr, 36u);
    if (rd_u32(addr) != 0x20445352u || rd_u32(addr + 4u) != 0x20525450u) {
        return 0;                       /* "RSD PTR " */
    }
    for (uint32_t i = 0u; i < 20u; ++i) {
        sum += rd_u8(addr + i);
    }
    if ((sum & 0xFFu) != 0u) {
        return 0;
    }
    if (rd_u8(addr + 15u) >= 2u) {
        sum = 0u;
        for (uint32_t i = 0u; i < 36u; ++i) {
            sum += rd_u8(addr + i);
        }
        if ((sum & 0xFFu) != 0u) {
            return 0;
        }
    }
    return 1;
}

/* 表头：signature[4] length u32 revision u8 checksum u8 ... 共 36 字节 */
static int header_valid(uint32_t addr, uint32_t *len_out)
{
    uint32_t len;
    uint32_t sum = 0u;

    addr = map_phys(addr, 36u);
    len = rd_u32(addr + 4u);
    if (len < 36u || len > (16u * 1024u * 1024u)) {
        return 0;
    }
    addr = map_phys(addr, len);
    for (uint32_t i = 0u; i < len; ++i) {
        sum += rd_u8(addr + i);
    }
    if ((sum & 0xFFu) != 0u) {
        return 0;
    }
    *len_out = len;
    return 1;
}

static void add_table(uint32_t addr)
{
    uint32_t len;

    if (g_table_count >= ACPI_MAX_TABLES) {
        return;
    }
    if (!header_valid(addr, &len)) {
        return;
    }
    g_tables[g_table_count++] = addr;
}

static uint32_t scan_rsdp(void)
{
    /* BIOS 区 0xE0000-0xFFFFF，16 字节对齐；EBDA 那一段先不扫，固件一般两份都给 */
    for (uint32_t a = 0xE0000u; a < 0xFFFFFu; a += 16u) {
        if (rd_u32(a) == 0x20445352u && rd_u32(a + 4u) == 0x20525450u &&
            rsdp_valid(a)) {
            return a;
        }
    }
    return 0u;
}

static uint32_t from_mb2(uint32_t mb2_info)
{
    const uint8_t *base = (const uint8_t *)(uintptr_t)mb2_info;
    uint32_t total;
    uint32_t off = 8u;

    if (mb2_info == 0u) {
        return 0u;
    }
    total = *(const uint32_t *)base;
    if (total < 16u || total > (16u * 1024u * 1024u)) {
        return 0u;
    }
    while (off + 8u <= total) {
        const uint8_t *tag = base + off;
        uint32_t type = *(const uint32_t *)tag;
        uint32_t size = *(const uint32_t *)(tag + 8u - 4u);

        if (type == 0u || size < 8u) {
            break;
        }
        /* Multiboot2 的 ACPI 标签(14/15)不是"指向 RSDP 的指针"，
         * 而是把 RSDP 本体整份复制在标签里（spec：contains a copy of RSDP）。
         * 所以这里把 tag+8 当成 RSDP 的地址来校验，而不是解引用。 */
        if ((type == MB2_TAG_ACPI || type == 15u) && size >= 20u) {
            uint32_t cand = (uint32_t)(uintptr_t)(tag + 8u);
            g_mb2_raw = *(const uint64_t *)(tag + 8u);
            if (rsdp_valid(cand)) {
                return cand;
            }
        }
        off += (size + 7u) & ~7u;
    }
    return 0u;
}

static inline void outw(uint16_t port, uint16_t value)
{
    __asm__ volatile("outw %0, %1" : : "a"(value), "Nd"(port));
}

/* DSDT 里找 Name(_S5_, Package(0x02){SLP_TYP, ...}) 或 Method(_S5_) 里的包，
 * 取第一个字节常量的低 3 位。取不到就保留默认值 7（QEMU/VBox/多数固件都用 7）。 */
static uint8_t dsdt_slp_type(uint32_t dsdt, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)dsdt;

    for (uint32_t i = 36u; i + 4u < len; ++i) {
        uint32_t end;

        if (p[i] != '_' || p[i + 1u] != 'S' || p[i + 2u] != '5' || p[i + 3u] != '_') {
            continue;
        }
        /* 只认 NameOp(0x08) / MethodOp(0x14) 紧跟的 _S5_；DSDT 里还可能有
         * 别的同名字符串出现在描述性对象里，那些不是我们要的包。 */
        if (i == 0u || (p[i - 1u] != 0x08u && p[i - 1u] != 0x14u)) {
            continue;
        }
        end = i + 20u;
        if (end > len) {
            end = len;
        }
        for (uint32_t j = i + 4u; j + 3u < end; ++j) {
            uint32_t k;
            uint8_t typ;

            if (p[j] != 0x12u) {          /* PackageOp */
                continue;
            }
            if (p[j + 1u] & 0x80u) {      /* PkgLength > 63 字节：本机固件用不到 */
                break;
            }
            k = j + 2u;
            if (p[k] == 0x0Au) {          /* BytePrefix */
                typ = p[k + 1u];
            } else if (p[k] == 0x00u) {   /* Zero */
                typ = 0u;
            } else if (p[k] == 0x01u) {   /* One */
                typ = 1u;
            } else {
                continue;
            }
            if (typ <= 7u) {
                return typ;
            }
        }
    }
    return 7u;
}

/* FADT 签名在表里叫 "FACP"。PM1a_CNT_BLK 是 I/O 端口，DSDT 地址取 X_DSDT 优先。 */
static void parse_s5(void)
{
    const uint8_t *f = (const uint8_t *)acpi_find_table("FACP");
    uint32_t flen;
    uint32_t port;
    uint32_t dsdt;

    if (f == (const uint8_t *)0) {
        return;
    }
    flen = *(const uint32_t *)(const void *)(f + 4u);
    if (flen < 112u) {
        return;
    }
    port = *(const uint32_t *)(const void *)(f + 64u);   /* PM1a_CNT_BLK */
    if (port == 0u || port >= 0x10000u || port == 0xFFFFFFFFu) {
        return;
    }
    if (f[89u] != 0u && f[89u] < 2u) {   /* PM1_CNT_LEN @89 */
        return;
    }
    g_s5_port = (uint16_t)port;

    dsdt = *(const uint32_t *)(const void *)(f + 40u);
    if (flen >= 148u) {
        uint64_t x = *(const uint64_t *)(const void *)(f + 140u);
        if (x != 0ull && x < 0x100000000ull) {
            dsdt = (uint32_t)x;
        }
    }
    if (dsdt != 0u) {
        uint32_t dlen;

        dsdt = map_phys(dsdt, 36u);
        /* map_phys 返回的是 32 位恒等映射后的物理地址，这里显式经 uintptr_t
         * 转成指针，免得编译器按"整数截断成指针"报 -Wint-to-pointer-cast。 */
        dlen = *(const uint32_t *)(uintptr_t)(dsdt + 4u);
        if (dlen >= 40u && dlen <= (1u << 20)) {
            dsdt = map_phys(dsdt, dlen);
            g_s5_type = dsdt_slp_type(dsdt, dlen);
        }
    }
    g_s5_ready = 1;
}

int acpi_init(uint32_t mb2_info)
{
    uint32_t xsdt;
    uint32_t rsdt;
    uint32_t entries;
    uint32_t addr;
    uint32_t len;

    g_present = 0;
    g_table_count = 0;
    g_rsdp = from_mb2(mb2_info);
    g_from_mb2 = (g_rsdp != 0u);
    if (g_rsdp == 0u) {
        g_rsdp = scan_rsdp();
    }
    if (g_rsdp == 0u) {
        return 0;
    }
    g_rsdp = map_phys(g_rsdp, 36u);
    g_rev = rd_u8(g_rsdp + 15u);
    for (uint32_t i = 0u; i < 6u; ++i) {
        g_oem[i] = (char)rd_u8(g_rsdp + 9u + i);
    }
    g_oem[6] = '\0';

    /* rev >= 2 用 XSDT（64 位表项），否则退化到 RSDT（32 位表项） */
    xsdt = 0u;
    rsdt = 0u;
    if (g_rev >= 2u) {
        uint64_t x = *(volatile uint64_t *)(uintptr_t)(g_rsdp + 24u);
        if (x != 0ull && x < 0x100000000ull) {
            xsdt = (uint32_t)x;
        }
    }
    rsdt = rd_u32(g_rsdp + 16u);

    addr = (xsdt != 0u) ? xsdt : rsdt;
    if (addr == 0u || !header_valid(addr, &len)) {
        return 0;
    }
    entries = (len - 36u) / ((xsdt != 0u) ? 8u : 4u);
    if (entries > ACPI_MAX_TABLES) {
        entries = ACPI_MAX_TABLES;
    }
    for (uint32_t i = 0u; i < entries; ++i) {
        uint32_t t;
        if (xsdt != 0u) {
            uint64_t v = *(volatile uint64_t *)(uintptr_t)(addr + 36u + i * 8u);
            if (v >= 0x100000000ull) {
                continue;
            }
            t = (uint32_t)v;
        } else {
            t = rd_u32(addr + 36u + i * 4u);
        }
        add_table(t);
    }
    parse_s5();
    g_present = 1;
    return 1;
}

int acpi_s5_ready(void)  { return g_s5_ready; }
uint16_t acpi_s5_port(void) { return g_s5_port; }
uint8_t acpi_s5_type(void) { return g_s5_type; }

int acpi_poweroff(void)
{
    if (!g_s5_ready) {
        return 0;
    }
    /* SLP_TYP << 10 | SLP_EN(bit13)。固件收到后自行切断电源，正常不会返回。 */
    outw(g_s5_port, (uint16_t)((uint16_t)(g_s5_type << 10) | 0x2000u));
    for (volatile uint32_t i = 0u; i < 200000u; ++i) {
        __asm__ volatile("pause");
    }
    /* QEMU 与部分固件只认 SLP_TYP=0 为软关机，补写一次兜底；
     * 固件不支持的 sleep type 会被忽略，不会误触发休眠。 */
    if (g_s5_type != 0u) {
        outw(g_s5_port, 0x2000u);
        for (volatile uint32_t i = 0u; i < 200000u; ++i) {
            __asm__ volatile("pause");
        }
        /* VirtualBox 等固件的 _S5_ 用 SLP_TYP=5。 */
        outw(g_s5_port, (uint16_t)((5u << 10) | 0x2000u));
    }
    for (volatile uint32_t i = 0u; i < 1000000u; ++i) {
        __asm__ volatile("pause");
    }
    return 1;                       /* 固件没断电时由调用方停机兜底 */
}

int acpi_present(void) { return g_present; }
uint64_t acpi_mb2_raw_rsdp(void) { return g_mb2_raw; }
int acpi_rsdp_from_mb2(void) { return g_from_mb2; }
uint32_t acpi_rsdp_addr(void) { return g_rsdp; }
uint8_t acpi_rsdp_revision(void) { return g_rev; }
const char *acpi_oem_id(void) { return g_oem; }
uint32_t acpi_table_count(void) { return g_table_count; }

uint32_t acpi_table_sig_raw(uint32_t index)
{
    if (index >= g_table_count) {
        return 0u;
    }
    return rd_u32(g_tables[index]);
}

const char *acpi_table_sig(uint32_t index)
{
    static char buf[5];
    if (index >= g_table_count) {
        return "";
    }
    copy4(buf, (const char *)(uintptr_t)g_tables[index]);
    return buf;
}

const void *acpi_table_at(uint32_t index)
{
    if (index >= g_table_count) {
        return (const void *)0;
    }
    return (const void *)(uintptr_t)g_tables[index];
}

const void *acpi_find_table(const char *sig)
{
    for (uint32_t i = 0u; i < g_table_count; ++i) {
        if (sig_eq((const char *)(uintptr_t)g_tables[i], sig)) {
            return (const void *)(uintptr_t)g_tables[i];
        }
    }
    return (const void *)0;
}

uint32_t acpi_mcfg_count(void)
{
    const uint8_t *m = (const uint8_t *)acpi_find_table("MCFG");
    uint32_t len;

    if (m == (const uint8_t *)0) {
        return 0u;
    }
    len = *(const uint32_t *)(const void *)(m + 4u);
    if (len < 44u) {
        return 0u;
    }
    /* 头 36 + 8 保留 = 44，之后每条 16 字节 */
    return (len - 44u) / 16u;
}

int acpi_mcfg_at(uint32_t index, uint64_t *base, uint16_t *seg,
                 uint8_t *bus_start, uint8_t *bus_end)
{
    const uint8_t *m = (const uint8_t *)acpi_find_table("MCFG");
    uint32_t count = acpi_mcfg_count();
    const uint8_t *e;

    if (m == (const uint8_t *)0 || index >= count) {
        return 0;
    }
    e = m + 44u + index * 16u;
    if (base != (uint64_t *)0) {
        uint64_t v = *(const uint64_t *)(const void *)e;
        *base = v;
    }
    if (seg != (uint16_t *)0) {
        *seg = *(const uint16_t *)(const void *)(e + 8u);
    }
    if (bus_start != (uint8_t *)0) {
        *bus_start = e[10];
    }
    if (bus_end != (uint8_t *)0) {
        *bus_end = e[11];
    }
    return 1;
}

int acpi_ecam_for_bus(uint16_t seg, uint8_t bus, uint64_t *base)
{
    uint32_t n = acpi_mcfg_count();

    for (uint32_t i = 0u; i < n; ++i) {
        uint64_t b = 0ull;
        uint16_t s = 0u;
        uint8_t lo = 0u;
        uint8_t hi = 0u;

        if (!acpi_mcfg_at(i, &b, &s, &lo, &hi)) {
            continue;
        }
        if (s == seg && bus >= lo && bus <= hi && b != 0ull) {
            if (base != (uint64_t *)0) {
                *base = b;
            }
            return 1;
        }
    }
    return 0;
}

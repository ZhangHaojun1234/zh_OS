/* ata.c - ATA PIO（LBA28，主通道 0x1F0），纯轮询不做中断，只认主设备。
 * 每个端口操作前插一段 ~400ns 延时（连读 0x3F6 四次），够 ATA 规范对写命令后
 * 和读数据前的插空要求。从 CD 启动时主通道往往没有硬盘，ata_init 找不到盘，
 * ata_read/write 直接给 ATA_ENODEV，上层据此退回内存态账户表。 */

#include "ata.h"
#include "ahci.h"   /* [ADD] M31：AHCI 后端 */
#include "nvme.h"   /* [ADD] M32：NVMe 后端 */

/* 真正的不带延时的原始 inb（供延时函数自身使用，避免递归）。 */
static inline uint8_t ata_inb_raw(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/* 400ns 延时：连续读 4 次备用状态寄存器（0x3F6）。每次 inb 在真实硬件上
 * 耗时远大于 100ns，4 次合计稳定超过 400ns，且不依赖 PIT/时钟。 */
static void ata_delay_400ns(void)
{
    (void)ata_inb_raw(ATA_PRIMARY_CTRL);
    (void)ata_inb_raw(ATA_PRIMARY_CTRL);
    (void)ata_inb_raw(ATA_PRIMARY_CTRL);
    (void)ata_inb_raw(ATA_PRIMARY_CTRL);
}

/* 端口 IO 全部为模块内 static，避免与其它 .c 里的同名 inline 冲突。
 * 每次读写前先 ata_delay_400ns() 满足 ATA 对端口操作间隔的要求。 */
static inline void ata_outb(uint16_t port, uint8_t value)
{
    ata_delay_400ns();
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t ata_inb(uint16_t port)
{
    ata_delay_400ns();
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline uint16_t ata_inw(uint16_t port)
{
    ata_delay_400ns();
    uint16_t value;
    __asm__ volatile("inw %w1, %0" : "=a"(value) : "d"(port));
    return value;
}

/* 模块内缓存：ata_init 检测到的"磁盘是否存在"。 */
static int g_ata_present = 0;

/* 等待设备就绪（BSY 清、DRDY 置），超时返回 ATA_EIO。 */
static int ata_wait_ready(void)
{
    /* [N6] 同上：100 万次 port I/O 在 KVM 下能卡住几分钟，降到 5 万次。
     * [N6 b69] 误改的 2000 次一并恢复：这层超时同样会把抖动放大成 EIO。 */
    for (uint32_t i = 0; i < 20000u; ++i) {
        const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
        if ((st & ATA_SR_BSY) == 0u && (st & ATA_SR_DRDY) != 0u) {
            return ATA_OK;
        }
        if (st & ATA_SR_ERR) {
            return ATA_EIO;
        }
    }
    return ATA_EIO;  /* 超时 */
}

/* 等待数据就绪（BSY 清、DRQ 置）；可同时检测 ERR。err 返回时 *err=1。 */
static int ata_wait_drq(int *err)
{
    /* [N6] 超时从 100 万次降到 5 万次。原来一旦 DRQ 等不到就是 100 万次
     * port I/O（KVM 下每次都是 VMExit），一个页要 8 个扇区，整条加载链会
     * 卡在内核态几分钟，看起来就像死机。5 万次约 100ms，足够正常命令完成。
     * [N6 b69] 之前误改成 2000 次（约 4ms）：QEMU 宿主文件后端 IO 一抖动
     * 就整条命令报 EIO，.so 被读成一片 0（dl-setup_hash 断言的根因）。
     * 恢复 5 万次——轮询一旦 DRQ 就返回，只有真失败才吃满超时。 */
    for (uint32_t i = 0; i < 50000u; ++i) {
        const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
        if (st & ATA_SR_ERR) {
            if (err != 0) {
                *err = 1;
            }
            return ATA_EIO;
        }
        if ((st & ATA_SR_BSY) == 0u && (st & ATA_SR_DRQ) != 0u) {
            return ATA_OK;
        }
    }
    return ATA_EIO;  /* 超时 */
}

int ata_init(void)
{
    g_ata_present = 0;

    /* 选择主设备（master，LBA 模式）：0xE0 = 1110 0000b
     *   bit7=1 恒 1；bit6=1 LBA；bit5=1 恒 1；bit4=0 主设备；bit3..0 = LBA 高 4 位(0)。 */
    ata_outb(ATA_PRIMARY_DRIVE, 0xE0u);

    /* 软件复位握手：先对控制寄存器发 SRST 再清除，确保设备处于已知状态。 */
    ata_outb(ATA_PRIMARY_CTRL, 0x02u);   /* SRST = 1 */
    ata_outb(ATA_PRIMARY_CTRL, 0x00u);   /* SRST = 0 */
    if (ata_wait_ready() != ATA_OK) {
        return ATA_ENODEV;
    }

    /* 发 IDENTIFY 命令（0xEC），看设备是否回送 512 字节识别数据。 */
    ata_outb(ATA_PRIMARY_CMD, ATA_CMD_IDENTIFY);

    int err = 0;
    /* 等待 DRQ（识别数据就绪）或 ERR（不是普通硬盘，例如 ATAPI/CD 会 abort）。 */
    if (ata_wait_drq(&err) != ATA_OK) {
        /* 超时或 ERR：主通道上没有普通 ATA 硬盘。 */
        return ATA_ENODEV;
    }

    /* 识别数据到达：读掉 256 个 16 位字（不关心内容），随后设备回到就绪。 */
    for (uint32_t i = 0; i < 256u; ++i) {
        (void)ata_inw(ATA_PRIMARY_DATA);
    }

    g_ata_present = 1;
    return ATA_OK;
}

int ata_disk_present(void)
{
    /* [ADD] M31/M32：NVMe 或 AHCI 上挂着盘也算"有盘"。上层只认这一句，
     * 所以只要有一边能用，它们就照常跑。 */
    if (nvme_ready()) {
        return 1;
    }
    if (ahci_ready()) {
        return 1;
    }
    return g_ata_present;
}


/* [ADD] M49b: 字符串端口 I/O。逐字 outw/inw 每写 2 字节就触发一次 VM 陷入，
 * VirtualBox 下实测每扇区 ~18ms；改用 rep outsw/rep insw 一条指令搬完整扇区，
 * 大幅减少陷入次数。 */
static inline void ata_outsw(uint16_t port, const void *buf, uint32_t words)
{
    uint16_t p = port;
    const void *src = buf;
    uint32_t cnt = words;
    __asm__ volatile("rep outsw" : "+S"(src), "+d"(p), "+c"(cnt) : : "memory");
}

static inline void ata_insw(uint16_t port, void *buf, uint32_t words)
{
    /* [N6] 用 rep insw 一次搬完 512 字节。上一版之所以只能搬回第一个字，是因为
     * 内联约束把缓冲区写成了 RSI（"+S"）—— insw 的目的地址在 RDI（ES:DI），
     * 端口在 DX。改成 "+D" 之后一次指令搬 256 个字：PIO 的每个 inw 都是一个
     * VMExit，逐字读一页要 2048 次，加载 44 个依赖库（16MB）会卡上几分钟。 */
    uint64_t d = (uint64_t)(uintptr_t)buf;
    uint64_t c = (uint64_t)words;
    __asm__ volatile("rep insw"
                     : "+D"(d), "+c"(c)
                     : "d"(port)
                     : "memory");
}

int ata_read_sector(uint32_t lba, uint8_t *buf)
{
    if (buf == 0) {
        return ATA_EIO;
    }
    /* [ADD] M31/M32：先 NVMe、再 AHCI，最后才是 IDE PIO。真机没有 IDE 端口，
     * 但 ext2 / 用户表这些上层代码不该知道自己踩在什么控制器上。 */
    if (nvme_ready()) {
        return nvme_read_sector(lba, buf);
    }
    if (ahci_ready()) {
        return ahci_read_sector(lba, buf);
    }
    if (!g_ata_present) {
        return ATA_ENODEV;
    }

    /* 选择主设备 + LBA 高 4 位（0），并等待就绪。 */
    ata_outb(ATA_PRIMARY_DRIVE, 0xE0u | (uint8_t)((lba >> 24u) & 0x0Fu));
    if (ata_wait_ready() != ATA_OK) {
        return ATA_EIO;
    }

    /* 写 LBA 与扇区数（LBA28）。 */
    ata_outb(ATA_PRIMARY_SECTORS, 0x01u);          /* 读 1 个扇区 */
    ata_outb(ATA_PRIMARY_LBALO, (uint8_t)(lba & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAMID, (uint8_t)((lba >> 8u) & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAHI, (uint8_t)((lba >> 16u) & 0xFFu));

    /* 发读命令（0x20）。 */
    ata_outb(ATA_PRIMARY_CMD, ATA_CMD_READ);

    int err = 0;
    if (ata_wait_drq(&err) != ATA_OK) {
        return ATA_EIO;
    }

    /* DRQ 已置：rep insw 一次搬 256 个 16 位字 = 512 字节。 */
    ata_insw(ATA_PRIMARY_DATA, buf, 256u);

    /* 等待命令完成（BSY 清），并确认未出错。 */
    for (uint32_t i = 0; i < 2000u; ++i) {
        const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
        if ((st & ATA_SR_BSY) == 0u) {
            return (st & ATA_SR_ERR) ? ATA_EIO : ATA_OK;
        }
    }
    return ATA_EIO;
}

int ata_write_sector(uint32_t lba, const uint8_t *buf)
{
    /* [ADD] M31/M32：写路径同理 */
    if (nvme_ready()) {
        return nvme_write_sector(lba, buf);
    }
    if (ahci_ready()) {
        return ahci_write_sector(lba, buf);
    }
    if (buf == 0) {
        return ATA_EIO;
    }
    if (!g_ata_present) {
        return ATA_ENODEV;
    }

    ata_outb(ATA_PRIMARY_DRIVE, 0xE0u | (uint8_t)((lba >> 24u) & 0x0Fu));
    if (ata_wait_ready() != ATA_OK) {
        return ATA_EIO;
    }

    ata_outb(ATA_PRIMARY_SECTORS, 0x01u);
    ata_outb(ATA_PRIMARY_LBALO, (uint8_t)(lba & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAMID, (uint8_t)((lba >> 8u) & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAHI, (uint8_t)((lba >> 16u) & 0xFFu));

    ata_outb(ATA_PRIMARY_CMD, ATA_CMD_WRITE);

    int err = 0;
    if (ata_wait_drq(&err) != ATA_OK) {
        /* 写命令被拒绝（典型是只读介质/CD）：映射为 ATA_EROFS 便于上层区分。 */
        return ATA_EROFS;
    }

    ata_outsw(ATA_PRIMARY_DATA, buf, 256u);

    /* 等待命令完成（BSY 清）；写失败（如介质只读）一律按 ATA_EROFS 报。 */
    for (uint32_t i = 0; i < 2000u; ++i) {
        const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
        if ((st & ATA_SR_BSY) == 0u) {
            return (st & ATA_SR_ERR) ? ATA_EROFS : ATA_OK;
        }
    }
    return ATA_EROFS;
}

/* [ADD] B 组第 3 个功能：主通道从设备（slave）读扇区。只追加，上面的 ata_init /
 * ata_read_sector / ata_write_sector 一行没动。QEMU 里 -drive file=data.img,if=ide,index=1
 * 把第二块盘放在主通道从设备，所以这里把驱动器选择字节从 0xE0（master）换成 0xF0（slave），
 * 其余时序完全复用已有的 static 辅助函数（ata_outb / ata_inb / ata_inw / ata_wait_*）。
 * 从设备不存在时，选中后读状态寄存器要是 0x00（浮空、无设备）或 0xFF（总线浮高），
 * 直接返回 ATA_ENODEV，免得在不存在设备上忙等 1e6 次。 */

/* 选中主通道从设备并做存在性判断：存在返回 ATA_OK，不存在返回 ATA_ENODEV。 */
static int ata_select_slave(uint32_t lba)
{
    /* bit7=1, bit6=1(LBA), bit5=1, bit4=1(slave), bit3..0=LBA 高 4 位 */
    ata_outb(ATA_PRIMARY_DRIVE, 0xF0u | (uint8_t)((lba >> 24u) & 0x0Fu));
    ata_delay_400ns();
    const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
    if (st == 0x00u || st == 0xFFu) {
        return ATA_ENODEV;   /* 没有从设备 */
    }
    return ATA_OK;
}

int ata_read_sectors_slave(uint32_t lba, uint32_t count, uint8_t *buf)
{
    uint32_t i;

    if (buf == 0 || count == 0u) {
        return ATA_EIO;
    }
    if (count > 128u) {
        count = 128u;               /* 一次最多 64KB，别让 DRQ 轮询等太久 */
    }
    if (ata_select_slave(lba) != ATA_OK) {
        return ATA_ENODEV;
    }
    if (ata_wait_ready() != ATA_OK) {
        return ATA_EIO;
    }
    ata_outb(ATA_PRIMARY_SECTORS, (uint8_t)(count & 0xFFu));
    ata_outb(ATA_PRIMARY_LBALO, (uint8_t)(lba & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAMID, (uint8_t)((lba >> 8u) & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAHI, (uint8_t)((lba >> 16u) & 0xFFu));
    ata_outb(ATA_PRIMARY_CMD, ATA_CMD_READ);

    for (i = 0u; i < count; ++i) {
        int err = 0;
        if (ata_wait_drq(&err) != ATA_OK) {
            return ATA_EIO;
        }
        ata_insw(ATA_PRIMARY_DATA, buf + (uint64_t)i * 512u, 256u);
    }
    for (i = 0u; i < 2000u; ++i) {
        const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
        if ((st & ATA_SR_BSY) == 0u) {
            return (st & ATA_SR_ERR) ? ATA_EIO : ATA_OK;
        }
    }
    return ATA_EIO;
}

int ata_read_sector_slave(uint32_t lba, uint8_t *buf)
{
    if (buf == 0) {
        return ATA_EIO;
    }
    if (ata_select_slave(lba) != ATA_OK) {
        return ATA_ENODEV;
    }
    if (ata_wait_ready() != ATA_OK) {
        return ATA_EIO;
    }

    /* 与主盘读相同的 LBA28 读数流程，只是设备已在上面选成从盘。 */
    ata_outb(ATA_PRIMARY_SECTORS, 0x01u);
    ata_outb(ATA_PRIMARY_LBALO, (uint8_t)(lba & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAMID, (uint8_t)((lba >> 8u) & 0xFFu));
    ata_outb(ATA_PRIMARY_LBAHI, (uint8_t)((lba >> 16u) & 0xFFu));

    ata_outb(ATA_PRIMARY_CMD, ATA_CMD_READ);

    int err = 0;
    if (ata_wait_drq(&err) != ATA_OK) {
        return ATA_EIO;
    }

    /* DRQ 已置：rep insw 一次搬 256 个 16 位字 = 512 字节。 */
    ata_insw(ATA_PRIMARY_DATA, buf, 256u);

    for (uint32_t i = 0; i < 2000u; ++i) {
        const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
        if ((st & ATA_SR_BSY) == 0u) {
            return (st & ATA_SR_ERR) ? ATA_EIO : ATA_OK;
        }
    }
    return ATA_EIO;
}

/* [ADD] M49：多扇区 PIO 写。一条 WRITE SECTORS 命令最多 255 个扇区，
 * 每扇区之间等 DRQ，最后等 BSY 清。NVMe/AHCI 路径退化为逐扇区循环。 */
int ata_write_run(uint32_t lba, const uint8_t *buf, uint32_t nsec)
{
    uint32_t done = 0u;

    if (buf == (const uint8_t *)0 || nsec == 0u) {
        return ATA_EIO;
    }
    if (nvme_ready()) {
        for (uint32_t i = 0u; i < nsec; ++i) {
            if (nvme_write_sector(lba + i, buf + (uint64_t)i * 512u) != 0) {
                return ATA_EIO;
            }
        }
        return ATA_OK;
    }
    if (ahci_ready()) {
        for (uint32_t i = 0u; i < nsec; ++i) {
            if (ahci_write_sector(lba + i, buf + (uint64_t)i * 512u) != 0) {
                return ATA_EIO;
            }
        }
        return ATA_OK;
    }
    if (!g_ata_present) {
        return ATA_ENODEV;
    }

    while (done < nsec) {
        uint32_t chunk = nsec - done;
        uint32_t l = lba + done;
        int err = 0;
        uint32_t s, i;

        if (chunk > 255u) {
            chunk = 255u;
        }
        ata_outb(ATA_PRIMARY_DRIVE, 0xE0u | (uint8_t)((l >> 24u) & 0x0Fu));
        if (ata_wait_ready() != ATA_OK) {
            return ATA_EIO;
        }
        ata_outb(ATA_PRIMARY_SECTORS, (uint8_t)chunk);
        ata_outb(ATA_PRIMARY_LBALO, (uint8_t)(l & 0xFFu));
        ata_outb(ATA_PRIMARY_LBAMID, (uint8_t)((l >> 8u) & 0xFFu));
        ata_outb(ATA_PRIMARY_LBAHI, (uint8_t)((l >> 16u) & 0xFFu));
        ata_outb(ATA_PRIMARY_CMD, ATA_CMD_WRITE);

        if (ata_wait_drq(&err) != ATA_OK) {
            return ATA_EROFS;
        }
        for (s = 0u; s < chunk; ++s) {
            const uint8_t *p = buf + ((uint64_t)(done + s) * 512u);
            ata_outsw(ATA_PRIMARY_DATA, p, 256u);
            if (s + 1u < chunk) {
                if (ata_wait_drq(&err) != ATA_OK) {
                    return ATA_EIO;
                }
            }
        }
        for (i = 0u; i < 2000u; ++i) {
            const uint8_t st = ata_inb(ATA_PRIMARY_CMD);
            if ((st & ATA_SR_BSY) == 0u) {
                if (st & ATA_SR_ERR) {
                    return ATA_EROFS;
                }
                break;
            }
        }
        done += chunk;
    }
    return ATA_OK;
}

# zh_OS 1.0 (x86_64)

第一个正式版。从 `0.2beta` 的"32 位起步、64 位成型"走到现在：64 位长模式、独立页表、
ring3 用户态与系统调用、ramfs/ext2/VFS、图形帧缓冲控制台、PCI/AHCI/NVMe/xHCI 驱动，
以及能在真机（Redmi Book 14 2026）上完整跑起来的那一套分辨率方案。

## 主要变化

### 显示

- 图形帧缓冲控制台：GRUB 通过 Multiboot2 framebuffer 标签把 GOP/VBE 模式交给内核，
  内核自己用 8x16 点阵逐像素画字，行列按 `宽/8`、`高/16` 实时算，和 Linux fbcon 同构。
- `videomode`：报告当前 `宽度x高度x位深`、`pitch`、`text grid 列x行`。
- 分辨率菜单（M34）：内核的 Multiboot2 头一旦带帧缓冲请求标签，GRUB 就按"头里写的
  宽高"选模式，`gfxpayload`/`gfxmode` 会被静默忽略。所以改成"一个分辨率编一个内核变体"：
  `zh_OS_fb.elf`（交给固件挑）/ `zh_OS_fb1200.elf`(1920x1200x32) /
  `zh_OS_fb800.elf`(1280x800x32) / `zh_OS_fb768.elf`(1024x768x32)，
  GRUB 菜单 5 项直接加载对应 ELF。UEFI 侧这些变体全部打进 `BOOTX64.EFI` 的 memdisk。
- `fontscale <1..4>`：不改硬件模式，把字模按 NxN 像素画大，专治高分屏"字太小"。
- `res <W>x<H>`：运行时切模式走 Bochs VBE dispi（`0x1CE/0x1CF`，先验 `0xB0C0..0xB0C5`）。
  QEMU/Bochs 可用；真机 Intel 核显没有这套寄存器，会明确报 `the video device refused that mode`。
- 帧缓冲加速：页表 PAT 的 PA4 设成 WC（写合并）+ 2MB 大页 PAT 位；32bpp 像素单次 32 位
  写、`fill_rect` 行内连续写、`fb_scroll` 8 字节拷贝；并新增 `drivers/mtrr.c` 用 MTRR
  把帧缓冲显式标成 WC（固件那条 UC 的 MTRR 会压过 PAT，最严格类型胜出）。
- 两个诊断命令：`memtype` 打印 MTRRdefType 与全部 variable MTRR，并报帧缓冲被 WC
  覆盖多少字节；`bench` 用 `RDTSC` 量整屏写入的 `cycles/byte`（3 左右 = WC 生效）。

### 架构与进程

- 两阶段引导 → 32 位保护模式 → 4 级页表 → long mode，一条龙。
- 低 1GB 用 2MB 大页恒等映射；设备内存（LFB）另建页表。
- 每进程独立 CR3、内核栈 + TSS，`syscall`/`int 0x80` 双入口。
- 多任务调度（PIT 抢占 + 就绪队列）、`fork`（COW 写时复制）、`exec`/`wait`/`exit`、
  `.bss` 按需映射、信号（`sigreturn` 恢复现场）。
- 真 ELF64 用户程序由内核 ELF loader 装进 ring3；`/bin/ls.elf`、`/bin/cat.elf`。

### 文件系统

- `ramfs`（内存 FS）、只读 FAT16、读写 ext2（`ext2create`/`ext2rm`/`ext2big` 全链路）。
- VFS 统一命名空间：最长前缀匹配挂载表，`mount`/`umount`/`ls`/`cd`/`cat`/`touch`/`rm`。
- 每进程 fd 表、嵌入式 ELF 铺进 `/bin`。

### 设备与总线

- `pci`：`0xCF8/0xCFC` 枚举（真机 Intel 新平台只暴露 bus 0，多总线要 ACPI MCFG/ECAM）。
- `ahci`：控制器/端口信息 + LBA0 DMA 读。
- `nvme`：控制器/namespace + LBA2 队列读写。
- `usb`：xHCI 初始化 + HID 键盘（Link TRB 单写、每槽独立 8 字节报告缓冲、常驻 IN 传输、
  环满重配端点），并输出 `ring enq/pending/evt deq` 计数。

### 文档

- `README.md` 与 `COMMANDS.txt` 与命令表保持同步（当前 67 条内置命令）。
- 版本号只有一个来源（`kernel/version.h`），构建时校验脚本侧一致性。

## 真机实测（Redmi Book 14 2026）

- U 盘按 DD 方式写入 ISO，UEFI 关闭 Secure Boot 后可启动到登录界面。
- 内置键盘走 i8042/PS-2，可正常输入。
- `date`、`diskinfo`、`pci`（21 个 bus-0 设备）、`usb`（xHCI `0:13.0/0:13.2`，BAR0 `0x19400000`）
  均正常执行；NVMe 因为挂在 PCIe 根端口后（bus 1+）暂未枚举，属已知限制。
- 2880x1800 原生面板下用 GRUB 的分辨率菜单项 + `fontscale` 解决"字太小"。
- ACPI 关机/重启未实现，`shutdown` 只停机，需长按电源键。

## 已知限制

- 真机 `res` 不可用（Bochs VBE dispi 私有接口不存在）。
- 真机 NVMe 未见（需要 ACPI MCFG/ECAM 的多总线枚举）。
- USB 键盘只在 QEMU 验过，真机插外接键盘仍需继续调。
- 没有 ACPI 关机/重启。

## 产物

- `zh_OS-1.0.iso`：Hybrid ISO（BIOS El Torito + UEFI FAT 双入口），可直接
  `qemu-system-x86_64 -cdrom zh_OS-1.0.iso -m 128`，也可 DD 到 U 盘在真机启动。

# zh_OS 1.0 (x86_64)

zh_OS 是一个从零自研的 x86_64 操作系统：GRUB2 + Multiboot2 引导，NASM 加不带 libc 的
freestanding C。现在有长模式、4 级页表、GDT、IDT/ISR/PIC、PS/2 键盘鼠标、仿 Linux 的账户
登录、内置 Shell、ramfs / ext2 / FAT16、ATA/AHCI/NVMe、e1000 网络与 TLS，以及 **M52 图形
桌面 2.0**（后台缓冲合成、双工作区、可缩放/最大化/最小化的窗口、窗口内 Terminal
直接复用完整内核命令表、真实 ramfs 文件浏览、内置 HTTP 浏览器（文字 + 图片缩略图）、顶栏日历/通知/快捷设置）。文本控制台仍然保留，
Shell 里执行 `desktop` 进桌面，Esc 回文本模式。

版本号只有一个来源，kernel/version.h 的 ZH_OS_VERSION_TEXT。启动横幅、uname、登录横幅、
GRUB 菜单项都从它取；build.sh 构建时会拿脚本侧的 VERSION_TEXT 跟它对一遍，改一处忘了另一处
直接报错，不会悄悄漂版本。

## 浏览器路线

2026-11-22 起，浏览器主线改为**原生 Chromium 长期路线**：先补 Linux x86_64 系统调用门、
任务/线程、动态 ELF、`mmap` 和网络栈，再运行上游 Chromium。远程 Edge 方案已于 2026-11-29
全部删除（代码、脚本、截图都不再保留）。Gate 计划和第一步见
`docs/Chromium原生路线.md`。

开发在 Windows 11 上，构建放在 WSL2 的 Ubuntu 里跑。脚本全是 Linux 的 `.sh`，一律在 WSL
内执行，不生成任何 `.bat`。产物是 zh_OS-1.0.iso，Hybrid ISO，QEMU / VirtualBox / VMware
都能用。

内置账户两个：`root`（uid 0 / gid 0 / `/root` / 管理员）和 `zh`（uid 1000 / gid 1000 /
`/home/zh`），初始密码都是 `zh`，`useradd` 新加的账户也一样。

账户默认只在内存里，重启就复位。启动时挂一块可写盘
（`-drive file=disk.img,format=raw,if=ide`），内核会在登录前从 `LBA 200-207` 读回账户表，
`useradd` / `passwd` 成功立刻写回，账户和密码能跨重启留下。只从 CD 启动的话没有可写目标，
这两个命令会多打一行黄字 `[warn] disk read-only, changes lost on reboot`。

## 目录结构

```
zh_OS/
├── boot/           引导代码（Multiboot2 头、32->64 位两段式入口、临时页表）
├── kernel/         内核核心（GDT、页表、IDT、中断分发、PIC、控制台、主入口、版本头）
│   ├── version.h   全项目唯一的版本号宏（ZH_OS_VERSION_TEXT）
│   ├── tss.c       64 位 TSS + 重建 7 项 GDT + ltr（M1 ring3 的前提）
│   ├── ring3.asm   进 ring3 保存内核现场 / usermode_resume 回内核（M2）
│   ├── usermode.c  ring3 自检：拼机器码、页表 U/S 置位、iretq 降权（M1）
│   ├── syscall.c   int 0x80 门、sys_write/ticks/exit/cpl（M2）、putc/sleep（M4）、fork/wait（M7）、exec（M8）
│   ├── syscall64.c N1-N3：syscall 入口、Linux ABI、CLONE_VM/futex/TLS、mmap/brk、openat/statx/getdents64/memfd
│   ├── syscall64_entry.asm N1.2：syscall 入口，切到当前任务内核栈并构造 struct regs
│   ├── task.c      M4 进程与调度：64 个 TCB、引导帧、时钟抢占、环形轮转、异常杀任务
│   ├── task_switch.asm  M4 zh_sched_enter / zh_resume_frame / zh_sched_leave
│   ├── vmm.c       M5 进程地址空间：每进程 PML4/PDPT/PD/PT、4KB 页、独立 CR3
│   ├── elf.c       M6 ELF64 装载器：校验头、按 PT_LOAD 逐段映射并拷贝、取 e_entry；N4 加 ET_DYN + RELATIVE 重定位和 AT_PHDR/PT_INTERP 记录
│   ├── klog.c      内核日志环（128 槽，dmesg 数据源）
│   └── history.c   Shell 历史（上/下箭头召回）
├── gui/            图形桌面（M52：desktop.c 合成器 + 窗口管理器 + 自绘应用图标）
├── drivers/        设备驱动（vga、keyboard、pit、ata、fb）
│   ├── ata.c       ATA PIO：LBA28 读写主/从盘，LBA 200 存取用户表
│   ├── fb.c        M25 线性帧缓冲控制台：Multiboot2 标签解析 + 清屏/写字/滚屏 + res 换模式
│   ├── font8x16.c  M25 8×16 点阵字体（95 个 ASCII 字形，build/mkfont.py 生成）
│   └── font8x16.h  字体尺寸常量与 extern 声明
├── users/          账户与登录（users.c/.h、login.c/.h、users_persist.c/.h）
├── shell/          Shell（shell.c/.h、commands.c 命令表、cmd_*.c 各命令实现）
├── fs/             文件系统（ramfs.c 内存 FS、fat16.c FAT16 只读、ext2.c ext2 只读、vfs.c 统一命名空间挂载表、initrd.c 把嵌入的 ELF 铺进 /bin、file.c 每进程 fd 表）
├── user/           用户态程序（hello.c、forkdemo.c、execdemo.c、fddemo.c、wrdemo.c、spawndemo.c、argvdemo.c、reexec.c、zhsh3.c、ls.c、cat.c、cowdemo.c、demanddemo.c、spin.c、sigdemo.c、sigcatch.c、jobdemo.c、piedemo.c、auxdemo.c、dyndemo.c、interp.c：用 gcc 编成真 ELF64；user.ld/dyn.ld/interp.ld：链接脚本）
├── mm/             内核堆（heap.c：2MB 池的 first-fit + 相邻块合并）
│   └── phys.c      M3 物理内存：Multiboot2 内存图 + 4KB 页帧位图分配器
├── arch/           CPU 信息采集（cpuinfo.c，CPUID 封装）
├── docs/           历史截图（第 2 步的彩色横幅、调色板自检）
├── build/          中间产物：.o、内核 ELF、QEMU 屏取与可复用验证脚本
├── iso/            ISO 组织目录（boot/zh_OS.elf 文本、boot/zh_OS_fb.elf 图形、boot/grub/grub.cfg）
├── linker.ld       链接脚本（加载地址 0x100000，.bss 4K 对齐）
├── setup.sh        环境配置（安装依赖、可选交叉工具链、写 env.mode）
├── check.sh        只读环境体检：打印 gcc/nasm/grub-mkrescue/xorriso/qemu 版本
├── build.sh        一键编译（内核 + 用户态 ELF + 二进制嵌入）+ grub-mkrescue 出 ISO
├── env.mode        工具链路线（system-gcc / cross）
├── COMMANDS.txt    68 条内置命令速查与详解
└── README.md
```

## 一、WSL2 Ubuntu 环境准备（Windows 11）

1. 以管理员身份打开 PowerShell，安装 WSL2 与 Ubuntu：

   ```powershell
   wsl --install -d Ubuntu
   ```

   若提示需要重启，重启后按引导设置 Ubuntu 的用户名与密码。确认版本为 WSL2：

   ```powershell
   wsl -l -v
   ```

2. 进入 Ubuntu，把项目放到家目录（项目原本在 Windows 桌面时）：

   ```bash
   sudo apt update && sudo apt upgrade -y
   cp -r /mnt/c/Users/你的用户名/Desktop/zh_OS ~/zh_OS
   cd ~/zh_OS
   ```

   > 如果不复制到家目录，也可以直接在 Windows 原路径工作：
   > `cd /mnt/c/Users/你的用户名/Desktop/zh_OS`（跨文件系统编译会稍慢）。

3. 赋予脚本执行权限并初始化环境：

   ```bash
   chmod +x setup.sh check.sh build.sh
   ./setup.sh
   ./check.sh
   ```

   `setup.sh` 会安装 build-essential、nasm、grub、xorriso、mtools、qemu，并把
   `env.mode` 写成 `system-gcc`。需要源码编译 `x86_64-elf` 交叉工具链时用
   `./setup.sh --build-cross-toolchain`（耗时 20-60 分钟）。

   `check.sh` 只读检测、不安装任何东西，会打印
   `gcc / nasm / grub-mkrescue / xorriso / qemu-system-x86_64` 的版本及修复建议，
   排错时先跑它。

## 二、构建

```bash
cd ~/zh_OS
bash tools/get_grub_efi.sh   # 可选：准备 UEFI 引导模块（不跑也能构建，只是 ISO 仅 BIOS 启动）
./build.sh
```

| 产物 | 说明 |
| --- | --- |
| `zh_OS-1.0.iso` | 可启动 ISO，供 QEMU / VirtualBox / VMware 使用 |
| `build/zh_OS.elf` | 内核 ELF（调试用） |
| `iso/` | ISO 组织目录（`iso/boot/zh_OS.elf`、`iso/boot/grub/grub.cfg`） |

ISO 是 **BIOS + UEFI 双启动**的：BIOS 走 `boot/grub/i386-pc/eltorito.img`，UEFI 走
`EFI/efi.img`（内含 `grub-mkstandalone` 打出来的 `BOOTX64.EFI`）。后者需要 grub 的
`x86_64-efi` 模块，仓库里不带（4MB 二进制），所以先跑 `bash tools/get_grub_efi.sh`
把它下到 `tools/grub-efi/`；没跑也能构建，但构建结束时会明确打印
`启动支持 : 仅 BIOS（UEFI 需要先跑 bash tools/get_grub_efi.sh）`，不会悄悄少东西。

`build.sh` 读取 `env.mode` 决定工具链（`system-gcc` 用系统 gcc/ld，`cross` 用
`toolchain/bin/x86_64-elf-gcc`）。它会自动扫描
`kernel/ boot/ drivers/ mm/ shell/ users/` 顶层的所有 `.c` / `.asm`，
头文件搜索路径为 `-I kernel -I drivers -I users -I shell`，
这些目录不需要手工维护编译列表。

`arch/` 与 `fs/` 不在自动扫描列表内，新文件必须显式追加一行
`SOURCES+=("$ROOT/fs/xxx.c")  # [ADD]`（`arch/cpuinfo.c`、`fs/ramfs.c`、
`fs/fat16.c`、`fs/ext2.c` 就是这样登记的）。反过来，给 `drivers/` 或 `users/` 已自动扫描的
文件再写 `SOURCES+=` 会让同一个 `.o` 被链接两次，报 multiple definition。

关键编译选项（缺一不可）：

```
-m64 -ffreestanding -fno-pie -mno-red-zone -mcmodel=small
-Wall -Wextra -fno-stack-protector -nostdlib
```

可选开关：`ZH_VGA_SELFTEST=1 ./build.sh` 编入启动时的 16 色前景自检（默认关闭）。

> 改动任何源码后都要重新执行 `./build.sh` 生成新 ISO，旧 ISO 不会自动更新。
> 可用 `strings build/zh_OS.elf | grep -E 'Welcome back|built-in commands|command not found'`
> 确认新代码确实编进去了。

## 三、常见报错与修复

`未找到 env.mode` / `env.mode 为空`

先运行 `./setup.sh`；它会写入 `system-gcc`。也可手动：

```bash
echo system-gcc > env.mode
```

`未找到 grub-mkrescue` / `grub-mkrescue: command not found`

`grub-mkrescue` 由 `grub-pc-bin` 提供（不是 `grub2` 包），且生成 ISO 还需要 xorriso/mtools：

```bash
sudo apt-get update
sudo apt-get install -y grub-pc-bin grub-common xorriso mtools
```

漏 `-mno-red-zone` 导致随机崩溃 / 三重异常

x86-64 SysV ABI 允许函数在 `rsp` 下方 128 字节的 "red zone" 存临时数据而不调整栈指针；
但 CPU 发生中断/异常时会无条件把中断帧压到当前 `rsp` 之下，直接覆盖这片区域。
内核代码运行在 ring 0、随时可能被中断，因此必须加 `-mno-red-zone`。
漏掉时症状是"看起来能跑，一开中断就随机死"，且不报错，最难排查。

漏 `-fno-stack-protector` 导致 `__stack_chk_fail` 未定义

GCC 默认会插入栈保护代码并调用 libc 的 `__stack_chk_fail`；freestanding 内核没有 libc，
链接阶段会报 `undefined reference to '__stack_chk_fail'`。加 `-fno-stack-protector`
（本项目已加）即可。

`nasm: command not found` / `undefined reference to '_start'`

```bash
sudo apt-get install -y nasm
```

后者通常是 `boot/boot.asm` 没被编入（检查是否放在被扫描的目录顶层）或链接脚本入口写错。

屏幕上的中文变成乱码

VGA 文本模式是 CP437 字符集，没有中文字模。内核里的提示/日志必须用 ASCII；
中文只保留在注释、README 与终端脚本输出中。

## 四、首次启动与登录

1. GRUB 菜单显示 zh_OS 1.0 (x86_64)，自动进入内核。
2. 短暂显示 Linux printk 风格启动日志（banner、`gdt:` / `paging:` / `vga:` / `idt:` /
   `pic:` / `keyboard:` / `users:`，亮绿 `Long mode active.` 与 `Interrupts enabled (sti).`）。
   末尾还有一行蓝字 ATA 探测结果：挂了可写盘是 `[ATA] user table loaded from disk`，
   没挂盘是 `[ATA] no disk, using defaults`。
3. `login_screen()` 清屏，画蓝框 + 三色标题 `zh_OS 1.0 (x86_64) Login`。
4. `login: ` 输入 `zh`，`Password: ` 输入 `zh`（回显 `*`），得到亮绿
   `Welcome back, zh!` 与 `uid=1000 gid=1000 home=/home/zh shell=/bin/zhsh`。
5. 进入彩色 Shell 提示符 `[zh@zh_OS ~]$ `（root 为红色 `#`）。

连续输错 3 次密码会给出黄字重启提示，按回车后清屏重来；不存在用户与密码错误统一提示
`Login incorrect.`，不泄露账户名是否存在。

## 五、命令清单

| 命令 | 作用 | 权限 |
| --- | --- | --- |
| `help` | 彩色列出全部命令与说明 | 全部用户 |
| `clear` | 清屏 | 全部用户 |
| `echo [args...]` | 绿色输出参数（空格连接） | 全部用户 |
| `uname` | 亮绿输出 `zh_OS 1.0 (x86_64)` | 全部用户 |
| `whoami` | 输出当前用户名 | 全部用户 |
| `login` | 在当前 Shell 内重新登录，返回后提示符按新用户上色 | 全部用户 |
| `logout` | 退出 Shell，回到登录界面 | 全部用户 |
| `su [user]` | 切换用户（缺省 `root`），需输入目标账户密码 | 知道目标密码即可 |
| `useradd <name>` | 新建账户，uid/gid 递增，初始密码 `zh` | 仅 root |
| `passwd [user]` | 改自己密码；root 可用 `passwd <user>` 改他人 | 普通用户仅能改自己 |
| `color` | 8 行 × 2 列一次展示 16 种前景色 | 全部用户 |
| `reboot` | 通过 8042 键盘控制器 `0xFE` 复位 CPU | 全部用户 |
| `shutdown` | 优先经 ACPI S5 真正断电（`Powering off via ACPI S5...`）；SLP_TYP 依次尝试 DSDT `_S5_` 的值、`0`（QEMU）和 `5`（VirtualBox）；没有 FADT 电源寄存器时回退 `cli; hlt` 停机 | 全部用户 |
| `meminfo [test]` | 显示内核堆用量（pool/used/free/blocks）；`test` 跑分配/合并/越界自测 | 全部用户 |
| `uptime` | 显示开机时长 `up X hours, Y minutes, Z seconds` | 全部用户 |
| `date` | 显示 RTC 日期与时间 `YYYY-MM-DD HH:MM:SS` | 全部用户 |
| `dmesg [test]` | 显示内核日志环（启动/运行日志，带 tick）；`test` 灌满环验证覆盖 | 全部用户 |
| `cpuinfo` | 显示 CPU 厂商、型号（Brand String）、Family/Model/Stepping、特性与逻辑处理器数 | 全部用户 |
| `ls [path]` | ramfs 列目录：目录亮蓝带 `/`、文件浅灰带大小，每行 4 个 | 全部用户 |
| `cd <path>` | 切换 ramfs 当前目录（提示符路径段随之变化） | 全部用户 |
| `pwd` | 打印当前目录绝对路径 | 全部用户 |
| `cat <file>` | 打印 ramfs 文件内容，>4KB 截断并黄字提示 | 全部用户 |
| `mkdir <path>` | 新建 ramfs 目录 | root 或自己 home 子树内 |
| `touch <path>` | 新建空文件 | root 或自己 home 子树内 |
| `rm <path>` | 删除文件或空目录 | root 或自己 home 子树内 |
| `diskinfo` | 显示 ATA 主盘是否存在、账户表持久化扇区范围 | 全部用户 |
| `fatmount` | 挂载主通道第二块盘上的 FAT16（只读） | 全部用户 |
| `fatls [path]` | 列 FAT16 目录（根目录或一层子目录） | 全部用户 |
| `fatcat <path>` | 打印 FAT16 文件，>4KB 截断并黄字提示 | 全部用户 |
| `ring3` | 进 ring 3 自检：合法写入 + 被 PIT 打断 + 越权写 VGA 触发 #PF（M1） | 全部用户 |
| `syscall` | ring3 经 `int 0x80` 调内核（write/ticks/exit/cpl）再返回 Shell（M2） | 全部用户 |
| `memmap [test]` | 显示 Multiboot2 内存图 + 4KB 页帧分配器；`test` 跑分配/释放自测（M3） | 全部用户 |
| `tasks` | 打印 TCB 表：状态、累计 tick、换入次数、退出码或被杀原因（M4） | 全部用户 |
| `taskrun [fault\|dry]` | 跑两个 ring3 进程，看 A/B 被时钟抢占着交替打印并切换 CR3；`fault` 让 B 踩未映射页被杀；`dry` 只建进程打印页表（M4/M5） | 全部用户 |
| `vmspace` | 打印每个进程的 PML4/PDPT/PD/PT 物理地址、已映射的 4KB 页（VA→PA）、CR3（M5） | 全部用户 |
| `elf` | 解析内嵌的 `hello.elf`、按 PT_LOAD 装进新进程的地址空间、用 `e_entry` 进 ring3 跑完并校验退出码（M6）；`elf parse` 只解析不装载；`elf fork` 跑 fork/wait 演示（M7）；`elf exec` 从 ramfs 按路径装载并让进程 exec 掉自己（M8） | 全部用户 |
| `fd` | 装载 `/bin/fddemo.elf`，让 ring3 程序自己 `open`/`read`/`close` 一个 ELF（M9）：fd 是每进程 fd 表的下标，读偏移随 read 前移，close 后失效 | 全部用户 |
| `wr` | 装载 `/bin/wrdemo.elf`：ring3 程序 `creat` 一个文件、向同一个 fd 追加两段、`close` 后再只读 `open` 读回自己的字节（M10） | 全部用户 |
| `spawn` | 装载 `/bin/spawndemo.elf`：`fork` → 子进程 `exec` 成 `/bin/hello.elf` → 父进程 `wait` 收到 42（M10，等于 shell 执行一条外部命令的全部内核动作） | 全部用户 |
| `argv` | 装载 `/bin/argvdemo.elf`：父进程 `fork` → 子进程 `exec` 同一个程序但带上 `{"argvdemo","alpha","beta"}` → 新映像的 `_start(argc, argv)` 打印出 3 个参数、exit 0（M11，Linux `execve` 的 argv 部分） | 全部用户 |
| `mm` | 装载 `/bin/reexec.elf`：它连续 exec 自己 7 次（每次一套新 mm），用 argv 传剩余深度；命令对比前后页帧空闲数，证明旧 mm 每次都被销毁（M12，Linux `mmput()` 的雏形） | 全部用户 |
| `sh3` | 启动 `/bin/zhsh3.elf` ， 一个跑在 ring 3 的 shell：它靠 `SYS_READKEY` 一个键一个键地读、自己回显、自己拆 argv，外部命令一律 `fork` → `exec` → `wait`（M13） | 全部用户 |
| `cow` | 跑 `/bin/cowdemo.elf`：父子各写一次同一页，命令行打印 `shared / copied / faults`，证明 fork 只共享不复制、只有写过的页才复制（M15） | 全部用户 |
| `demand` | 跑 `/bin/demanddemo.elf`：它声明 64KB `.bss`（16 页）却只碰 3 页，命令打印 `cost@load` / `cost@run` / `pages materialised`，证明页在第一次访问时才出现（M16） | 全部用户 |
| `sig` | 投递一个 SIGKILL 给还没跑的自旋进程 + 跑 `/bin/sigdemo.elf`（fork→kill→waitpid），打印 `term_sig` / `exit_code=137`，证明信号在回 ring3 那一刻才送达（M17） | 全部用户 |

合计 76 条，与 `help` 输出条数一致。其中 `ls/cd/pwd/cat/mkdir/touch/rm`
操作的是 ramfs（内存文件系统），`fatls/fatcat` 操作的是 FAT16 只读盘，
`ring3/syscall` 是用户态自检，`memmap` 看物理内存，`tasks/taskrun` 看进程与调度，
`vmspace` 看每个进程自己的页表，互不覆盖、互不干扰。

未知命令：红色 `zh_OS: command not found: <cmd>` + 黄字 `Type 'help' for a list of commands.`
权限不足：红色 `Permission denied.`。
`help / color / useradd / su / logout` 等彩色输出由 `shell/shell.h` 的
`err / ok / warn / info / log / plain` 六个输出宏统一上色。

> 配色（Linux 红 / 黄 / 绿三色分级）：红 = 错误、权限拒绝、root 提示符；
> 黄 = 警告、标签、主机名、日期；绿 = 成功、普通用户、路径、正常数值与信息标题；
> 其余文字用默认浅灰 / 白。`color` 命令仍展示完整 16 色调色板（该命令本身就是颜色演示）。
> 映射集中在 `shell/shell.c` 的 `level_color()`，改一处即可全局生效。

## 六、测试步骤

### 6.1 WSL 内 QEMU（推荐）

```bash
cd ~/zh_OS
qemu-system-x86_64 -cdrom zh_OS-1.0.iso -m 128
```

关闭 QEMU：按 `Ctrl+Alt+G` 释放鼠标后关闭窗口，或在终端按 `Ctrl+C`。

需要验证磁盘功能时，再按需挂两块 IDE 盘（主盘存账户表，从盘放 FAT16 数据）：

```bash
# 主盘：16MB 全零文件即可，内核用它存 LBA 200-207 的账户表
dd if=/dev/zero of=disk.img bs=1M count=16

# 从盘：脚本用 mkfs.vfat -F 16 造 32MB 盘，并写入 hello.txt / zh.txt / sub/
./build/mkfat16_img.sh

qemu-system-x86_64 -cdrom zh_OS-1.0.iso -m 128 \
  -drive file=disk.img,format=raw,if=ide \
  -drive file=data.img,format=raw,if=ide,index=1
```

> WSL 若没装 `dosfstools`（`mkfs.vfat` 不存在）且 `sudo` 需要交互密码，
> `mkfat16_img.sh` 会自动 `apt-get download dosfstools` 再 `dpkg-deb -x`
> 解到 `build/fattools/` 直接调用，不需要 root、不改动系统。

无头回归验证（无需 X，用 HMP monitor 注入按键并截屏）可复用 `build/` 下的脚本：

```bash
bash build/qemu_verify_step5.sh        # 登录 -> help -> color -> useradd -> su root -> logout -> test
bash build/qemu_verify_extra.sh        # 未知命令 / echo / uname / whoami / passwd / shutdown
bash build/qemu_verify_reboot.sh       # reboot 后重新引导到登录界面
bash build/qemu_dump_ramfs.sh          # ramfs 七命令逐屏截图
bash build/qemu_dump_ata.sh no         # 无盘：diskinfo 黄字 + useradd 只读警告
bash build/qemu_dump_ata.sh hdd        # 有盘：useradd 持久化，重启后仍可登录
bash build/qemu_dump_ata_passwd.sh     # 改密码跨重启生效
bash build/qemu_verify_ata_regress.sh  # cpuinfo / ramfs / 历史键 / logout 回归
bash build/qemu_dump_fat.sh            # FAT16 十屏验收（mount/list/cat/子目录/ramfs 不受影响）
bash build/qemu_verify_fat_regress.sh  # 全量回归（ramfs + 时间 + cpuinfo + dmesg + diskinfo + FAT）
python3 build/check_step5.py           # Windows/WSL 侧静态检查（宏、符号、ASCII、命令表）
python3 build/parse_vga.py dump.log 'a,b,c'   # 把 xp 导出的 VGA 文本渲染成 80x25 屏幕
```

### 6.2 Windows 下 VirtualBox

先把 ISO 复制到 Windows（在 WSL 内执行，把用户名换成实际的）：

```bash
cp zh_OS-1.0.iso /mnt/c/Users/你的用户名/Desktop/
```

然后在 VirtualBox 中：

1. 新建虚拟机 → 类型 Linux，版本 Other / Unknown 64-bit
2. 内存 128 MB 以上，不创建虚拟硬盘
3. 设置 → 存储 → 光驱选择桌面上的 `zh_OS-1.0.iso`
4. 启动，GRUB 菜单出现后回车

### 6.3 Windows 下 VMware Workstation

同样先把 ISO 复制到 Windows 桌面（命令同上），然后：

1. 新建虚拟机 → 典型（或自定义）→ 稍后安装操作系统
2. 客户机操作系统选 Linux，版本 其他 Linux 2.6 x86_64
   （Other Linux 2.6.x kernel 64-bit）
3. 内存 128 MB 以上，光驱（CD/DVD）加载 `zh_OS-1.0.iso`
4. 启动虚拟机

> VirtualBox / VMware 都是 Windows 图形程序，需要在宿主机手动操作；
> 本仓库的自动化验证脚本只覆盖 QEMU（无头）。ISO 本身是标准 Hybrid ISO，
> 三种虚拟机加载的是同一个文件。
>
> 若要在图形虚拟机里验证账户持久化与 FAT16，需要再挂两块 IDE 磁盘：
> 主盘（`disk.img`，可写，供 LBA 200-207 存账户表）与从盘（`data.img`，
> FAT16 数据盘）。VirtualBox 在「设置 → 存储 → 添加硬盘」挂 VDI/VMDK，
> VMware 在「虚拟机设置 → 添加 → 硬盘」挂虚拟磁盘；顺序必须是主盘在前。

### 6.4 验收清单（QEMU 已实测通过）

| 操作 | 预期结果 |
| --- | --- |
| `login: zh` / `Password: zh` | 绿色 `Welcome back, zh!` + 绿色 `[zh@zh_OS ~]$` |
| `help` | 彩色 76 条命令列表 |
| `color` | 一屏 16 色板 |
| `ls` / `cd /home/zh` / `pwd` / `cat readme.txt` | ramfs 列目录、切目录、打印路径与文件内容 |
| `mkdir tmp` / `touch a.txt` / `rm a.txt` | ramfs 建目录、建文件、删除，均绿字反馈 |
| 普通用户 `useradd test` | 红字 `Permission denied.` |
| `su root` + `Password: zh` | 红色 `[root@zh_OS ~]#` |
| root `useradd test` | 绿色成功提示（uid=1002, default password: zh） |
| `logout` → `login: test` / `zh` | 绿色 `Welcome back, test!` |
| `passwd` 改密后重新登录 | 新密码生效 |
| 未挂磁盘时 `diskinfo` | 黄字 `no ATA disk detected` + `-hda disk.img` 提示 |
| `-drive ...if=ide` 挂盘后 `diskinfo` | 绿字 `ATA primary master: present` + `persist sectors: LBA 200-207` |
| 挂盘后 `useradd test` → `reboot` → 登录 `test` | 绿字 `Welcome back, test!`（已持久化） |
| 挂盘后 `passwd zh` → `reboot` → `zh`/新密码 | 登录成功，旧密码失败 |
| 未 `fatmount` 时 `fatls` | 红字 `not mounted, run fatmount first` |
| `fatmount` → `fatls /` | 绿字 `fat16 mounted`，列出 `HELLO.TXT ZH.TXT SUB/` |
| `fatcat /hello.txt` / `fatcat /sub/zh.txt` | 打印文件内容（8.3 名大小写不敏感） |
| `ls /`（ramfs）与 `fatls /`（FAT16） | 各自独立，ramfs 仍是 `home/ root/` |
| `shutdown` / `reboot` | 绿字 `Powering off via ACPI S5...` 后虚拟机断电退出 / 重新引导到登录界面 |

## 七、已知限制

- ext2 三级间接块没有实测：写入的分配（`ext2_map_add`）、读取的查表
  （`map_lookup` / `ext2_read_at`）、删除的递归释放（`free_ptr_tree(…, 3)`）
  三条路径都按 Linux 的三层指针树写好了，但三级间接要到
  `12 + 256 + 65536` 块之后（bs=1024 时约 64MB）才会被用到，16MB 的测试盘
  装不下。实测过的是二级间接（268KB…64MB），写到 2MB 并读回末尾标记。

- 账户持久化依赖可写磁盘：账户表默认是内存态静态数组；只有挂了 IDE 可写盘时，
  启动阶段才从 `LBA 200-207` 读回，`useradd` / `passwd` 成功后立即回写。
  只从 ISO/CD 启动时写扇区会失败（返回 `-EROFS`），此时命令仍会成功但追加黄字
  `[warn] disk read-only, changes lost on reboot`，重启后复位为 `zh`。
  密码只存 FNV-1a 64 位哈希（非密码学哈希，仅用于演示）。
- ramfs 全内存态：目录树与文件内容都在内核堆里，重启清空、不落盘；
  单目录上限 32 个子项、路径最多 8 段、`cat` 单次读上限 4KB（超出截断）。
- FAT16 只读且功能收窄：不实现写 / `mkdir` / `rm`；只解析 8.3 短文件名，
  长文件名（LFN）项被跳过；只支持根目录与一层子目录（路径最多 4 段）；
  固定读主通道的从盘，不支持分区表之外的逻辑分区扫描。
- 内存管理：`mm/heap.c` 是 2MB 静态池的 first-fit 堆（不做块拆分，支持相邻块合并、
  重复 free / 越界 / 超大分配的报错）；其上游 M3 加了 `mm/phys.c` 的 4KB 页帧位图
  分配器（解析 Multiboot2 内存图，支持单帧 / 连续 / 带对齐分配，`memmap` 可查）。
  仍然没有按页映射（`paging.c` 还是 512 个 2MB 大页恒等映射低 1GB）、没有缺页
  处理、没有独立的用户地址空间（用户窗口的虚拟地址就是物理地址直通），
  也不做 swap / CoW。
- 无 SMP：单处理器、无 APIC、无多核启动；启动 banner 只写 `#1`，不再写 `SMP`。
- 定时器有限：已实现 PIT 100Hz（`drivers/pit.c`，IRQ0 自增 `pit_ticks`），
  用于 `uptime` / `date` 与内核日志 tick；但没有定时调度、没有 APIC timer、没有墙上时钟
  时间戳（日志只带 tick 计数，不解析 RTC 之外的绝对时间）；登录连续失败 3 次后
  「按回车继续」仍是用来代替延时的。
- 能 fork/wait、能按路径 exec 换映像，但进程模型仍是最小可用版：
  M4 给了「每任务内核栈 + 时钟抢占 + 环形轮转 + 用户态异常只杀当前任务」，
  M5 给了「每进程自己的 PML4/PDPT/PD/PT + 独立 CR3 + 4KB 页」，M6 又给了
  「外部用 gcc 编出来的 ELF64 按 PT_LOAD 逐段装进进程、用 e_entry 进 ring3」
  （`taskrun` / `tasks` / `vmspace` / `elf`）。
  进程已经能自己 fork / wait / exec 了（M7 + M8），TASK_MAX=4 就是上限，fork 是全量复制
  （没有 COW，父子各占一份物理页）；exec 换下来的旧地址空间会在换 CR3 之后当场回收（M12），
  所以连续 exec 不再泄漏页表；argv 已经能跨 exec 传递（M11），但没有 envp；有每进程 fd 表
  （`/bin/*.elf` 与 home 下的文件都能 open/read/close/creat/write/unlink），但没有 dup/pipe/seek、
  没有 O_* 标志、没有 inode 权限位（仍按"root 全树 / 普通用户限 home"放行），`sys_write` 仍只认屏幕；
  每个进程的私有窗口固定 2MB，页表按需建，进程退出后由 `task_reset()` 统一回收。
  没有优先级、睡眠队列、信号、按需分页。Shell 与命令仍运行在 ring 0。
  ramfs 有当前工作目录概念（提示符路径段实时反映 `cd` 结果），但没有真正的
  inode 权限位，只有「root 全树 / 普通用户限自己 home 子树」这一层粗粒度检查。
  外加 Shell 历史的上/下箭头召回；无组合键、无功能键、无 USB 键盘。
- 显示：仅 VGA 文本模式 80x25 / CP437，无图形模式、无 UTF-8 中文字模。
- 电源管理：`reboot` 依赖 8042 复位线；`shutdown` 已支持 ACPI S5 软关机（FADT `PM1a_CNT_BLK` + DSDT `_S5_`，`acpi` 命令可查看端口与 SLP_TYP），没有电源寄存器时回退到 `cli; hlt`。ACPI 休眠（S3/S4）与重启仍未实现。
- 从 ISO 启动没有可写介质：CD/ISO 无法写入，因此持久化只在挂载可写磁盘时生效。

### ATA PIO 持久化（已实现，B 组第 2 个功能）

- 驱动接口（`drivers/ata.c`）：`ata_init()` / `ata_read_sector(lba, buf)` /
  `ata_write_sector(lba, buf)` / `ata_disk_present()`，LBA28、主通道 `0x1F0`、PIO 模式、
  每次 512 字节；另外为 FAT16 追加了只读的 `ata_read_sector_slave()`（选从设备 `0xF0`）。
- 错误码：`ATA_OK 0` / `ATA_ENODEV -1`（无盘）/ `ATA_EIO -2`（读失败）/
  `ATA_EROFS -3`（写失败或介质只读）。全部以返回值上报，不 panic。
- 时序：状态轮询 BSY/DRDY/DRQ，400ns 延迟用连续读四次 `0x3F6` 实现。
- 布局：账户表固定放在 `LBA 200` 起 8 个扇区（4KB），序列化格式为小端
  `magic "ZHUS"` + `version 1` + `N` + 保留 4 字节，随后 N 条 `name[32] + uid + gid +
  home[64] + shell[32] + pass_hash(64bit) + is_admin + 保留 3 字节`（每条 148 字节）。
- 流程：`kernel_main` 在 `login_screen()` 之前调 `ata_init()` + `users_load()`，
  并打一行蓝字 `[ATA] user table loaded from disk` 或 `[ATA] no disk, using defaults`；
  `users_load()` 校验 magic/version，失败则静默保留内置账户，无盘时返回 0 走默认。
- 前置条件：必须挂一块可写磁盘，例如
  `qemu-system-x86_64 -cdrom zh_OS-1.0.iso -drive file=disk.img,format=raw,if=ide -m 128`。

### 用户态 M1 / 系统调用 M2 / 物理内存 M3（已实现）

- M1 ring3（`kernel/tss.c`、`kernel/ring3.asm`、`kernel/usermode.c`）：
  GDT 重建为 7 项（`0x08/0x10` 内核、`0x18/0x20` 用户 DPL3、`0x28` TSS 占两个槽），
  `ltr` 装载任务寄存器，`TSS.RSP0` 指向 `tss.c` 里专用的 16KB 内核栈
  （不 `ltr` 或 RSP0 填错 → 从 ring3 进中断时三重故障）。
  用户窗口 M3 起改为运行时向页帧分配器申请 512 个连续、2MB 对齐的物理帧
  （原先是 `.bss` 里的 2MB 静态数组，现已去掉，内核映像因此少占 2MB）。
  页表仍是 2MB 大页，但四级都要 U=1（PML4 / PDPT / PD 大页项），
  只改最后一级是最常见的失败方式；改完必须重载 CR3 刷 TLB。
- M2 int 0x80（`kernel/syscall.c`）：
  IDT 0x80 门属性 `0xEE`（P=1 DPL=3 中断门，DPL 不是 3 的话 ring3 触发即 #GP）。
  ABI 贴近 Linux i386 老习惯：`rax` 调用号、`rdi/rsi/rdx` 参数、返回值写回 `rax`。
  已实现 `sys_write(1)` / `sys_ticks(2)` / `sys_exit(3)` / `sys_cpl(4)`；
  `sys_write` 会校验缓冲区是否落在用户窗口内（越界返回 -1）。
  `sys_exit` 走 `usermode_resume`（`ring3.asm`）：把 `rsp` 拨回进 ring3 前保存的
  内核栈指针、恢复 callee-saved 寄存器、`ret` 回调用点 ， 所以 Shell 能原封不动地继续。
- M3 物理内存（`mm/phys.c`、`shell/cmd_memmap.c`）：
  解析 Multiboot2 内存图（tag 6；缺失时退回 tag 4 的 mem_lower/mem_upper）。
  位图 1 bit = 1 帧 = 4KB，容量上限 4GB（位图 128KB 在 `.bss`）。初始化顺序：
  先整张标占用，再把 `available` 区域放出来，最后收回低 1MB / 内核映像
  （`_kernel_start`~`_kernel_end`）/ 位图自身 / multiboot2 信息结构。
  帧上限只按最高的 available 段算，PC 的 E820 常在 4GB 附近报一大段
  `reserved` 空洞，按整张图的最高地址算会得出 "total 4096MB / used 上百万帧" 的假数据。
  接口：`phys_alloc_frames(count, align)` / `phys_alloc_frame()` /
  `phys_free_frames()`，分配出来的帧已清零；释放会拒绝不对齐、越界、重复释放，
  以及试图归还内核映像或低 1MB 的行为。
- 验收脚本：`bash build/qemu_verify_ring3.sh`（#PF 里 cs=0x001b）、
  `bash build/qemu_verify_syscall.sh`（末行 M2 PASS）、
  `bash build/qemu_verify_memmap.sh`（内存图 + 页帧 + 自测 + syscall 回归）。

### 进程与调度 M4（已实现）

- 为什么不需要 switch_to 那套寄存器保存：从 ring3 陷入内核时，CPU 已按
  `TSS.RSP0` 换到该任务自己的内核栈，`isr_common` 又把 15 个通用寄存器 +
  5 个 CPU 帧字段压成 `struct regs`。也就是说任务的全部现场此刻就躺在它自己的栈上，
  「保存」只是记下这一帧的地址（`cur->frame = r`），「恢复」就是 rsp 指回那帧、
  弹寄存器、跳过 vector/error、`iretq`（`kernel/task_switch.asm` 的 `zh_resume_frame`）。
  Linux 的 `switch_to` 切 callee-saved 是因为它在普通函数调用里切换；这里不是。
- TCB（`kernel/task.c`）：`pid / state / kstack_base+top / frame / user_base /
  user_sp / entry / ticks / switches / exit_code / fault_vector / fault_addr`。
  槽位上限 `TASK_MAX=4`；每任务一个 8KB 内核栈（页帧分配器给，16 字节对齐）
  与一个 2MB 用户窗口（一次要 8MB、按 2MB 对齐：正好凑成 4 个连续大页）。
- 引导帧：任务第一次运行时没有"被中断的现场"，所以由 `make_boot_frame()`
  照 `struct regs` 的布局在栈顶造一份：15 个寄存器全 0、`rip=entry`、
  `cs=0x1b`、`rflags=0x202`（IF=1，否则永远不会被抢占）、`rsp=用户栈顶`、`ss=0x23`。
- 抢占点：`sched_tick(r)` 挂在 `isr.c` 的 IRQ0 分支里（`pit_irq_handler()` 之后，
  EOI 已发）。时间片 `TASK_QUANTUM_TICKS=2`，100Hz 下 20ms；用完就
  `cur→READY`、记帧、挑下一个 READY、重写 `TSS.RSP0`、`zh_resume_frame()`。
- 三个必须记住的坑（都写进了 `task.c` 顶部注释）：
  ① 换人前不写 `TSS.RSP0` → 两个任务把中断帧叠在同一块栈上，几十个 tick 后三重故障；
  ② 帧地址必须是"最后一次被换出时的那个 `r`"，不能自己用 `栈顶-sizeof` 算
     （任务可能在 ring0 里被抢占，比如正卡在 `sys_sleep` 的 `hlt` 循环里）；
  ③ `zh_sched_enter` 之前必须 `cli`，否则时钟中断会把正要用的那块栈顶的引导帧踩坏
     （`iretq` 会按帧里的 RFLAGS 把 IF 还回去；回到 Shell 后要显式 `sti`）。
- 异常隔离：`isr.c` 的 `handle_exception()` 开头新增一个判据 ，
  `cs & 3 == 3` 且调度器在跑，就 `task_fault()` 杀掉该任务并换人，不再 panic 整机。
  内核自己的异常（`cs=0x08`）仍然走原来的 panic dump。
- 两个新系统调用（M4 顺手补的最低需求）：
  `ZH_SYS_PUTC(5)` 打一个字符（不打 `sys_write` 那行日志，否则屏幕上每秒几十行）；
  `ZH_SYS_SLEEP(6)` = `sti; hlt` 循环等若干个 tick，把 CPU 真正让出去。
- 验收：`bash build/qemu_verify_task.sh` ， 屏 2 抓运行中（应看到
  `BABABABABABAB` 交错），屏 3 为 `M4 PASS: two tasks ran interleaved`（26 次切换、
  两任务各 exit 0），屏 4 为 `taskrun fault`（B 被 `vector=14 (#PF)`、`cr2=0xb8f34`
  单独杀掉、A 继续打完全部字母），屏 5 复看 `tasks` 表。
  截图转 PNG 用 `python3 build/ppm2png.py build/task_verify/*.ppm`（只用标准库，
  因为 WSL 里没装 PIL）。

### 进程地址空间 M5（已实现）

- M4 的“隔离”是假的：所有任务共用内核那一张页表，用户窗口只是不同的 2MB 大页，
  两块大页对 ring3 都是 U=1 ， A 拿到 B 的窗口地址就能读写。真正的隔离必须
  「每个进程一张页表 + 换进程时换 CR3」，这就是 Linux 里 mm_struct / pgd 的核心。
- 地址空间布局（`kernel/vmm.c`）：内核恒等映射 0~1GB（2MB 大页，U=0，所有进程
  共享同一份 PD）；用户私有窗口放在 1GB 处 `0x40000000`，2MB 大小（512 个 4KB 页）。
  选 1GB 是因为内核正好占了 0~1GB，后面的 PDPT 槽位本来是空的；又因为 0x40000000
  的 PML4 索引仍是 0，所以每个进程的 PML4 只有 [0] 这一项有用：它指向自己的 PDPT，
  PDPT[0] 抄内核的 PD（共享内核映射）、PDPT[1] 指向自己的 PD。
- 每进程 6 帧：PML4 / PDPT / PD / PT 各一帧 + 代码页 + 栈页。只有代码页和栈页被
  `vmm_map_4k()` 映射（U=1、可写），其余 510 页保持不存在 ， 这就是 4KB 粒度的意义：
  M4 时 2MB 大页的 U/S 位一置就是整 2MB 全开，做不到“这一页给你、那一页不给”。
- 切换：`sched_tick` / `schedule_away` / `task_run_all` 在 `zh_resume_frame` 之前
  `mov cr3`（顺带刷掉非全局 TLB 项）。换完还能继续执行，是因为每个进程的地址空间
  都把内核那 1GB 恒等映射（含内核代码、任务的 8KB 内核栈、页帧位图）原样挂了进去；
  所有任务结束后切回 `vmm_kernel_cr3()`。
- 必须记住的坑（M5 第一版就死在这儿）：新 PDPT[0] 要指向内核的 PD，不是内核
  的 PDPT。多抄一层 → 恒等映射整段错位 → `mov cr3` 的下一条指令就 #PF，而且 CR2
  恰好等于 CR3 的值（取指时走的就是那张坏表）。诊断办法：`build/qemu_trace.sh` 用
  `-d int,cpu_reset` 记录全部异常与复位，`build/sym.sh 0x1057e7` 把 RIP 翻成函数名
  加反汇编 ， 这两条比猜快得多。
- `sys_write` 的指针校验也跟着改（`syscall.c` 的 `user_ptr_ok`）：M5 之后用户传
  进来的是虚拟地址，窗口基点改为从当前 TCB 取（`task_user_window_current()`），
  内核此刻正跑在该进程的 CR3 上，所以直接解引用就完成了地址翻译。
- 验收：`bash build/qemu_verify_task.sh`（6 屏）。屏 3 有 `M5 PASS: same VA
  0x40000000 -> different frames, each process has its own CR3`；屏 4 的 `taskrun fault`
  里 B 的 `cr2=0x400ff000`（一个用户虚拟地址）、`error code 6`（页不存在 + 写
  + 用户，对比 M4 的 7 = 页存在但权限不够）；屏 6 的 `vmspace` 直接把两张页表打印
  出来：`VA 0x40000000 -> PA 0x357000`（A）与 `-> PA 0x35f000`（B）。
- 调试入口：`taskrun dry` 只建进程、打印页表、不进 ring3；`vmspace` 随时可看。

### ELF 装载器 M6（已实现）

- M5 之前的"用户程序"是假的：`task.c` 里用 emitter 一条条写 `mov eax,1` / `int 0x80`，
  程序是内核自己拼的字节，没有文件格式、没有装载过程。M6 让程序变成外部产物：
  用 gcc 编译、ld 链接成标准 ELF64，内核只负责把它搬进进程。这一步的差别不在于指令，
  而在于"内核认识文件格式"，Linux 的 `load_elf_binary()` 干的就是这件事。
- 两段式构建（`build.sh` 的 `build_user_programs()`）：

  1. `gcc -m64 -ffreestanding -fno-pie -no-pie -nostdlib -O2 -c user/hello.c`，
     再用 `user/user.ld` 链接到 0x40000000（M5 的进程私有窗口起点），
     于是程序里所有绝对地址（比如 `.rodata` 里那个字符串的指针）在装进进程后依然有效；
  2. `ld -r -b binary hello.elf -o hello_blob.o` 把整个 ELF 文件当成"只含数据的 .o"
     嵌进内核镜像，生成 `_binary_hello_elf_start/_end/_size` 三个符号。
     这就是 Linux 的 initrd 思路：内核里带着文件内容，但还没有文件系统。

- 支持的 ELF 子集：`ET_EXEC` + `EM_X86_64` + `PT_LOAD`，无重定位、无动态链接、
  无 `PT_INTERP`。`e_phentsize` 必须是 56、`e_phnum` 上限 16、入口必须落在用户窗口内，
  任何一条不满足都在装载前失败并打出一行原因，不会带着坏表进 ring3。
- 装载算法（`kernel/elf.c` 的 `elf_load_into()`）：对每个 `PT_LOAD`，把
  `[p_vaddr, p_vaddr+p_memsz)` 按 4KB 取整成页，逐页 `vmm_probe()` 查已有映射；
  没有就 `phys_alloc_frame()` 要一帧 + `vmm_map_4k()` 映射（按段按页分配，
  而不是 M5 那种"整个窗口先铺满"）；然后把文件里的 `p_filesz` 字节按页切段拷进去，
  `p_memsz > p_filesz` 的尾巴（`.bss`）清零。最后用 `e_entry` 当 `rip`。
- 一个必须注意的细节：同一页可能被相邻两个段共享，所以"清零"只能在本次装载里
  第一次碰到该页时做（代码里用 512 字节的 `touched[]` 记）；否则会把前一段刚拷进去的
  内容抹掉。反过来，重复 `elf` 时页面是被复用的，必须先清零才不会残留上一次的字节。
- `elf` 命令的四步（`shell/cmd_elf.c`）：`elf parse` 只解析（打印 magic/class/type/
  machine/entry/程序头，VGA 只有 25 行，所以单独一条）；`elf` 则解析 → 建进程并装载
  → `task_run_all()` 进 ring3 → 回到内核读 TCB，校验 `state=DEAD`、`exit code=42`、
  `fault vector=0`。用户程序本身用 `int 0x80` 打一行 `hello from a real ELF64 binary (M6)`
  再 `sys_exit(42)`，所以"真的跑起来了"这件事是被退出码证明的。
- 验收：`bash build/qemu_verify_elf.sh`（3 屏）。屏 2 是纯解析（`phdr 0: type=1 PT_LOAD
  flags=5 (R-X)  vaddr=0x40000000 filesz=0x65 memsz=0x65`）；屏 3 一屏看全流程：
  `pages mapped: 1`、`pid 0  cr3=0x355000`、`sys_write: 36 bytes delivered for ring 3`、
  `state=DEAD exit code=42`、`M6 PASS`。
- N4.2a 追加 Linux 初始栈：`user/user.ld` 用 `PHDRS { all PT_LOAD FILEHDR PHDRS; }`
  把 ELF 头和程序头装进第一个 `PT_LOAD`，`elf_load_into()` 用包含 `e_phoff` 的段算出
  真实 `AT_PHDR`；`task_create_elf()` 调 `build_linux_stack()` 在栈页顶端铺
  `argc/argv/envp/auxv`，`rsp=0x401ffe00`。`elf aux` 跑 `user/auxdemo.c`，验证
  `argc=1`、`AT_PAGESZ=4096`、`AT_PHENT=56`、`AT_PHDR` 指向的 `p_type` 是 `PT_LOAD`；
  QEMU 与 VirtualBox 都出现 `N4.2a PASS`，截图在 `build/m25_verify/n4_*_aux.png`。
  N4.2a 时 `PT_INTERP` 仍拒绝，`AT_BASE` 暂为 0。
- N4.2b1 接上 `PT_INTERP` 交棒：`elf_image_t` 记录 `load_base/main_entry/interp_base/interp_entry`；
  `task_create_elf_dyn()` 先装 main，再把 interp 装进同一地址空间，boot 到 interp；
  `build_linux_stack()` 的 `AT_ENTRY` 指 main、`AT_BASE` 指 interp。`user/dyn.ld` 生成
  带 `PT_INTERP /lib/interp.elf` 的 `dyndemo.elf`，`user/interp.ld` 把测试 interp 固定装在
  `0x40080000`；`elf dyn` 的 QEMU/VirtualBox 都出现 `N4.2b PASS`。这只是交棒测试，
  interp 不解析 `DT_NEEDED`/GOT/PLT，真 `ld.so` 属于 N4.2b2。
- N4.2b2a 跑通真实静态 glibc：`user/glibcdemo.c` 用 `gcc -static` 生成 816888 字节的
  `build/glibcdemo.elf`，`elf glibc` 装载 4 个 `PT_LOAD`、`pages=178`。`build_linux_stack()`
  补 `AT_RANDOM` 与 16 字节随机区，`syscall64.c` 补 `exit_group`、`set_tid_address`、
  `set_robust_list`、`rseq`、`clock_gettime`，并让 `readlinkat`、`prlimit64`、`getrandom` 明确返回
  `-ENOSYS`。QEMU 与 VirtualBox 都出现 `N4.2b2a PASS: static glibc reached main() and
  returned 0`，截图在 `build/m25_verify/n4_*_glibc.png`。这还是静态链接，不是真 ld.so。
- N4.2b2b2 跑通真 `ld.so` + 真 `libc.so.6`：用户窗口扩到 8MB + 8MB 堆，`linux_mmap`
  支持 `MAP_FIXED`，补 `pread64`/`writev`/`DT_RELR`，真 ld.so 作为 interpreter 时内核
  不再重复做 RELATIVE；文件 mmap 后按 `PT_LOAD` 的 `p_filesz`/`p_memsz` 差清零 BSS，
  避免整文件映射把文件尾部的调试字符串带进 libc 的 stdout 锁。`elf so` 装载
  `build/dynglibc.elf`，ld.so 自己找到并加载 `/lib/libc.so.6`，依次调用 libc/ld.so 的
  fini 后 exit 0。QEMU 与 VirtualBox 都出现
  `N4.2b2b2 PASS: real ld.so loaded and the dynamic program exited 0`，截图在
  `build/m25_verify/n4_probe.png` 与 `build/m25_verify/n4_vbox_so.png`。
- N5.1 跑通动态 glibc 的 `pthread_create/pthread_join`：`user/pthreaddemo.c` 用
  256KB 线程栈创建一个 worker，`pthread_join` 校验返回值 42 和共享变量 41。内核侧补
  `FUTEX_WAIT_BITSET`/`FUTEX_WAKE_BITSET`、`clone3=ENOSYS` 回退、`sched_yield`、
  `madvise`，并把 `task_create_elf_dyn()` 的 64KB 栈白名单扩到 `pt*`。另外修了 ramfs：
  `/lib` 对普通用户可读（等价 0755），否则以 `zh` 登录时 ld.so 打开 `/lib/libc.so.6`
  会得到 `Operation not permitted`。QEMU 与 VirtualBox 都出现 `N5.1 PASS`，截图在
  `build/m25_verify/n5_qemu_pthread.png` 与 `build/m25_verify/n5_vbox_pthread.png`。
  全量回归还修了 `user_word_ok()` 不接受旧 identity 2MB 窗口的问题，N2.3 `arch_prctl`
  TLS 测试在 QEMU/VBox 都恢复 PASS。
- N5.2a 把固定窗口从 8MB + 8MB 扩到 64MB + 64MB（总 128MB），每段 32 张连续 PTE 页；
  `vmm_space_t` 的按需页标记改成 `kmalloc` 指针，避免 32KB 结构体压在 8KB 内核栈上。
  `elf.c` 的 `touched[]` 改为 1 bit/页 位图，新增 `kernel/string.c` 提供内核
  `memcpy/memset`。新增 `user/pthreadbig.c`，不设 stacksize，走 glibc 默认 8MB 线程栈；
  QEMU/VBox 都出现 `N5.2 PASS: default 8MB pthread stack reached clean exit 0`。
  这只是固定窗口，不是动态 VMA。
- N5.2b/N5.2c 把固定窗口升级成 1GB 用户 arena：`VMM_USER_BASE=0x40000000`，
  低 64MB 仍放 ELF/主线程栈，`0x44000000` 起 960MB 给 mmap/brk；`pt_pages[]` 只存
  512 个 2MB 槽的页号，PTE 页首次碰才分配；`desire` 改成 2bit/页 位图（64KB）。
  这样每个新地址空间不再预占 256KB 连续 PTE + 32KB 数组。`elf`、`elf so`、
  `elf fork`、`elf exec`、`elf pthreadbig` 在 QEMU/VBox 双环境全部 PASS；
  备份 `build/zh_OS-1.0-n5.2c-arena1g.iso`（MD5 `E8CC791186BE13885A66CD38B9E8E0E5`）。
  仍不是真正的动态 VMA；单次 mmap 上限 960MB。
- N5.2d 在 16TB 处另开 2TB 高区（PML4[32..35]）：每个地址空间预占 4 张 PDPT，
  PD/PTE 页按 1GB/2MB 段惰性分配；`high_top` + `vmm_vma` 链表记录 `PROT_NONE`
  保留区和可读写段，不再为高区维护整段位图。`elf mmapbig` 申请 1GB/2GB
  `PROT_NONE`、只碰首尾页后 `mprotect`/`munmap`，QEMU/VBox 双环境 PASS。
  备份 `build/zh_OS-1.0-n5.2d-high2t.iso`（MD5 `099E5E10F7B788EBEB4EB3732531E1E4`，21,979,136 字节）。
- N5.3 补上 Linux `execve`(59)：`linux_execve()` 从用户态逐段复制 path/argv/envp，
  用 `ramfs_read_file` 取主 ELF，`task_exec_current_linux()` 新建地址空间、16 页新栈、
  装主 ELF 与 `PT_INTERP`（`/lib64/ld-linux-x86-64.so.2`），再按 Linux 规范铺栈并跳到
  `ld.so` 入口。验收 `elf execdyn`：动态 glibc 程序 `fork` → 子进程 `execve` 自己并带
  `argv[1]="child"` → 子进程在 glibc `main()` 里 `exit(7)` → 父进程 `wait4` 收到 7、
  父进程自身干净退出 0。QEMU/VBox 双环境 PASS（`N5.3 PASS: Linux execve dynamic ELF + wait4 OK`）。
- N5.3 两个必须记住的坑：
  1. **栈布局方向**：字符串池必须放在 `rsp` 之上（页尾方向），`rsp` 尽量贴近页首。
     早期把字符串放页首 `0x40`、`rsp` 在 `0xCC0`，等于把 `argv[1]` 放在栈顶下方 3KB，
     `ld.so` 启动压栈直接把它踩成 0，表现为 `argv[1]` 永远空、程序反复 exec 自己。
  2. **COW 后必须重载 CR3**：`vmm_space_clone()` 把父进程 PTE 改成只读+COW，但 TLB 里
     还留着可写项的陈旧映射；不重载 CR3，父进程继续写栈不触发 COW，父子共享同一帧，
     子进程一写栈就踩坏父进程的栈 canary，父进程返回时报 `*** stack smashing detected ***`。
     `task_fork_current()` 末尾补 `vmm_load_cr3(parent->cr3)` 后消失（QEMU 上原本必现，
     VBox 上是概率性触发）。

  ISO 备份 `build/zh_OS-1.0-n5.3-execdyn.iso`，MD5 `CE5EF2BB7481CC43DDFE7C934B8C870B`，22,005,760 字节。
  同轮全量回归（QEMU + VBox）：N1.1/N1.2/N1.3/N2.1/N2.2/N2.3/N3 mmap/file/memfd、N4.1/N4.2a/
  N4.2b1/N4.2b2a/N4.2b2b2、N5.1/N5.2 pthreadbig、`elf fork`/`elf exec`/`elf mmapbig` 全 PASS。
- N5.4a 把 ring3 的 BSD socket 面接上真实 TCP：`socket(41)/connect(42)/sendto(44)/
  recvfrom(45)/shutdown(48)/getsockname(51)/setsockopt(54)/getsockopt(55)`，
  `read/write/close` 按 fd 类型分派到 socket 而不是 ramfs。fd 表新增 `kind`
  （`ZH_FD_FILE/DIR/SOCKET`），socket 槽存 `&g_socks[i]`。底层复用
  `drivers/http.c` 的同步 TCP（`net_tcp_open` + `http_net_send/recv`）。
  验收 `elf nettest`：动态 glibc 程序用 `socket()/connect()/send()/recv()/close()`
  连 `10.0.2.2:8080`（QEMU slirp / VBox NAT 的宿主别名），取回 HTTP 200。
  QEMU/VBox 双环境 PASS（`N5.4a PASS: ring3 socket + TCP send/recv over e1000`）。
- N5.4a 三个必须记住的坑：
  1. **QEMU 必须把测试服务起在 WSL 里**：QEMU 跑在 WSL 里，slirp 把 10.0.2.2 转发到
     *WSL 自己*的 127.0.0.1。服务起在 Windows 侧时 slirp 直接回 RST，表现是
     `connect -> -1 (ECONNREFUSED)`，而 VBox NAT 走 Windows 进程、同一个端口能通。
     用 `-object filter-dump,id=f0,netdev=n0,file=/tmp/x.pcap` 抓到 SYN + RST 后
     确认了这一点。
  2. **`sys_write` 的 256 字节上限会吃掉 printf**：glibc stdio 全缓冲，一次 flush 4KB；
     旧代码 `len > USER_MSG_MAX` 直接拒绝，nettest 的整段输出都丢了。改成按 256 字节切片。
  3. **动态程序要 64KB 启动栈**：`task_create_elf_dyn` 原先按程序名前缀给栈，
     `nettest` 不在名单里只拿到 1 页，`printf` 一压栈就 #PF 在 `0x43ffefd0`。
- N5.4a 当前限制：单链路（同时只能有一个已连接 socket）、只有客户端 TCP、
  没有 bind/listen/accept、没有 UDP、没有 `epoll`、`sendmsg/recvmsg` 返回 ENOSYS。
- N5.4b 补上 UDP + DNS，让 glibc 的 `getaddrinfo` 真的能解析域名：新增 `drivers/udp.c`
  （自己 ARP 取下一跳、DF 置位、UDP 校验和），`kernel/socket.c` 重写成 STREAM/DGRAM 双类型
  （`type`/`local_port`/`rx_sport`/1KB 收包缓存，DGRAM 端口 `40000+槽号`），
  `syscall64` 补 `bind/sendto/recvfrom/poll/select/uname/getuid/getgid`，
  `fs/initrd.c` 生成 `/etc/resolv.conf`、`/etc/hosts`、`/etc/nsswitch.conf`。
  验收 `elf dnstest`：`getaddrinfo("example.com")` 两次拿到 `93.184.216.34`，
  QEMU/VBox 双环境 PASS（`N5.4b PASS: glibc getaddrinfo over ring3 UDP + DNS`）。
- N5.4b 四个必须记住的坑：
  1. **`SOCK_CLOEXEC` 毁掉 `socket()`**：glibc 传的是 `SOCK_DGRAM|0x80000`，
     只认 `type == 2` 会回 `EPROTONOSUPPORT`，一个 fd 都建不出来。改成取低 4 位。
  2. **`uname(63)` 必须实现**：glibc 2.34+ 的 `getaddrinfo` 先 `uname` 判平台，
     缺它直接 `EAI_NONAME`，与网络无关。
  3. **`SYSCALL` 的 `FMASK = 0x44700` 清 IF**：进内核默认关中断，`pit_get_ticks()` 不前进，
     `poll` 的忙等变死循环（打一行 `iter=1 ticks=2062 deadline=2563` 后永远停住）。
     在 `CONNECT/SENDTO/RECVFROM/POLL/SELECT` 与 socket 的 `READ/WRITE` 前后 `sti/cli` 解决。
  4. **DNS 服务放哪**：QEMU 的 10.0.2.2 是 WSL 的 127.0.0.1，服务得用 root 起在 WSL 内；
     VBox 的 10.0.2.2 是 Windows 宿主 127.0.0.1，而宿主 `0.0.0.0:53` 被 `SharedAccess`(ICS)
     占着不回包 —— 改绑 `127.0.0.1:53` 后立刻通。VBox 测试脚本还要存成纯 ASCII，
     否则 PS 5.1 按 ANSI 读 UTF-8，中文注释会把后面的 `$py = ...` 解析坏掉。
- N5.4b 当前限制：DGRAM 只缓存一个报文（无队列）、`poll/select` 是自旋忙等不睡眠、
  无 `epoll`、无 IPv6、无 TCP 服务端。
- N5.4c 补 epoll + eventfd，给 Chromium 的 message loop 打地基：
  `epoll_create1(291)/epoll_ctl(233)/epoll_wait(232)/epoll_pwait(281)`、
  `eventfd2(290)`（读清计数、写累加）；epoll/eventfd 的 fd 用高位编号
  （`0x5e000000`/`0x5f000000`）与真实 fd 分开；把 fd 就绪判定抽成 `lx_fd_revents()`，
  `poll`/`select`/`epoll_wait` 共用；等待从纯自旋改成 `sti; hlt`（`lx_idle_tick()`）。
  验收 `elf eventtest`：eventfd 写 1 → epoll_wait 拿到 `data=0x1234` → read 清零 →
  300ms 无事件返回 0 → UDP socket 挂进同一个 epoll 等 DNS 回包可读。
  QEMU/VBox 双环境 PASS（`N5.4c PASS: epoll + eventfd for Chromium message loop`）。
- N5.4c 四个必须记住的坑：
  1. **`struct epoll_event` 是 packed 12 字节**（4B events + 8B data），按 16 字节写会把
     下一个元素冲掉，返回值对、`data` 全错。
  2. **`hlt` 必须跟 `sti` 一起**：`SYSCALL` 的 `FMASK` 清了 IF，单独 `hlt` 等不到中断，
     直接把机器挂死。`asm("sti; hlt")` 才是"能被 IRQ0 叫醒地睡一觉"。
  3. **epoll/eventfd 的 fd 不能借 fd 表**：会跟 ramfs 的 `open` 抢槽、`close` 语义也串；
     用高位基址 + 静态表。
  4. **毫秒超时要向上取整到 tick**：pit 100Hz，`1ms` 若 `ticks+0` 就永不超时，
     统一 `(ms+9)/10 + 1`。
- N5.4c 当前限制：只有水平触发（无 `EPOLLET/ONESHOT/EXCLUSIVE`）、`eventfd` 无
  `EFD_SEMAPHORE/NONBLOCK`、单核无真调度（`hlt` 最多让别的线程晚 10ms）、
  无 `timerfd/signalfd/inotify`。**TLS 不再自研**：Chromium 自带 BoringSSL，
  zh_OS 只需把 socket 面做对。
- N5.4d 补 timerfd + 真信号投递，Chromium 的定时器与崩溃处理有底座：
  `timerfd_create(283)/settime(286)/gettime(287)`（fd 基址 `0x5d000000`，单次/周期、
  `expirations` 计数、接入 `lx_fd_revents()` 供 epoll 唤醒）；
  `rt_sigaction(13)` 存 `handler/flags/restorer`、`rt_sigprocmask(14)`、
  `kill(62)/tgkill(234)`、`sigaltstack(131)`、`rt_sigreturn(15)` 按 Linux
  `rt_sigframe`（ucontext + sigcontext 256 字节）恢复全部寄存器；
  `syscall64_entry.asm` 在 `iretq` 前调 `task_check_signals(r)`。
  验收 `elf timerfdtest` 与 `elf sigtest`（QEMU PASS）。
- N5.4d 五个必须记住的坑：
  1. **glibc 的 sigset 位图是 bit n-1**：`sigaddset(SIGUSR1=10)` 置 `1<<9`，
     内核按 `1<<sig` 存 mask 会导致屏蔽完全不生效。
  2. **pending 与 sig_mask 是两套位图**：pending 用 bit=信号号，mask 要跟 glibc 对齐。
  3. **sigframe 栈对齐 `(sp & ~0xF) - 440`**：440%16==8，这样 handler 入口 `rsp%16==8`；
     `(sp-440) & ~0xF` 会给 0，handler 里 `movaps` 直接 #GP。
  4. **`rt_sigreturn` 要同步 `syscall_user_rsp`**：`syscall64_entry` 会用这个全局强写
     iret 帧的 `rsp`（execve 换栈补丁），不同步就落回 sigframe、踩掉 main canary，
     报 `*** stack smashing detected ***`。
  5. **信号检查点必须在 syscall 返回路径**：glibc 的 `kill/tgkill` 走 `syscall` 指令，
     只挂 int 0x80 / IRQ 路径永远送不到 handler。
- N5.4d 当前限制：`sa_mask` 只存不生效；同步异常（`SIGSEGV`）还不是真信号，
  崩溃捕获留到 N6；timerfd 只有 10ms 精度（`TFD_NONBLOCK` 忽略）；sigframe 不存 `xmm/fpstate`。
- N5.5 补 Chromium 启动前置的小 syscall 面 + pipe2：
  `getrandom(318)`（RDTSC 熵 + xorshift64*）、`prctl(157)`、`sched_getaffinity(204)`、
  `sysinfo(99)`、`clock_getres(229)`、`nanosleep(35)/clock_nanosleep(230)`、
  `faccessat(269)/faccessat2(439)`、`dup3(292)`、`ppoll(271)`；
  `pipe2(293)`：4 个管道槽 × 4KB 环形缓冲，读写端引用计数，`lx_fd_revents()` 里给
  `POLLIN/POLLOUT`，epoll 能等 pipe。fd 从 3 起分配（0/1/2 是控制台隐式 fd）。
  验收 `elf minitest`（云主机 QEMU PASS，含 `pipe2 -> rfd=3 wfd=4` 与 `epoll sees pipe readable`）。
- N5.5 三个必须记住的坑：
  1. **`RDRAND` 会把内核打死**：默认 `qemu64` CPU 没这个特性，`rdrand` 直接
     `KERNEL PANIC: Invalid Opcode`（vector 6）。用 `RDTSC` + xorshift64*。
  2. **`faccessat2(439)` 要一起接**：glibc 2.35 先试 439，只做 269 会先吃一次
     `unknown syscall: 439`。
  3. **`pipe2` 不能抢 0/1/2**：控制台 fd 是隐式的、不在 fd 表里，抢走后 `write(1)`
     会写进管道；从 3 起分配，重定向交给 `dup3`。
- N5.5 当前限制：管道固定 4 × 4KB、无 `O_NONBLOCK`/`splice`；`sysinfo.freeram` 是近似值；
  `ppoll` 的 `sigmask` 被忽略；`clock_nanosleep` 只支持相对时间。
- [N5.5 修] `prlimit64(302)` 之前被错并进 `getrandom` 的 case —— glibc 的 `getrlimit()`
  拿到的是"写了 3 个随机字节"的返回值，`RLIMIT_STACK` 变成 3 字节。现在按 Linux 语义
  填 `rlimit64`（STACK=8MB、NOFILE=64、其余 -1）。`readlinkat(267)` 也从 getrandom 里
  拆出来，单独返回 EINVAL。
- [N5.5 修] `mmap` 匿名判定放宽：`fd == -1` 一律当匿名。Linux 只认 `MAP_ANONYMOUS(0x20)`，
  但 glibc 的 pthread 栈会带 `MAP_STACK`/其它位，按纯位判断会把它当文件映射直接 EINVAL。
- `mmap` 日志扩到 40 条并覆盖匿名映射与 `mprotect`（`flags=0xDEAD` 标记），只在
  `elf pthread` 失败时 dump，给下一步定位用。
- **[N5.5 双环境验收完成] 本机（WSL2 Ubuntu，glibc 2.43）QEMU + VirtualBox 六项全 PASS**：
  `elf pthread`（N5.1）、`elf pthreadbig`（N5.2，8MB 栈）、`elf minitest`（N5.5）、
  `elf sigtest`（N5.4d）、`elf eventtest`（N5.4c，DNS 61 字节）、`elf timerfdtest`（N5.4d）。
  VirtualBox 截图 `build/m25_verify/n55_vbox_[0-5].png`，QEMU 截图
  `loc_[0-3].png` + `n5_5b_local_pthread.png`。
- **pthread 的结论**：不是内核 bug，是 **libc 版本差**。本机 glibc 2.43 下
  `pthread_create` 完全正常；云主机 Ubuntu 22.04 的 **glibc 2.35** 走另一条
  `allocate_stack` 计算，`mem + size - 0x9c0` 之后落在 mmap 边界外一页。同一个内核
  换 2.43 的 libc 就没事，所以**云主机构建的 ISO 跑 pthread 会崩、本机 ISO 不会**。
  交付以本机 ISO 为准。
- **[N5.5 云端已知问题，仅影响云构建 ISO] glibc 2.35 上 pthread 起不来**：`elf pthread` /
  `elf pthreadbig` 在 `pthread_create` 里 #PF（`rip=libc+0x95696`，`cr2` 落在 mmap
  边界外），进程被 kill。N5.4c 基线 ISO 同样崩，不是 N5.4d/N5.5 的回归。
  `elf mmapbig`、`elf so`、`elf minitest` 都正常；`elf ptest` 打印 `attr size=2MB`、
  8MB mmap 两端可写。
- N5.5 附带加固：`task_fault()` 打印 `[rbp]` / `ret` 之前先用 `vmm_probe()` 查页表，
  以前用户区里没映射的地址会让**内核自己**#PF 打成 `KERNEL PANIC`（pthread 崩溃就这么
  把机器打死过一次），现在只杀那一个任务、机器继续跑。

  ISO 备份 `build/zh_OS-1.0-n5.3-execdyn.iso`（MD5 `CE5EF2BB7481CC43DDFE7C934B8C870B`，22,005,760 字节）、
  `build/zh_OS-1.0-n5.4a-socket.iso`（MD5 `9BB5586E9DB17643FCF6AB08808C5D7F`，22,030,336 字节）、
  `build/zh_OS-1.0-n5.4b-dns.iso`（MD5 `AD6E31DFAF2E9C38916071F39860218B`，22,054,912 字节）、
  `build/zh_OS-1.0-n5.4c-epoll.iso`（MD5 `E87E4C4A4E15D05133049A1F6EBB9B63`，22,077,440 字节）。

### 进程的 fork / wait M7（已实现）

- M6 的进程还不会"生"进程：`task_create_elf` 是内核从命令里造出来的，
  用户态没有任何办法复制自己。M7 补上 Linux 进程模型里最关键的一块：
  `fork()`（复制当前进程）+ `wait()`（等子进程并收退出码）+ `getpid()`。
- fork 的核心只有两句话：把地址空间复制一份，把寄存器现场复制一份。

  1. 地址空间：`vmm_space_clone()`（`kernel/vmm.c`）新建 PML4/PDPT/PD/PT，遍历父进程 PT，
     把已映射页挂成 COW（父子指向同一帧、双方 PTE 只读，谁先写谁复制），fork 本身不再
     整页拷贝。早期版本是整页 `phys_alloc_frame()` + `memcpy`，M15 才换成 COW；
  2. 寄存器现场：把父进程此刻的中断帧（`struct regs *r`，就是 `int 0x80` 压的那 176 字节）
     原样拷到子进程自己的内核栈顶，只把 `rax` 改成 0。

  于是父子都从 `int 0x80` 的下一条指令继续执行，返回值不同：父 = 子进程 pid，子 = 0。
  Linux 的 `copy_thread()` 也是这么做的（复制 `pt_regs`、把 `ax` 置 0），
  这才是 fork 返回值语义的真正来源。
- wait 的阻塞：父进程调用 `wait()` 时若子进程还活着，就把自己的状态设成
  `TASK_WAIT`（新加的状态，`pick_next()` 会跳过它），`cur->frame = r`，然后
  `schedule_away()` 换人。子进程 `sys_exit` 时 `notify_parent()` 做两件事：
  一是把退出码写进父进程保存的那个中断帧的 rax，二是把父进程改回 `TASK_READY`。
  父进程被换回时 `iretq` 用的就是这一帧 ， 从用户态看，`wait()` 这个系统调用"返回"了
  子进程的退出码。这是本内核里第一次出现真正的阻塞（M4 的 `sleep` 只是 hlt 空等）。
- 僵尸与收尸：子进程先退出、父进程后 `wait()` 时，子进程停在 `TASK_DEAD` 并置
  `has_wait_code=1`；父进程 `wait()` 发现这个僵尸，直接取走退出码并把槽位释放回
  `TASK_FREE`。异常被杀的子进程也给父进程留 `-1`。
- 演示程序（`user/forkdemo.c`，也是 `elf fork` 跑的那个）：父进程 fork 两次，
  子 1 在死循环里把全局 `g_counter` 加到 5 再 `exit(11)`；子 2 立即 `exit(22)`。
  父进程用 `wait()` 收到 11 和 22，并且打印自己那份 `g_counter` 仍然是 0 ，
  一行输出同时证明了"进程复制成功"和"内存没有共享"。
- 一个可读的输出（`elf fork`，一屏能看全）：

  ```
  [kernel] fork: pid 0 -> pid 1  copied pages=2  child cr3=0x360000
  [kernel] wait: pid 0 blocks until pid 1 exits
    [child 1] g_counter=5 -> exiting with 11
    [parent] wait() -> 11   (child 1 collected)
    [parent] my g_counter is still 0 -> the child's write did NOT leak
  [kernel] fork: pid 0 -> pid 2  copied pages=2  child cr3=0x368000
  [kernel] wait: pid 0 collected exit code 22 from pid 2
    [parent] wait() -> 22   (child 2 collected)
  M7 PASS: fork duplicated a process ...
  ```

- 验收：`bash build/qemu_verify_fork.sh`（3 屏：提示符 / `elf fork` / `elf` 回归），
  同一张 ISO 上再跑 `bash build/iso_check.sh` 确认 M4/M5 没被破坏。
- 新增系统调用：`ZH_SYS_FORK 7`、`ZH_SYS_GETPID 8`、`ZH_SYS_WAIT 9`；
  用户程序因此第一次拥有"自己决定跑几个进程"的能力。

### exec 与「按路径装载」M8（已实现）

- M7 之后进程能生进程了，但还只能"生同一个程序"：`task_create_elf` 是内核从
  命令里造出来的，用户态没有任何办法把自己换成别的程序，程序也不是文件。
  M8 补上 `exec`：同一个 pid、同一个进程，映像原地换掉，而且 ELF 是按路径从
  ramfs 读出来的。
- 先让程序变成文件：`fs/initrd.c` 在启动时把内核里嵌入的三个 ELF 写进 ramfs：

  ```
  [initrd] /bin/hello.elf  4744 bytes (ELF64, ready for exec)
  [initrd] /bin/forkdemo.elf  6688 bytes (ELF64, ready for exec)
  [initrd] /bin/execdemo.elf  5496 bytes (ELF64, ready for exec)
  ```

  这就是 Linux 的 initrd 干的事。`/bin` 按 Linux 惯例做成了所有人可读
  （ramfs 没有 mode 位，所以按"根节点下的 bin 子树"来判断），普通用户 `zh` 也能执行。
- exec 的三个动作（`syscall.c` 的 `sys_exec` + `task.c` 的 `task_exec_current`）：

  1. 按路径打开：先把用户态给的路径字符串逐字节拷进内核（`user_ptr_ok` 一次校验一字节，
     因为字符串长度未知），再 `ramfs_read_file()` 把内容读进 64KB 的内核缓冲区；
  2. 建新地址空间并装载：`vmm_space_create()` + 一页新栈 + `elf_load_into()`。
     不做"在旧空间上覆盖"，Linux 也是换一套新的 `mm`，旧 `mm` 交给引用计数回收；
     本版没有回收，所以旧页表/页帧就泄漏了（写进已知限制）；
  3. 换映像：把 TCB 的 `space/cr3/entry/stack_pa/user_sp` 整体换成新的，然后
     `vmm_load_cr3(新 cr3)`，最后改中断帧：`rip = e_entry`、`rsp = 新栈顶`、
     `rax` 与其余通用寄存器清零。于是 `syscall_dispatch` 返回后那条 `iretq` 直接落在
     新程序的入口 ， 旧程序从这一刻起就"不存在"了。

  这就是 exec 最反直觉的地方：它没有返回值（成功时），因为"调用 exec 的那段代码"
  本身已经被新的地址空间换掉了。Linux 的 `start_thread()` 改 `pt_regs` 是同一招。
- 演示链（`user/execdemo.c` + `elf exec`）：

  ```
  [zh@zh_OS ~]$ ls /bin
  execdemo.elf 5496   forkdemo.elf 6688   hello.elf 4744
  [zh@zh_OS ~]$ elf exec
  M8 exec demo: load /bin/execdemo.elf from ramfs, it will exec /bin/hello.elf
    opened    : /bin/execdemo.elf  5496 bytes  (read by path, no fd table yet)
    created   : pid 0  entry 0x00000000400000c0  pages 1
  run: the process will print its pid, then replace itself via exec()
  exec demo: pid 0 is about to exec /bin/hello.elf
             (this process image is about to be replaced)
  [kernel] exec: pid 0 image replaced (fresh address space)
  [kernel] exec: entry=0x0000000040000000 cr3=0x0000000000382000
  hello from a real ELF64 binary (M6)
    after run        : pid 0  state=DEAD  exit code=42  execs=1  faults=0
  M8 PASS: exec() opened an ELF by path from ramfs, built a fresh
           space, replaced the running image in place (same pid), and the
           new program exited 42 -- the old program never came back.
  ```

  三件事同时被这一屏证明：①ELF 是按路径从文件读的（`opened: /bin/execdemo.elf`）；
  ②pid 没变（0 → 0），但程序变了（execdemo 的输出之后是 hello 的输出）；
  ③退出码 42 是 hello 给的（execdemo 失败时会退 9）， 说明真的换成了新映像在跑。
- 验收：`bash build/qemu_verify_exec.sh`（3 屏：`ls /bin` / `elf exec` / `elf fork` 回归），
  产物在 `build/exec_verify/`。同一张 ISO 上 `bash build/iso_check.sh` 仍应 M4/M5 PASS。
- 新增系统调用：`ZH_SYS_EXEC 10`，参数是路径指针，失败返回 -1。

### 文件描述符表 M9（已实现）

- M8 之后还有一个硬伤：`exec` 能按路径打开 ELF 了，但打开文件的人是内核
  （`sys_exec` 里自己调 `ramfs_read_file`）。用户态对文件一无所知，`sys_write` 也只能
  往屏幕上写。M9 把"打开文件"这件事交给进程自己：`open` / `read` / `close` 三个门，
  每进程一张 fd 表放在 TCB 里。
- fd 是什么：Linux 里 fd 就是一个整数下标，真正的对象藏在进程的 `files_struct`：

  ```
  fd --> struct file --> 偏移 f_pos + 打开方式
  ```

  这里把 `struct file` 简化成 `zfile_t { 用了没, 指向哪个 ramfs 节点, 读偏移 }`，
  `ZH_MAX_FDS=8` 项一张表。所以 `open()` 返回的是下标（`fd 0`），与 Linux 一致：
  用户拿不到内核指针，伪造或越界的 fd 一律 `-1`。
- 三个系统调用（`kernel/syscall.c` + `fs/file.c`）：

  | 调用 | 参数 | 返回 | 内核里做什么 |
  |---|---|---|---|
  | `ZH_SYS_OPEN 11` | `path` | `fd` 或 -1 | 逐字节拷路径 → `ramfs_open_check`（存在/是文件/可读）→ 分配表项 |
  | `ZH_SYS_READ 12` | `fd, buf, len` | 读到的字节数，0 = EOF，-1 = 坏 fd | 按 `off` 读进内核缓冲 → 逐字节过 `user_ptr_ok` 写进用户缓冲 → `off += n` |
  | `ZH_SYS_CLOSE 13` | `fd` | 0 或 -1 | 把表项标成空闲（此后同一个 fd 再 read 就是 -1） |

- 两个必须对上的语义细节：

  1. 读偏移在 fd 上，不在文件上（`struct file` 的 `f_pos`）。同一个 fd 连读两次，
     第二次读到的是魔数之后的字节 ， 演示里正是靠这个证明偏移真的前移了；
  2. fork 继承 fd 表（`file_table_clone()`）：子进程拿到与父进程相同的 fd 与偏移，
     这正是 Linux 里"fork 之后父子共享已打开文件"的最小版本。
- 演示程序 `user/fddemo.c`（`fd` 命令跑它，从 ramfs 装载）：

  ```
  fd demo: I am a ring3 program, I will open/read/close myself
    open("/bin/hello.elf") -> fd 0
    read(fd, 4) -> 4 bytes: 7f 45 4c 46
    ^ 7f 45 4c 46 = ELF magic, the fd really reached the file
    read(fd, 4) again -> 4 bytes: 02 01 01 00  (offset moved, not the magic again)
    close(fd) -> 0
    read(fd) after close -> -1 (fd is dead, as expected)
    open("/bin/nope.elf") -> -1 (no such file)
    open("/bin") -> -1 (it is a directory, not a file)
  fd demo: all five checks passed
    fd table of the process (ZH_MAX_FDS=8):
      open ok=1  open denied=2  read=2  close=1
    after run        : state=DEAD  exit code=0  faults=0
  M9 PASS
  ```

  这一屏里没有一个字节是内核替它读的：魔数是从 fd 读出来的，偏移是 fd 自己
  前移的，close 之后失效也是内核按 fd 表拒绝的。程序自检五项全过才 `exit(0)`，
  内核再按计数器（open ok=1 / denied=2 / read=2 / close=1）二次核对 ， 用户说"我读到了"
  和内核说"你确实读过"必须一致。
- 验收：`bash build/qemu_verify_fd.sh`（3 屏：`ls /bin` / `fd` / `elf exec` 回归），
  产物在 `build/fd_verify/`。
- 新增系统调用：`OPEN 11`、`READ 12`、`CLOSE 13`；命令表因此变成 37 条。

### 可写文件与 fork→exec→wait 闭环 M10（已实现）

- M9 之后文件只能读、进程还不会"执行一条外部命令"。M10 补两件事，正好是 Linux
  里"shell 能跑命令"所需的全部内核能力：文件可写，以及 fork + exec + wait 串成链。

一半：文件可写（`creat` / `write` / `unlink`）

- 新增系统调用 `CREAT 14`、`FWRITE 15`、`UNLINK 16`。`creat` 与 Linux 的
  `creat(path, 0666)` 对应：父目录可写才允许，目标不存在就建、存在就清空（O_TRUNC）。
- `write` 落进 ramfs 的方式是追加（`ramfs_node_append`）：重新 `kmalloc` 一块更大的、
  拷旧内容、接上新内容、`kfree` 旧的。所以文件内容真的变了，别的进程再 `open` 能读到 ，
  这是"页缓存增长"的最小版本，而不是往某个临时缓冲区里一塞。
- 演示 `wr`：ring3 程序 `creat("/home/zh/m10.txt")` → 向同一个 fd 追加两段 → `close`
  → 再只读 `open` 读回 68 字节并打印出来。紧接着在同一次开机里 `cat /home/zh/m10.txt`
  也能看到同样两行 ， 说明内容留在文件系统里，不是程序自己的内存。

另一半：fork → exec → wait（`spawn`）

- 这三步串起来就是一条外部命令的全部内核动作，Linux 的 shell 每跑一条命令都这么做：

  ```
  pid = fork();
  if (pid == 0) exec("/bin/xxx.elf");   // 子进程：换成新程序，自己的 mm 也换掉
  else          wait(&code);            // 父进程：进 TASK_WAIT，等子进程退出码
  ```

- 演示 `spawn` 的一屏（注意两处 cr3 不同：fork 出来的子进程有自己的地址空间，
  exec 又给它换了一套新的）：

  ```
  [zh@zh_OS ~]$ spawn
  spawn demo: pid 0 will fork, the child will exec, the parent will wait
  [kernel] fork: pid 0 -> pid 1  copied pages=2  child cr3=0x00000000003ad000
  [parent] fork returned child pid 1
  [kernel] wait: pid 0 blocks until pid 1 exits
  [child ] fork returned 0, I am pid 1, now replacing myself with hello.elf
  [kernel] exec: pid 1 image replaced (fresh address space)
  [kernel] exec: entry=0x0000000040000000 cr3=0x00000000003b3000
  hello from a real ELF64 binary (M6)
  [parent] wait() -> 42   (child 1 collected)
  spawn demo: fork -> exec -> wait closed the loop in one process tree
    after run        : state=DEAD  exit code=0  faults=0
    kernel counters  : forks +1  execs +1  waits +1
  M10 PASS (processes): ...
  ```

  父进程从头到尾只做三件事：fork 出子进程、阻塞等它、拿到 42。中间的 fork 返回值语义
  （父 >0 / 子 0）、exec 换映像、wait 被唤醒写回 rax，全部沿用 M7/M8 的机制 ，
  这一步没有发明新东西，只是把它们接起来，而接起来之后行为就与 Linux 一致了。
- 验收：`bash build/qemu_verify_m10.sh`（4 屏：`wr` / `cat` 读回 / `spawn` / `fd` 回归），
  产物在 `build/m10_verify/`。
- 新增系统调用：`CREAT 14`、`FWRITE 15`、`UNLINK 16`；命令表 37 → 39 条。

### exec 携带 argc/argv M11（已实现）

- 问题：M8 的 `exec(path)` 只能带一个路径。Linux 的 `execve(path, argv, envp)`
  却要把参数一起交给新程序 ， 没有 argv，"执行一条命令"就没有命令名、没有 `-l` 这种开关，
  shell 也永远没法降到 ring 3。

- 难点（也是这一步的核心）：参数字符串不能留在旧地址空间。
  `exec` 的第一件事就是换掉整个 mm，旧页表连同里面的字符串一起作废；所以字符串必须
  写进新地址空间。做法：
  1. 新地址空间建好、新栈页分好（`stack_pa`，页帧恒等映射），直接按物理地址往页里写；
  2. 字符串池从栈页偏移 0 起，每个参数最长 96 字节、最多 16 个；
  3. 指针数组接在字符串后面、16 字节对齐，末尾写一个 `NULL`（与 C 标准一致）；
  4. 写指针时用的是虚拟地址（`stack_va + offset`），内核用 PA 写、程序用 VA 读；
  5. 最后 `r->rdi = argc`、`r->rsi = &argv[0]`，`rip`/`rsp` 换到新映像。
  于是新程序的 `void _start(unsigned long argc, char argv)` 直接按 C ABI 就拿到了参数；
  老程序（`void _start(void)`）不理会 rdi/rsi 也照跑，`argv` 为 NULL 时 argc=0。

- 两个真踩进去的坑（都很 Linux）：

  | 现象 | 根因 | 修法 |
  |---|---|---|
  | 子进程 ring3 被杀，`vector=6`(#UD)，`execs +0` | 内核从没置 `CR4.OSFXSR/OSXMMEXCPT`，gcc 自动向量化出的 `movq (%rip),%xmm0` 在 ring3 直接 #UD | `paging.c` 的 `enable_pae()` 里加 `0x200|0x400`，并新增 `enable_fpu()` 清 `CR0.EM/TS` |
  | 同一个地址改成 `vector=13`(#GP)，停在 `movaps %xmm0,(%rsp)` | gcc 假定函数是被 `call` 进来的（入口 `rsp ≡ 8 (mod 16)`），而 `iretq` 给的是 16 对齐的栈 | 用户栈顶从 `SPAN-16` 改成 `SPAN-8`，让入口遵守 SysV 的对齐约定 |

  这两个坑都不是"程序写错了"，而是内核少做了硬件/ABI 义务：不开 SSE，今后任何被
  编译器向量化的用户程序都会莫名 #UD；不对齐栈，任何用到 `movaps` 的函数都会 #GP。

- 演示 `argv`：`user/argvdemo.c` 一个程序扮演两个角色（用 `argc` 区分，避免无限 fork）：
  `argc==0` 时（内核装载器起的）打印"我没有 argv"，然后 `fork`，子进程
  `exec("/bin/argvdemo.elf", {"argvdemo","alpha","beta"}, 3)`，父进程 `wait`；
  `argc>0` 时（被 exec 起的）打印 `argc` 与每个 `argv[i]` 后 `exit(0)`。

  ```
  [zh@zh_OS ~]$ argv
  argv demo: pid 0 starts with argc=0 (loaded by the kernel, no argv)
  [kernel] fork: pid 0 -> pid 1  copied pages=2  child cr3=0x00000000003bf000
  [kernel] exec: pid 1 image replaced (fresh address space)
  [kernel] exec: entry=0x00000000400000d0 cr3=0x00000000003c5000
  [child ] I was exec()d with argc=3  (pid 1)
            argv[0] = "argvdemo"
            argv[1] = "alpha"
            argv[2] = "beta"
  [parent] wait() -> 0
  M11 PASS: exec() carried argc=3 and argv[] into the new image.
  ```

  一屏里同时有三件事：两处 cr3 不同（fork 一次、exec 再一次换 mm）、argc 从 0 变 3、
  三个字符串跨过了 exec 边界。

- 接口：`sys_exec` 现在是 `(r, path_ptr, argv_ptr, argc)`，分发处传 `rdi/rsi/rdx`；
  内核先读用户态的 8 字节指针数组（每个都过 `user_ptr_ok`），再逐字节拷每个字符串到
  `g_exec_args[8][97]`。老程序传 0 天然等价于无参 exec。
  `task_exec_current()` 保留原签名（转调 `task_exec_current_argv()`），所以 M8 的调用点全不用改。
- 验收：`bash build/qemu_verify_argv.sh`（2 屏：`argv` + `spawn` 回归），产物在
  `build/argv_verify/`；全量回归 `bash build/regress_all.sh`（M2/M4/M5/M6/M7/M8/M9/M10/M11 一次跑完）。
- 命令表 39 → 40 条。


### 地址空间回收 M12（已实现）

- 问题：M11 之后 `exec` 每跑一次就换一整套 mm，旧的那套从来没还过。
  一次 exec 泄漏 4 张页表 + 1 栈页 + N 代码页 ≈ 6 帧；连着跑二三十次命令，
  8MB 的帧池就见底了（真实症状是"用久了以后 elf 说 no frames left"）。

- 做法：`vmm_space_destroy()`（Linux `mmput()` → `free_pgtables()` 的雏形）：
  1. 扫私有窗口那一个 PT 的 512 项，每项 PRESENT 就把背后那一帧还给分配器
     （代码页、栈页、fork 复制出的页都在里面）；
  2. 再把 PT / PD / PDPT / PML4 这四帧自己也还回去 ， 这四帧最容易漏；
  3. 内核共享的那个 PD 不能动（它属于所有进程），函数里显式挡住"销毁内核空间"。

- 顺序是硬性前提：必须先 `mov cr3` 换到新空间，再销毁旧的。
  反过来的话，刚 `phys_free_frame` 掉的页表下一秒就被 CPU 当成当前页表用，
  现象是下一行指令 #PF，而且 CR2 恰好等于你刚释放的地址。代码里这一步和
  `vmm_load_cr3(t->cr3)` 紧挨着，注释也写死了。

- 两个回收点：

  | 时机 | 谁在回收 | 为什么安全 |
  |---|---|---|
  | `exec` 换完 CR3 之后 | `reclaim_space(&old_space)` | CR3 已经站在新空间上，旧空间没人用 |
  | 命令之间 `task_reset()` | 遍历所有非 FREE 任务的 `space` | 此时 CR3 一定是内核自己的（`task_run_all` 返回时已换回） |

- 怎么看见它（`mm` 命令）：跑 `/bin/reexec.elf` ， 那个程序靠 argv 把"剩余深度"
  传下去，连续 exec 自己 7 次。每次 exec 都建一整套新 mm，如果回收缺失，
  7 次就得吃掉 40 多帧。

  ```
  [zh@zh_OS ~]$ mm
    frames    : total=32736  used=3015  free=29721
  [reexec] pid 0: depth 6  -> exec myself with 5
  ...（7 行，每次 exec 一行）
  [reexec] pid 0: depth 0 reached, no more exec. exiting 0
    after run : total=32736  used=3023  free=29713
    execs     : +6   reclaimed: +6 mm / +12 pages
    free      : before=29721  after=29713  delta=8
  M12 PASS: every exec() destroyed the mm it replaced.
  ```

  `delta=8` 就是"最后一个还活着的进程那一套 mm"，与 exec 次数无关：
  `+6 mm` 说明 6 次 exec 都把旧的还了。再跑一次 `mm`，delta 变成 6、
  终点仍是 29713 ， 账是稳的，不累积。

- 踩到的一个假警报（值得记下来）：第一次跑 `mm` 报 "leaked 2056 frames"。
  根因不是漏洞，而是测量点选错了：`task_init()` 第一次被调用时会一次性分配
  `TASK_MAX × 2MB = 8MB` 的用户窗口池（2048 帧），而第一次跑 `mm` 恰好替别的命令
  把它触发出来了，于是这 2056 帧混进了差值。修法是命令里先 `task_init()` 再开始量账 ，
  先量固定成本，再量要观察的行为，否则测出来的是"第一次启动的成本"而不是"泄漏"。
- 验收：`bash build/qemu_verify_m12.sh`（3 屏：`mm` / 再跑一次 `mm` / `elf exec` 回归），
  产物在 `build/m12_verify/`；全量回归 `bash build/regress_all.sh`（M2…M12 一次跑完）。
- 命令表 40 → 41 条。

### Shell 降到 ring 3 M13（已实现）

- 问题：M12 之前 shell 是内核里的一个循环 + 一张函数表 ， 它自己在 ring 0，
  命令是内核函数。所谓"用户敲一条命令"，其实没有任何进程被创建、没有任何特权切换。
  这是整条路线里最后一块"观感差距"：特权边界没有压在命令与内核之间。

- 先补三条系统调用（`kernel/syscall.h`，17/18/19）：

  | 号 | 名字 | 做什么 | 为什么非它不可 |
  |---|---|---|---|
  | `17` | `SYS_READKEY` | 从键盘环形缓冲取一个字符，空了返回 0 | 以前整行是内核 `read_line()` 读的，用户态碰不到键盘 |
  | `18` | `SYS_CHDIR` | 转发 `ramfs_chdir()` | `cd` 得是真的改目录，不能只改提示符 |
  | `19` | `SYS_GETCWD` | 把当前目录拷进用户缓冲 | 提示符里的路径得由 shell 自己要来 |

  `SYS_READKEY` 故意做成非阻塞：缓冲区空就返回 0，由用户态自己 `SYS_SLEEP(1)`
  再问一次。为什么不阻塞？因为内核里阻塞要挂起任务 + 等待队列 + 有人唤醒，
  那是信号量的活；这里先让 shell 自己轮询，语义照样正确，只是更笨。

- `/bin/zhsh3.elf`（`user/zhsh3.c`，9064 字节）：一个真的 ring 3 shell。
  它能碰的东西只有系统调用，一次外部命令就是三段：

  ```
  pid = fork();
  if (pid == 0) exec(path, argv);   // 子进程换成 /bin/<名字>.elf
  code = wait();                    // 父进程等它退出、拿退出码
  ```

  这几行和 Linux 的 `sh` 做的是同一件事 ， 因为没有别的办法：ring 3 里它既不能
  直接调用内核的 `cmd_ls()`，也碰不到 `ramfs` 结构体，只能 fork+exec。

- 内置 vs 外部（和 Linux 同样的分法）：`help` / `exit` / `echo` / `pwd` / `cd`
  由 zhsh3 自己实现（builtin，改了目录、改了它自己的状态）；其余全是外部程序，
  名字按 `PATH` 规则找 ， 本版的"PATH 搜索"就是一行代码：不带 `/` 的名字拼成
  `/bin/<名字>.elf`。所以敲 `hello` 会跑 `/bin/hello.elf`，敲 `pwd` 这种拼错的
  名字会看到 `cannot exec (no such program in /bin)` + 退出码 127 ， 和 shell 应有的行为一致。

- 一屏里能看到什么（`sh3` 命令，4 屏验屏）：

  ```
  [zh@zh_OS ~]$ sh3
  M13 ring-3 shell: /bin/zhsh3.elf will run in user mode (CPL=3)
  zhsh3: I am a real ring-3 program (pid 0), reading the keyboard one key at a time
  zhsh3: every external command is fork() -> exec() -> wait(), like Linux

  zh3:~$ help                      <- builtin，由 shell 进程自己打印
  ...
  zh3:~$ echo hello from ring3     <- builtin
  hello from ring3
  zh3:~$ cd /bin                   <- builtin（SYS_CHDIR）
  zh3:/bin$ pwd                    <- builtin（SYS_GETCWD），提示符也跟着变
  /bin
  zh3:/bin$ hello                  <- 外部程序：fork -> exec -> wait
  hello from a real ELF64 binary (M6)

  zh3:~$ exit
  zhsh3: exit (code 0)
  M13 PASS: the shell itself ran in ring 3 and its commands were real processes.
  ```

- 内核这一侧的活只剩一行：`task_create_elf("zhsh3", blob, len, &img)` + `task_run_all()`。
  之后屏幕上发生的一切（提示符、读键、回显、拆参数、fork/exec/wait）都是 ring 3 里那个
  进程自己做的 ， 内核不再替它读整行，也不再替它执行命令。
- 保留了内核 shell：它是 fallback，`zhsh3.elf` 起不来时不至于变砖（和 Linux 的
  `init=/bin/sh` 思路一样）。所以现在系统里有两层 shell：ring 0 的调试 shell，
  和 ring 3 的真 shell。
- 踩到的两个小坑：
  1. `sys_write` 的逐条日志会把屏幕刷爆（ring3 shell 每条命令都在写），
     `cmd_sh3` 里 `syscall_set_write_log(0)` 关掉；
  2. `exit` 一开始沿用上一条命令的退出码（敲了 `argv` 失败后 `exit` 变成 127），
     改成 `exit [n]`：无参退 0，`exit 3` 才退 3 ， 与 Linux `exit` 语义一致。
- 验收：`bash build/qemu_verify_m13.sh`（4 屏：启动+help / 内置命令 / 外部命令 / exit+PASS），
  产物在 `build/m13_verify/`；全量回归 `bash build/regress_all.sh`（M2…M13）。
- 命令表 41 → 42 条。

### ls / cat 也变成用户态程序 M14（已实现）

- 动机：M13 之后还有一条"观感差距" ， 敲 `ls` 时 shell 会去找 `/bin/ls.elf`，
  然后失败。因为 `ls`/`cat` 一直是内核里的 `cmd_ls()` / `cmd_cat()`：它们直接摸
  `ramfs_node_t` 的 `children` 链表。缺的不是程序，是一个系统调用。

- 新增 `SYS_READDIR 20`（Linux `getdents` 的雏形）。本 ABI 只有 rdi/rsi/rdx 三个参数位，
  所以签名定成：

  ```
  rax = 20;  rdi = 目录路径（NULL/空 = 当前目录）;  rsi = 序号;  rdx = 名字缓冲
  返回：0 = 文件，1 = 目录，-1 = 枚举结束（或不是目录、越权）
  ```

  名字缓冲长度固定 64（因为只有三个参数位，没有第四个位置放 cap；也正好
  等于 `ramfs_node_t.name` 的容量）。内核侧 `sys_readdir()` 先 `copy_path_from_user`，
  再调 `fs/ramfs.c` 新增的 `ramfs_readdir(path, index, name, cap, &type)` ，
  它按序号在 `dir->children` 上走 n 步，带回名字与类型，走完返回 `RAMFS_ERR_NOENT`。

  为什么用"序号"而不是"目录句柄"？本版没有 fd 之外的进程资源概念，序号已经够让
  `ls` 一页页翻完一个目录，而且调用方（用户态）不需要持有、也不需要 `close` 任何东西。

- `/bin/ls.elf`（`user/ls.c`，5544 字节）：`ls` 与 `ls <dir>`。无参时先
  `SYS_GETCWD` 拿当前目录，再 `for (index = 0; ; index++)` 一遍遍 `SYS_READDIR`，
  目录后面补 `/`，最后打印

  ```
  m10.txt
  (1 entries, read one by one through SYS_READDIR)
  ```

  那行 `(N entries, read one by one through SYS_READDIR)` 是刻意留的证据：它说明这
  N 个名字没有一个是内核一次塞给它的，全是它一个一个 syscall 问出来的。
  非目录/空目录打印 `ls: <path>: empty or not a directory` 并 `exit 1`。

- `/bin/cat.elf`（`user/cat.c`，6248 字节）：走 Linux 的老三样 ， `open` / `read` /
  `close`（M9 的 11/12/13），而不是让内核一次 `ramfs_read_file()` 把整份内容塞过来：

  ```
  fd = open(path);
  while ((n = read(fd, buf, 256)) > 0) write(1, buf, n);   // 一次 256 字节
  close(fd);
  ```

  它是 M9 fd 表的第一次"真实使用"：一个用户态程序按偏移一段一段读文件，意味着
  fd 里那个 `off` 字段真的在起作用（`read` 只认 fd，不再回头查路径）。

- 一屏里能看到什么（`build/qemu_verify_m14.sh`，3 屏）：

  ```
  [zh@zh_OS ~]$ wr                 <- 先用内核的 wr 造出 /home/zh/m10.txt（M10）
  hello from a ring3 file write
  this line was appended by the same fd
  [zh@zh_OS ~]$ sh3
  zh3:~$ ls
  m10.txt
  (1 entries, read one by one through SYS_READDIR)
  zh3:~$ ls /bin
  cat.elf  ls.elf  zhsh3.elf  reexec.elf  argvdemo.elf  ...  hello.elf
  (11 entries, read one by one through SYS_READDIR)
  zh3:~$ cat /home/zh/m10.txt
  cat: open("/home/zh/m10.txt") -> fd 0  (ring 3, one 256-byte chunk at a time)
  -----------------------------------------------------------
  hello from a ring3 file write
  this line was appended by the same fd
  -----------------------------------------------------------
  cat: EOF after 68 bytes, close(fd) -> 0
  ```

- `ls /bin` 里那 11 个 elf 就是全部用户态程序：hello / forkdemo / execdemo / fddemo
  / wrdemo / spawndemo / argvdemo / reexec / zhsh3 / ls / cat。它们是 initrd 嵌进内核
  镜像再 install 到 ramfs 的（`fs/initrd.c`），所以 `ls` 列的是真的文件系统内容，
  不是一张硬编码字符串表。

- 顺带把 ring3 shell 里的内核日志关掉了：M12 的 exec 日志、fork/wait 日志原本逐条刷屏，
  `cmd_sh3` 里 `task_set_exec_verbose(0)` + `syscall_set_write_log(0)` 一起关；
  这两个开关现在同时管 exec / fork / wait 三处（`kernel/task.c` 里把 fork 与 wait 的
  `[kernel]` 行也放到同一个 `g_exec_verbose` 后面）。屏幕才归 shell 自己。

- 里程碑意义：到这里"所有命令都是独立进程"不再有例外 ， 内建只有 shell 的
  `help/exit/echo/pwd/cd`（它们必须改 shell 自己的状态），其余每一条都是
  `fork → exec(/bin/<名字>.elf) → wait` 出来的真进程，`ls` 和 `cat` 也一样。
  和 Linux 的差别只剩"这些工具我是自己写的、只有几十行"而已。

- 验收：`bash build/qemu_verify_m14.sh`（3 屏），产物 `build/m14_verify/`；
  全量回归 `bash build/regress_all.sh`（M2…M14）。命令表仍是 42 条（`ls`/`cat`
  本来就是内核命令，这次是把它们的用户态替身加进 `/bin`）。
  ISO 重新生成后 5,748,736 字节（M13 版 5,734,400，+14,336 = ls.elf 5544 + cat.elf 6248 + 少量表格）。

### 写时复制 fork（COW）M15（已实现）

- 问题：M5/M7 的 fork 是"每个已映射页 `phys_alloc_frame()` + 整页 memcpy"。
  父子进程如果只是 fork 完立刻 exec（shell 敲一条命令的典型情形），那些复制出来
  的页一秒都不会被读，纯浪费。Linux 的做法不是"少复制一点"，而是根本不复制。

- 机制（三层）：

  1. 页帧引用计数（`mm/phys.c`，新增）：一张 `g_frame_ref[帧号]` 表，记录"几个页表项
     指着这一帧"。`phys_share_frame(pa)` 加一，`phys_release_frame(pa)` 减一并返回
     "是否真的归还了"。没有它，父进程退出时会连子进程还在用的帧一起还给分配器 ，
     那是典型的 use-after-free。
  2. 只读 + COW 标记的映射（`kernel/vmm.c`）：`vmm_map_4k_cow()` 把页映射成
     `PRESENT|USER|COW`，不带 `WRITABLE`。COW 用的是 PTE 第 9 位（x86-64 留给 OS
     的三位之一，Linux 用的是同一类位 `_PAGE_BIT_SOFTW1`）。
  3. 缺页时复制（`vmm_cow_fault()`，Linux `do_wp_page()` 的雏形）：收到 #PF 且满足
     "页存在 + 是写 + 那一项带 COW" → 申请一帧新的、拷 4KB、把 PT 项改成可写并清 COW、
     老帧 `phys_release_frame()` 减一。修好后 `iretq` 回去重试那条写指令。

- fork 现在做什么（`vmm_space_clone`）：

  ```
  for (每一页 p：父进程有映射) {
      vmm_map_4k_cow(child, va, p);              // 子进程指向同一帧，只读
      父进程 PT 项 = 同一帧 | PRESENT|USER|COW;  // 去掉 W，父进程也变只读
      phys_share_frame(p);                       // 引用计数 +1
  }
  ```

  所以命令行里那句 `copied pages=0` 是真的 0（M7 时这里是 1~3）。共享了几页由
  `shared=N` 报出来。fork 的成本从"与常驻内存成正比"降到"4 张页表帧"。

- 为什么父进程那一项也要改成只读：这是最容易漏的一步。只把子进程设成只读，
  父进程一写就直接改到共享帧里，子进程立刻看到脏数据 ， COW 就成了假的。
  必须两边都只读，谁写谁先分裂。

- 踩到的坑（这一版最值得记的一个）：第一版 `vmm_cow_fault()` 里写着
  "要求出错码 bit2（U/S）= 1，只修来自用户态的缺页"，结果跑 `sh3` 时内核直接
  `KERNEL PANIC: Page Fault`，`error code=0x3`、`cr2=0x40001080`、`cs=0x08`（ring 0）。
  原因是本版内核没有 `copy_to_user()`：`sys_getcwd` / `sys_readdir` 是内核
  直接往用户缓冲区写的，而 fork 之后父进程那页已经是只读 + COW。
  修法：判据里删掉特权级这一条 ， 只要是"present + write + 本窗口的 COW 页"，
  不管谁写都得先拿一份自己的副本。也别图省事把 CR0.WP 置 0 绕过去：
  那样内核的写会直接落进共享帧，把子进程那一份污染掉，COW 语义就毁了。

- 一屏里能看到什么（`cow` 命令，`build/qemu_verify_m15.sh` 第 1 屏）：

  ```
  [zh@zh_OS ~]$ cow
  M15 copy-on-write: fork() shares pages, only writes pay for a copy
    program   : /bin/cowdemo.elf
    before    : used=4081  free=28655
  run: the child writes its copy of a shared page, then the parent writes its own
  [cowdemo] g_value starts at 0x00001111   (the page is shared with the parent)
  [parent] after my write: g_value=0x00005555  writes=0x00000001
  [child ] after my write: g_value=0x0000aaaa  writes=0x00000001
  [parent] child exited with 0x00000000
  [parent] after the child is gone, my page still reads 0x00005555
  [cowdemo] child=0xaaaa  parent=0x5555  original=0x1111  -> isolated
    after     : used=4097  free=28639
    fork      : shared=2 page(s) mapped read-only+COW  (0 frames copied at fork)
    on write  : copied=4  page fault(s)=4  (only the pages each side wrote)
  M15 PASS: fork mapped the parent pages into the child as read-only+COW.
  ```

  读法：fork 时 0 帧被复制，只共享了 2 页（代码页 + 栈页）；真正付钱的是写过的页 ，
  父子各自写了自己的数据页和栈页，所以共 4 次 #PF、4 次复制。如果父子什么都不写，
  这 4 次也不会发生（Linux 在 fork 之后立刻 exec 的场景里就是这么省的）。

- M12 的回收也跟着改：`vmm_space_destroy()` 里用户页从 `phys_free_frame()` 换成
  `phys_release_frame()` ， 共享帧只减计数不归还，减到 0 才真的回分配器。
  这样"父进程先退出、子进程还活着"也不会踩到已被回收的帧。

- 验收：`bash build/qemu_verify_m15.sh`（3 屏：`cow` / `mm` / `sh3`+`ls /bin`），
  产物 `build/m15_verify/`。第 2、3 屏是回归证据：COW 改的是缺页路径，
  最容易连带弄坏的就是 exec 的地址空间回收（M12）和 ring3 shell（M13），
  两屏都 PASS，说明新路径和旧机制共存。命令表 42 → 43 条（新增 `cow`）。
  ISO 重新生成后 5,758,976 字节（M14 版 5,748,736，+10,240 = cowdemo.elf 6392 + 命令表与代码）。

### 按需分页 M16（已实现）

- 问题：到 M15 为止，装载一个程序时 `.bss` 是"整段真的分配 + 整页清零"的。
  程序声明 `char buf[64*1024]` 却只用 3 个字节，内核照样给它 16 帧 ， 一分不少。
  Linux 不这么干：页表项先不置 present，谁碰谁触发缺页，那一刻才给页。

- 两种"页还不存在"的原因，本版把它们分清楚了：

  | 情形 | 出错码 P 位 | 怎么办 |
  |---|---|---|
  | 从没映射过，但装载器登记过"这段是零" | `P=0` | 分配一帧（分配器返回的帧本身已清零）→ 映射（M16） |
  | 映射过、但只是共享（父子 COW），且这次是写 | `P=1` + `W=1` + PTE 第 9 位 | 复制一帧 → 改成可写（M15） |
  | 其他（野指针、栈溢出、越权） | 任意 | 交给上层：ring3 杀进程 / ring0 panic |

- `vmm_space_t` 里多了一张小表：`uint8_t desire[512]`（512 字节/进程），
  每个窗口页一个字节：0 = 不关心；`VMM_WANT_WRITE` = 这一页将来应该存在且可写。
  它相当于 Linux 的 `vm_area_struct`（"这段虚拟地址属于谁、什么权限"）的极简版：
  本版的用户窗口只有 2MB，所以用一张定长表就够了，不需要区间树。

- 装载器的改动只有一处（`kernel/elf.c`）：对"本页 ∩ 文件内容为空"的纯 `.bss` 页，
  不再 `phys_alloc_frame()` + 清零，改成 `vmm_space_want(va, 4096, VMM_WANT_WRITE)`
  然后 `continue`。半个页有文件内容的那种"混合页"仍然照旧拷内容（`.bss` 尾部清零），
  因为那页必须真的在。

- 统一缺页入口（`kernel/vmm.c` 的 `vmm_page_fault()`，Linux `handle_pte_fault` 的位置）：

  ```
  vmm_page_fault(va, err)
    ├─ vmm_cow_fault(va, err)          // M15：present + write + COW  -> 复制一帧
    └─ vmm_demand_fault_here(&s, va, err)
         // M16：!present + desire!=0 -> phys_alloc_frame()（已清零）-> 映射
         // 权限位取自 desire：VMM_WANT_WRITE -> |PAGE_WRITABLE
  ```

  `isr.c` 那边一行没改逻辑，只是把调用从 `vmm_cow_fault` 换成了 `vmm_page_fault` ，
  这就是把"缺页"从"一个里程碑的专用补丁"变成"一条正常的处理流水线"。

- fork 会继承"愿望"：`vmm_space_clone()` 现在把 `desire[]` 整张复制给子进程，
  否则父进程登记过、还没碰的页，到了子进程里一碰就变成真异常。
  `vmm_map_4k` / `vmm_map_4k_cow` 在映射时会把对应那一格清 0（承诺已兑现）。

- 一屏里能看到什么（`demand` 命令，`build/qemu_verify_m16.sh` 第 1 屏）：

  ```
  [zh@zh_OS ~]$ demand
  M16 demand paging: a page costs nothing until it is touched
    program   : /bin/demanddemo.elf
    frames    : free=28637
    image     : segments=1  mapped pages=1  registered-on-demand=16
  [demand] 64 KB .bss = 16 pages registered, 0 frames paid at load time.
  [demand] read  page 5  -> 0   (first touch: #PF -> a fresh zero page appeared)
  [demand] read  page 10 -> 0   (4 pages skipped: they are still holes, not RAM)
  [demand] read  page 15 -> 0   (another 4 pages skipped)
  [demand] wrote page 5=171  page 10=17  page 15=205
  [demand] 3 of 16 pages materialised; the other 13 never took a frame.
    cost@load : 8 frames (page tables + the file-backed pages only)
    cost@run  : 3 frames (only the pages the program actually touched)
    demand    : faults=3  pages materialised=3  (the other pages were never in RAM)
  M16 PASS
  ```

  `mapped pages=1` 与 `registered-on-demand=16` 是两个分开的账本：前者是"真的映射了"，
  后者是"答应了但还没给"。`cost@load` 8 帧是页表 4 帧 + 代码/数据页 + 栈页这类固定开销，
  `cost@run` 3 帧才是程序自己碰出来的。

- 一个必须讲清楚的点（也踩过）：读一页同样会触发 #PF ， 按需分配不区分读写。
  所以"遍历 16 页验证它们都是 0"这种做法本身就把 16 页全买回来了。第一版 demo 就是这么
  写的（跑出 `faults=10`），改成只碰 3 页（且跳着碰：5 / 10 / 15），数字才对上。
  这也解释了 Linux 里 `memset(buf, 0, 64K)` 之后 RSS 会立刻涨 16 页的原因。

- 验收：`bash build/qemu_verify_m16.sh`（3 屏：`demand` / `cow` / `sh3`+`ls /bin`），
  产物 `build/m16_verify/`。第 2、3 屏同样是回归证据：缺页入口被改写，最容易弄坏的是
  COW（M15）和 ring3 shell（M13），两屏都 PASS。命令表 43 → 44 条（新增 `demand`）。
  ISO 重新生成后 5,769,216 字节（M15 版 5,758,976，+10,240 = demanddemo.elf 6472 + 命令表与代码）。

### 信号 + waitpid + Ctrl-C M17（已实现）

- 为什么信号不能“立刻”送：一个进程可能正在 ring3 里自旋（一次系统调用都不做），
  也可能正躺在自己内核栈上跑内核代码。前者即使你把 pending 位置上了，它也永远不会
  自己发现；后者你更不能从别的 CPU/中断里改它的帧。Linux 的解法是“记下来，出门再送”：
  `send_sig()` 只置 `TIF_SIGPENDING`，真正的动作在 `exit_to_user_mode_loop()` ，
  回用户态的最后一步才 `get_signal()`，要么调 handler，要么按默认动作自杀。
  本版把这一段照抄成了两个函数：

  ```
  task_signal(pid, sig)           // IRQ1 里按 ^C、用户态 kill()、内核里 kill 都走它
      -> t->sig_pending |= 1u << sig     // 只置位，不打断任何人

  task_check_signals(r)           // interrupt_dispatch 出口（syscall 后 / IRQ 后 / 缺页修好后）
      -> 取 pending & ~mask
      -> SIGINT/SIGTERM/SIGKILL（且没被屏蔽）：task_terminate_by_signal(sig)
            退出码 = 128 + sig，term_sig = sig，notify_parent()，schedule_away()
      -> 其他号：本版没有默认动作，丢掉（Linux 里 SIGCHLD 默认是 ignore）
  ```

- `term_sig` 与 `exit_code` 分开记，对应 Linux 的 `WIFSIGNALED` / `WTERMSIG`：
  正常退出 42 和“被 SIGINT 杀掉”最终都要经过 `wait()`，但父进程必须能分辨这两件事。
  本版用“退出码 128+sig + term_sig”这一对来表达（和 shell 的 `$?` 约定一致）。

- `waitpid(pid)`（`SYS_WAITPID 21`）：`wait()` 是“随便哪个孩子”，`waitpid` 是“就等这一个”。
  实现上就是给原来那段循环加一层 pid 过滤：先扫僵尸（命中就收尸返回），再扫活着的
  （命中就 `TASK_WAIT` 睡下，子进程退出时把 code 写回本帧的 rax），
  M7 那套“用中断帧当返回值载体”的技巧原样复用，没有新增机制。

- Ctrl-C 走的是真中断，不是“shell 自己读到一个 ^C 字符”：

  ```
  IRQ1 (键盘)
    keyboard_handle_irq()      // 驱动里 Ctrl 按下位；此时按下 c 不产生字符，只置 ctrl_c_flag
    pic_send_eoi(irq)          // 坑：EOI 必须先发（第一版写成 return 在前，键盘整条线被屏蔽）
    keyboard_take_ctrl_c()     // 有 ^C 事件 ->
    task_signal_foreground(SIGINT)   // 置前台进程的 pending 位
  ...回到 interrupt_dispatch 出口 -> task_check_signals() -> 前台进程在下一次
     回 ring3 时被 128+2 = 130 杀掉
  ```

  “前台是谁”这件事，Linux 用进程组 + 控制终端的 `tcsetpgrp()` 表达；本版是 TCB 上的一位
  `foreground`，由 ring3 shell 在 `fork()` 之后、`waitpid()` 之前用 `SYS_SETFG` 设置，
  收尸之后用 `SYS_SETFG(-1)` 清空 ， 这样在提示符上按 ^C 不会误伤上一个已经退出的进程。

- 一屏里能看到什么（`sig` 命令 / `build/qemu_verify_m17.sh` 第 1 屏）：

  ```
  [zh@zh_OS ~]$ sig
  M17 signals: kill() only marks a bit; delivery happens on the way back to ring3
    created pid=0 (it has not run a single instruction yet)
    kill(0, SIGKILL) -> queued (pending bit set, nobody interrupted)
  [kernel] pid 0 terminated by SIGKILL (9), exit code 137
    killed    : term_sig=9  exit_code=137  sent=1  delivered=1
    demo      : pid=1 (fork -> kill(child,SIGKILL) -> waitpid)
  [sigdemo] parent: forked child pid=2, sleeping 30 ticks (300 ms)
  [sigdemo] child: spinning in ring3, no syscalls at all...
  [sigdemo] parent: kill(child, SIGKILL) -> queued
  [kernel] pid 2 terminated by SIGKILL (9), exit code 137
  [sigdemo] parent: waitpid(2) = 137   (128 + 9 = 137 means "killed by SIGKILL")
  M17 PASS
  ```

  第 1 段最值得看：进程还没执行过一条指令，SIGKILL 就已经 pending 了；它第一次
  从内核进 ring3 时就被打死 ， 说明送达点是“内核→用户”的边界，不是“某个循环里查一下”。
  第 2 段是 ring3 里父子双方演的同一件事，子进程全程自旋（`for(;;){}`，零系统调用）。

- 第 2 屏（Ctrl-C 真按下去）：`sh3` 里跑 `/bin/spin.elf`（纯自旋、没有 syscall），
  脚本发 `sendkey ctrl-c`，屏幕上是：

  ```
  [kernel] ^C -> SIGINT queued for the foreground process
  [kernel] pid 1 terminated by SIGINT (2), exit code 130
  [spin killed by signal 2 SIGINT, status 130]
  zh3:/bin$ _            <- shell 还在，提示符照旧可用
  ```

  这就是作业控制的第一块砖：按时钟中断把信号送进一个根本不在内核里的进程。

- 验收：`bash build/qemu_verify_m17.sh`（3 屏：`sig` / `^C` / ^C 之后 `ls /bin` 仍正常），
  第 3 屏顺带回归了 M14（`(15 entries, read one by one through SYS_READDIR)`，
  程序从 13 个涨到 15 个）。命令表 44 → 45 条（新增 `sig`）。
  ISO 5,787,648 字节（M16 版 5,769,216，+18,432 = spin.elf 5064 + sigdemo.elf 6224 + 命令与代码）。

- 还没做的（M18 的活）：用户态 `signal(sig, handler)` + `sigreturn`（现在只有默认动作，
  没法“捕获”）；`SIGSTOP`/`SIGCONT` + `fg`/`bg`/`jobs`（有了它们才有真正的作业控制）；
  信号屏蔽字 `sigprocmask`（字段 `sig_mask` 已经留好了）。

### 信号捕获 + 作业控制 M18（已实现）

M17 的信号只有三个默认动作（死、忽略、丢弃）。M18 补上 Linux 信号机制真正的那一半：
用户可以接管（`signal()` + `sigreturn`），以及作业控制（`SIGSTOP` / `SIGCONT` / `^Z` / `jobs` / `fg` / `bg`）。

#### 1) 用户 handler：内核要伪造一次"函数调用"

handler 是用户自己的函数，但它是被中断硬插进去的，没有任何人 `call` 过它。
Linux 干的事（`setup_rt_frame`）分三步，本版一模一样：

```
1) 把当前整帧（22 个 qword：15 个通用寄存器 + vector/error + rip/cs/rflags/rsp/ss）
   存进 TCB 的 sig_frame[22]                     ← 这是"回家"的凭据
2) 在用户栈上压一个返回地址，值是蹦床页地址    ← 内核伪造的"调用者"
3) rip = handler、rdi = 信号号（handler(sig)）、rax = 0
   然后 iretq ， CPU 就这么"跳进"了用户函数
```

handler 最后那条 `ret` 弹出第 2 步压的地址 → 落进蹦床页（
`VA = VMM_USER_BASE + VMM_USER_SPAN - 2 * 4096`，即栈页下面那一页）：

```
b8 18 00 00 00      mov eax, 24      ; SYS_SIGRETURN
cd 80               int  0x80
```

`SYS_SIGRETURN`（24 号）把 `sig_frame` 原样扣回中断帧，再 iretq ， 于是程序从
被打断的那条指令继续，寄存器、栈指针全都在原位。glibc 的 `__restore_rt`
用的就是同一招（它调 `rt_sigreturn`），区别只是那段代码在 vDSO 里，不在进程自己栈下。

- 蹦床页延迟创建：第一次真要送 handler 时才 `phys_alloc_frame()` + `vmm_map_4k`
  （记在 TCB 的 `tramp_pa`），fork 出来的子进程靠 `vmm_space_clone` 复制页自然继承。
- handler 期间 `sig_mask |= 1<<sig`（Linux 的 `sa_mask` 最小版），
  `sig_in_handler` 挡住嵌套（只有一格 `sig_frame`，嵌套会覆盖掉回家的路）。
- 不可捕获：`SIGKILL` / `SIGSTOP`（`SYS_SIGNAL` 直接返 -1，和 Linux 一致）。

#### 2) 送达点：只在"回用户态"那一帧动手（这轮最大的坑）

```
[kernel] SIGINT -> entering the user handler 之后立刻
KERNEL PANIC: General Protection Fault, rip = 0x...1017ab (iretq), cs = 8
```

原因：键盘 IRQ 完全可能在进程陷在内核里的时候到来（`SYS_SLEEP` 里的 `hlt` 循环就是）。
那时 `r` 是内核里那层的中断帧（cs=0x08、rsp 是内核栈），照它去改 rip/rsp，
iretq 就拿着内核的 cs 去跳用户地址。Linux 早就把这个位置定死了：
`exit_to_user_mode_loop()` 是唯一的 `get_signal()` 点。本版用一句
`if ((r->cs & 3) != 3) return;` 表达同一件事 ， pending 位留着，
等 syscall / IRQ 一路退回用户态边界再送。

#### 3) 停下与继续：`TASK_STOP` + `pick_next` 跳过

- `enum task_state` 新增 `TASK_STOP = 5`；`pick_next()` 只挑 `TASK_READY`，
  所以被停住的进程自动不上 CPU ， 不需要额外判断。
- `task_stop_current(sig, r)`：标 `TASK_STOP`、`term_sig = sig`、`foreground = 0`、
  叫醒等它的父进程（写回 `0x10000 | sig`，这就是 Linux `WUNTRACED` 的语义），
  再 `schedule_away()`。停住 ≠ 退出：不收尸、不释放槽位、`exit_code` 不动。
- 这里必须 `cur->frame = (uint64_t)r`：`schedule_away()` 靠 TCB 上的 frame 做 iretq，
  不记下来，SIGCONT 醒来就会跳进一个旧现场（实测过：`fg 1` 之后立刻 #GP）。
- `SIGCONT` 不能只置 pending 位：被停住的进程根本不会再跑到任何检查点。
  所以 `task_signal()` 里对 `TASK_STOP` 的进程直接 `task_continue_pid()`
  放回就绪队列 ， 就是 Linux 的 `signal_wake_up_state()`。

#### 4) 三个新系统调用

```
SYS_SIGNAL    24  (int sig, uint64 handler) -> 旧 handler；SIGKILL/SIGSTOP 返回 -1
SYS_SIGRETURN 25  ()                       -> 0 恢复成功；不在 handler 里 -1
SYS_GETSTATE   26  (int pid)               -> 0 FREE 1 READY 2 RUNNING 3 DEAD 4 WAIT 5 STOP
SYS_WAITPID   21  (int pid, uint32 flags)  -> flags: bit0 WNOHANG, bit1 WUNTRACED
                                              被停住返回 0x10000 | sig
```

`SYS_GETSTATE` 相当于 `/proc/<pid>/stat` 的第一个字母：`jobs` 用它判断
"还活着吗、是停着还是跑着"；`WNOHANG` 用它判断不了的事（比如退出码 0）
才走 `waitpid`。`SYS_SIGRETURN` 的号写死在蹦床页的机器码里，改号必须同时改
`task_install_trampoline()`。

#### 5) ring3 shell 的作业表（`user/zhsh3.c`）

```
static job_t g_jobs[4];   /* used / pid / state / last_code / name[24] */
```

- `run_command()`：fork 后登记作业 → `SIGTSTP` 来了由内核停住 → 父进程的
  `waitpid(pid, WUNTRACED)` 拿到 `0x10000|20`，打印 `[1] Stopped   jobdemo`，
  作业留在表里（进程还在内存里）。
- `jobs`：逐个 `SYS_GETSTATE`，DEAD 的顺手 `waitpid(WNOHANG)` 收尸并标 Done，
  `TASK_STOP` 的显示 Stopped，其余 Running。
- `fg <n>`：`kill(pid, SIGCONT)` → `SETFG` → `waitpid(pid, WUNTRACED)`；
  `bg <n>`：只发 `SIGCONT`，不 wait（回提示符）。
- `^Z` 由键盘驱动识别（`Ctrl+Z` 不产生字符，只置 `ctrl_z_flag`）→
  `isr.c` 的 IRQ1 里 `task_signal_foreground(SIGTSTP)`。

#### 6) 演示程序

- `/bin/sigcatch.elf`（`user/sigcatch.c`）：`signal(SIGINT, on_sigint)` 之后进
  200 轮 ×50ms 的循环（每轮打一个 `.`）。按 ^C 之后屏幕上出现
  `>>> inside my own handler, sig=2 (this is user code at ring3, not the kernel)`，
  handler `ret` → 蹦床 → `sigreturn`，循环从 counter=65 那一轮接着跑，
  最后 `exit(42)`，shell 打 `[sigcatch exited 42]`。
- `/bin/jobdemo.elf`（`user/jobdemo.c`）：每 100ms 数一个 tick，每 20 个打一行。
  `^Z` 停住（tick 停住）、`fg 1` 继续（tick 从 41 接到 60）、`^C` 杀掉（130）。

#### 7) 验收

```
bash build/qemu_verify_m18.sh
  screen 1: sigcatch ， signal(SIGINT, handler) + sigreturn
  screen 2: ^Z       ， 前台作业被 SIGTSTP 停住，jobs 里是 Stopped
  screen 3: fg 1     ， SIGCONT 继续 + ^C 杀掉（130）
-> M18 PASS: a user handler runs in ring3, sigreturn restores the frame,
             and ^Z / jobs / fg move a process between running and stopped.
```

`bash build/regress_all.sh` 覆盖 M2 … M18。ISO 从 5,787,648 涨到
5,808,128 字节（sigcatch.elf + jobdemo.elf + 蹦床页/作业表代码）。
`/bin` 里现在有 17 个程序。

#### 8) 这轮踩到的一个纯 C 坑（值得单独记）

`task_create_elf()` 里加了一段清零 handler 表的循环，用的是函数原来的循环变量 `i`，
加完后面还留着老的 `return (int)i;` ， 于是它返回 32 而不是 0。

后果极诡诈：fork 出来的 `sigcatch` 拿到 pid 32，父进程 `waitpid(32)` 立刻 ECHILD；
更糟的是 `sh3` 这个 ring-3 shell 拿到的 TCB 是 NULL，M4–M17 的 verify 全都没有 PASS 行
（只打 `state=??` / `died with a fault`），看着像"早期里程碑集体回归"，实际是一个返回值。

教训：函数尾部只要 `return i`，中间任何新加的循环都必须换变量；更稳的写法是
`return t->pid;` / `return child->pid;`（fork 与三条 create 路径现在就都是这么写的）。

### 块设备上的 ext2 只读挂载 M19（已实现）

到 M18 为止，内核里的文件全都在内存里：`ramfs`（`touch` 写进去的）和 `initrd`（启动时把嵌入
的 17 个 ELF 铺进 `/bin`）。掉电就没了。M19 把"真正的磁盘文件系统"接进来 ，
读的是 ATA 主通道主设备（QEMU `-drive if=ide,index=0`）上一张真 ext2 镜像。

#### 1) 三层结构，和 Linux 的调用链一一对应

```
用户:  ext2cat /docs/note.txt
  ↓  shell/cmd_ext2.c          参数 + 错误码翻译
fs:    fs/ext2.c               超级块 -> 块组描述符 -> inode 表 -> inode -> 目录项 -> 数据块
块层:  drivers/ata.c           ata_read_sector(lba, buf)   （B2 的 PIO 驱动，一行未改）
硬件:  0x1F0 端口 LBA28 + PIO
```

Linux 那边是 `ext2_readpage()` → `sb_bread()` → `submit_bh()` → 块设备驱动；
这里少了缓冲层和 BIO，把 `sb_bread()` 直接写成了 `read_block_to()` ， 一块 = `block_size/512`
个扇区，一扇区一扇区地要。

#### 2) 挂载：只做三件事

1. 超级块：绝对偏移 1024（扇区 2、3 拼出 1024 字节），`s_magic` 必须是 0xEF53，
   否则报 `not an ext2 filesystem (magic != 0xEF53)`；
2. 块大小：`bs = 1024 << s_log_block_size`（1024 / 2048 / 4096 都支持）；
3. 块组描述符表：紧跟在 `s_first_data_block + 1` 那个块后面，第 0 组的
   `bg_inode_table`（偏移 8）就是 inode 表的起始块号。

`ext2info` 把这几项摊开打印，和宿主上的 `dumpe2fs -h` 逐项对得上：

```
magic      : 0xef53
block size : 1024 bytes   blocks=16384
inodes     : 4096   first_ino=11   inode_size=256
per group  : blocks=8192  inodes=2048
gdt block  : 2   inode table block=68
```

#### 3) inode 定位（ext2 的核心公式）

```
组号   group = (ino - 1) / inodes_per_group
组内号 index = (ino - 1) % inodes_per_group
inode 在表里的偏移 = index * inode_size
读哪一块 = bg_inode_table + 偏移 / block_size
```

`ino == 2` 永远是根目录（ext2 把根 inode 写死在 2 ， Linux 里就是 `EXT2_ROOT_INO`）。
inode 里只取四样：`i_mode`（判断目录/普通文件）、`i_size`、`i_block[0..14]`、跨块时按
`inode_size` 拼两块。rev0 的 inode 是 128 字节，rev1 由 `s_inode_size`（本例 256）决定。

#### 4) 目录项与文件名

ext2 目录内容不是"名字列表"，而是一串变长记录：

```
偏移 0  inode (4)   偏移 4  rec_len (2)   偏移 6  name_len (1)   偏移 7  file_type(1，可选)
偏移 8  名字(name_len 字节)，剩余 rec_len - 8 - name_len 是填充
```

`file_type` 那个字节是否存在，取决于 `s_feature_incompat` 的 FILETYPE(0x2) 位 ，
这一位决定了名字从偏移 7 还是 8 开始。本版按这一位算 `g_name_off`，两个分支都写了，
否则遇到老 ext2 镜像名字会整体错一位。`rec_len` 必须让 `off += rec_len` 最后正好走到块尾，
非法就直接报 `corrupt inode or directory entry`，不做"继续猜"。

`ext2ls` 跳过 `.` 和 `..`，目录亮蓝带 `/`、文件浅灰、每行 4 个 ， 和 `fatls` 同一套视觉语言。

#### 5) 读文件：直接块 → 一级间接 → 二级间接

```
i_block[0..11]  12 个直接块        → 前 12KB（bs=1024 时）
i_block[12]     一级间接块         → 再 256KB
i_block[13]     二级间接块         → 再 64MB
```

`copy_from_pointer_block()` 用一个 `level` 参数表达两级（2 → 递归进 1），这就是 ext2 的
间接块树。验收里那张 `big.txt` 是 22,420 字节，早就过了 12 个直接块；
屏幕上先打 `ext2cat: /big.txt (22420 bytes)`，滚过 400 行之后最后一行是
`TAIL-MARKER-18KB-OK` ， 说明第 13 块之后的字节确实是从一级间接块里读出来的。

#### 6) 四个新命令（命令表 45 → 49 条）

```
ext2mount            挂载主通道主设备上的 ext2（失败会给具体原因）
ext2info             打印超级块几何（magic / block size / inode_size / inode table）
ext2ls [path]        列目录；不存在 / 不是目录 / 未挂载 分别报不同错误
ext2cat <path>       打印文件；>32KB 截断并亮黄提示
```

ext2 的命令与 ramfs 的 `ls/cat`、FAT16 的 `fatls/fatcat` 互不覆盖：
三套文件系统同屏并存，各自读各自的那块盘。

#### 7) 验收

```
bash build/mk_ext2.sh            # 造 16MB ext2 镜像 + 5 个测试文件（宿主上用 mke2fs/debugfs）
bash build/qemu_verify_m19.sh    # QEMU 挂 -drive if=ide,index=0，3 屏
  screen 1: ext2mount + ext2info ， 超级块 -> 块组描述符
  screen 2: ext2ls / + ext2ls /docs + ext2cat /docs/note.txt + 不存在路径报错
  screen 3: ext2cat /big.txt（22KB，走一级间接块，末尾 TAIL-MARKER 可见）
-> M19 PASS: the kernel walked ext2 from its superblock down to a 22KB file
             (block group -> inode table -> inode -> directory entry -> indirect block).
```

### 统一命名空间：VFS 挂载表 M20（已实现）

M19 之后栈里已经躺着三套文件系统：`ramfs`（内存）、`fat16`（从盘）、`ext2`（主盘）。
它们各自有一套命令（`ls` / `fatls` / `ext2ls`），用户得自己记住"我现在在哪个盘上"。
Linux 不是这样的：一个 `/`，不同的子树挂不同的文件系统。M20 把这件事补上。

#### 1) 只保留两样真正起作用的东西

Linux 的 VFS 有 `super_block`、`vfsmount`、`dentry`、`inode`、`file_operations` 一大套；
这里只做两条：

```
struct vfs_mount {  char prefix[32];  vfs_fs_t fs;  used;  }   // 挂载点 + 谁在上面
vfs_resolve(path) -> { 挂载项, 该 FS 内的路径 }                // 最长前缀匹配
```

以及一个 `vfs_list / vfs_read` 的分发层 ， 相当于 `file_operations` 的间接调用，
这里用 `switch (fs)` 代替函数指针表（freestanding、没有虚表也够用）。

#### 2) 最长前缀匹配（代替 dentry 树向上回溯）

```
ls /mnt/docs/note.txt
 -> 规范化：折叠 "//"、去掉 "./"、处理 ".."                     （normalize_abs）
 -> 相对路径先拼上 cwd（Linux 的 nd->path 也是从 cwd 开始的）
 -> 在挂载表里挑"最长的、能当路径前缀的"那一个：/mnt
 -> 剩下的 /docs/note.txt 交给 ext2；ext2 那边的根就是 /mnt 的根
```

`prefix_match()` 要求前缀之后正好是 `'\0'` 或 `'/'` ， 否则 `/mntx` 会被 `/mnt` 误命中，
这是挂载点匹配里最经典的一个坑。

#### 3) 没挂载点匹配上 -> 原样回落 ramfs（纯增量的关键）

`vfs_resolve` 找不到挂载点就返回 0，`vfs_list/vfs_read` 返回 `VFS_ERR_NOENT`；
`cmd_ls` / `cmd_cat` 看到这个码就走 M1 以来的那段老代码，连颜色、列宽、每行 4 个都没变。
所以挂载表空着的时候（也就是开机默认状态），`ls` / `cd` / `pwd` / `cat` 的行为与 M19 完全一致 ，
M13/M14 那些验收脚本逐字节比对照样过。

#### 4) cwd 归谁：ramfs 还是 VFS

`ramfs` 的目录树里根本没有 `/mnt` 这个节点，所以 挂在挂载点里的 cwd 由 VFS 自己持有：

```
cd /mnt/docs       -> vfs_set_cwd("/mnt/docs")   （ramfs_chdir 不会被调用）
pwd                -> vfs_get_cwd() = /mnt/docs  （ramfs_get_cwd 会返回 "~"，不对）
ls / cat note.txt  -> 相对路径按 VFS 的 cwd 拼接，再走最长前缀匹配
cd ..              -> vfs_join_cwd() 砍掉末尾一段 -> /mnt
cd /               -> vfs_under_mount("/") 不成立 -> ramfs_chdir("/")，VFS cwd 退回根
umount /mnt        -> 如果 cwd 就在被卸的挂载点里，cwd 自动退回 "/"
```

#### 5) 三个新命令（命令表 49 → 52 条）

```
mount <ext2|fat> </dir>   先把底层 FS 挂上（ext2mount / fatmount 那一步），再登记 vfsmount
umount </dir>             从挂载表里摘掉
mounts                    打印挂载表；空表时明确说 "every path goes to ramfs"
```

顺序和 Linux 一样：先有 superblock，再有 vfsmount。

#### 6) 验收

```
bash build/qemu_verify_m20.sh        # QEMU 挂 ext2.img（if=ide,index=0），3 屏
  screen 1: mounts 空表 -> mount ext2 /mnt -> mounts -> ls /mnt -> cat /mnt/hello.txt
  screen 2: cd /mnt/docs -> pwd(/mnt/docs) -> ls / cat note.txt -> cd .. -> pwd(/mnt)
  screen 3: umount /mnt -> ls /mnt 报红（已经回落 ramfs，"没有这个目录"）
-> M20 PASS: one namespace -- /mnt is ext2, everything else is ramfs,
             no code in user space changed.
```

`ext2ls` / `ext2cat` / `fatls` / `fatcat` 一个没删：它们现在是"绕过 VFS 直连调试"用的，
就像 Linux 里 `debugfs` 之于 `mount`。

### ext2 可写：位图分配与建文件 M21（已实现）

M19 让内核读得懂 ext2，M20 把它挂进了统一的 `/`。但只能读。M21 开始写：
让内核自己在块位图和 inode 位图上分配资源，写数据块、写 inode、往父目录插目录项。
能不能算"写成功了"，不看内核自己的 `ext2cat` ， 要拿宿主上的 `debugfs` 和 `e2fsck` 来验。

#### 1) 写的基本单位：一个块

`read_block_to()` 的镜像版本 `ext2_write_block()`：一个 ext2 块 = `block_size/512` 个扇区，
逐个 `ata_write_sector()` 写下去。write-through，没有页缓存，所以也就没有 fsync
（Linux 那边 `ext2_sync_inode()` 是为了把脏页交出去，这里每改一个字节立刻落盘）。

#### 2) 分配器：块位图与 inode 位图

```
块:   bit = (块号 - s_first_data_block) % blocks_per_group
      组   = (块号 - s_first_data_block) / blocks_per_group
      alloc: 在 bg_block_bitmap 指向的块里找第一个 0 位，置 1
inode: 组   = (ino - 1) / inodes_per_group
      bit = (ino - 1) % inodes_per_group
      alloc: 在 bg_inode_bitmap 里找第一个 0 位，组 0 要跳过 1 号与 s_first_ino 之前的保留项
```

分配完要同时改三处，缺一个 `e2fsck` 就会报：

1. 位图本身（置 1）
2. 组描述符里的 `bg_free_blocks_count` / `bg_free_inodes_count`（减 1，建目录还要 `bg_used_dirs_count` 加 1）
3. 超级块的 `s_free_blocks_count` / `s_free_inodes_count`（减 1）

`ext2free` 每次重新读超级块打印这两个数，所以"写一个 32 字节文件"在屏幕上的证据是：

```
free blocks 15183   free inodes 4079      <- 写之前
created /zhnew.txt  inode 18  32 bytes written to disk
free blocks 15182   free inodes 4078      <- 写之后（各减 1）
```

#### 3) `i_block[]` 的写版本（bmap）

Linux 的 `ext2_get_block()` 要处理"逻辑块号 → 物理块号"的全部三级映射。这一版只做
12 个直接块（`<= block_size*12` 字节，bs=1024 时 12KB），每个逻辑块现分配一个物理块：

```
for 每个逻辑块:
     alloc_block()  -> 物理块号
     写满这个块（尾部补 0，不留磁盘上的旧垃圾）
     inode->i_block[n] = 物理块号
```

间接块的写（`i_block[12]` 分配一个指针块、再写它指向的数据块）留到写大文件那一步 ，
读路径 M19 已经能走间接块了，写路径补齐只是"多分配一层块"。

#### 4) 建文件的四步（和 Linux `ext2_create` 同构）

```
1. alloc_inode()                     -> 拿到 ino，位图 + 两处计数都更新
2. 分配数据块并写内容                -> i_block[0..n]
3. 把 inode 写进 inode 表            -> 满 256 字节先清零，只填 mode/size/links/i_blocks/
                                        时间戳/i_block[]（零填充很重要：新 inode 位置
                                        可能是别人用过的，不清零会把旧值带进来）
4. add_dir_entry()                   -> 父目录里插一个目录项
```

第 4 步就是 `ext2_add_entry()` 的核心技巧 ， 拆 `rec_len`：

```
原来:  [ inode=A | rec_len=1012 | name=".." ]
需要:  插入 name="zhnew.txt"，新项长度 need = 8+10 向上取整 = 20
做法:  [ inode=A | rec_len=12 | name=".." ][ inode=18 | rec_len=1000 | name="zhnew.txt" ]
       把前一项的 rec_len 砍到它自己实际用的长度，剩下的空间正好让新项落脚
```

目录一个块都没有时（`block[0]==0`）先 `alloc_block()` 一个整块，并把父 inode 的
`i_size` 加上一个块大小 ， 这就是"目录扩容"。

#### 5) 两条健壮性约定

- 同名冲突：建之前先 `dir_lookup()`，有同名直接报 `file exists`（屏幕上红字可见）。
- 只支持直接块：超过 12 块就报 `no space left on the device`，
  不会去写坏间接块 ， 宁可少支持，也不写出一张 `e2fsck` 会骂人的盘。

#### 6) 验收（三重证据）

```
bash build/qemu_verify_m21.sh
  screen 1: ext2free(15183/4079) -> ext2create /zhnew.txt -> ext2free(15182/4078)
  screen 2: ext2cat /zhnew.txt 读回来 + ext2ls / 里出现 zhnew.txt + 再建同名报 file exists
  screen 3: ext2cat /hello.txt、/docs/note.txt ， 旧文件一个字节没坏
宿主侧（完全不经过内核）:
  debugfs -R "ls -l /"        -> 18  100644 (1) 0 0 32  zhnew.txt
  debugfs -R "stat /zhnew.txt"-> Inode: 18  Mode: 0644  Size: 32  Blocks: 2
  debugfs -R "cat /zhnew.txt" -> written by the zh kernel itself
  e2fsck -fn                 -> 18/4096 files, 1202/16384 blocks，五个 Pass 全过、0 错误
```

`e2fsck` 一句错都不报，才是"内核真的写出一张合法 ext2"，而不是"内核自己读自己写的缓存"。

### 间接块写：让文件越过 12KB M22（已实现）

M21 的写路径只有 12 个直接块，超过 12KB 就 `no space left on the device`。
M19 的读路径早就会走 `i_block[12]` 了 ， 这一步把写的对称面补上，
于是"内核能写出的文件"从 12KB 涨到 268KB（`block_size*(12 + block_size/4)`）。

#### 1) 一次分配两种东西

```
12 个直接块:   i_block[0..11]  每个槽一个数据块
一级间接:      i_block[12]  ->  指针块（里面 256 个 u32，每个指向一个数据块）
```

指针块里那 256 个槽 = `block_size / 4`（bs=1024 时 256）。所以理论上限是
`12 + 256 = 268` 个块，bs=1024 时 268KB；这也就是 Linux `ext2_get_block()` 里
`add_branch()` 做的事 ， 先分配一个"枝"，再往枝上挂叶子。

#### 2) 攒完再写指针块

数据块是一个一个分配、一个一个写的，但指针块最后才写一次：

```
for 第 13..N 块:
      phys = alloc_block()
      write(phys, data)              <- 数据立刻落盘
      g_wptr[slot*4] = phys          <- 指针先攒在内存里
      slot++
write(i_block[12], g_wptr)           <- 一次写回，256 个槽同时生效
```

这样省掉 255 次"改一个槽就写回整块"的重复落盘，但代价是中途崩溃会留下
"数据块已分配、指针块还没写"的半成品 ， 正是 Linux 里 journalled 日志要解决的
问题。本项目先不碰 journal，把顺序做成"数据先、指针后"已经算对得起 ext2 的良心。

#### 3) `i_blocks` 要算上指针块

`i_blocks` 是512 字节扇区的计数，不是块数：

```
i_blocks = (数据块数 + 1(有间接块时)) * (block_size / 512)
```

再写一个 18.4KB 的文件，是 18 个数据块 + 1 个指针块 = 19 个 1024 字节块
= 38 个扇区，`debugfs` 里 `Blockcount: 38` 对得上。少算这一个指针块，
`e2fsck` 的 Pass 5（group summary）就会抓到块计数不符。

#### 4) 新命令 `ext2fill` 为什么存在

`ext2create` 的内容来自命令行，最多 4000 字节，天然到不了 12KB。
所以加一条专门的命令：给一个 KB 数，内核自己在内存里生成等量的正文
（每行 `line 000 of the indirect-block write test`），末尾追加一行
`END-OF-INDIRECT-WRITE` ， 这一行必然落在第 13 块之后，
只有指针块写对了，`ext2cat` 和宿主上的 `debugfs cat` 才能把它读出来。
这就是"用内容本身证明间接块生效"，而不是靠打印一个块号自证。

#### 5) 验收

```
bash build/qemu_verify_m22.sh
  screen 1: ext2free 15183/4079 -> ext2fill /big2.txt 18 -> ext2free 15164/4078
            wrote /big2.txt  inode 18  18418 bytes, 18 data blocks, indirect ptr block #634
  screen 2: ext2cat /big2.txt 滚到第 438 行，末行 END-OF-INDIRECT-WRITE
宿主侧:
  debugfs -R "stat /big2.txt"
    Size: 18418   Blockcount: 38
    BLOCKS: (0-11):622-633, (IND):634, (12-17):635-640        <- (IND) 就是 i_block[12]
    TOTAL: 19
  debugfs -R "cat /big2.txt" | tail -1  ->  END-OF-INDIRECT-WRITE
  e2fsck -fn  ->  18/4096 files, 1220/16384 blocks，五个 Pass 全过、0 错误
```

少 19 个块（15183 → 15164），`(IND)` 落在中间，`e2fsck` 一句不报 ，
三条证据互相对得上，才叫"间接块真的写通了"。

### 删除：把块、inode 和目录项都还回去 M23（已实现）

M21/M22 让盘只会变胖。删文件看着简单，其实是四个独立的归还动作，
少做任何一个 `e2fsck` 都会留下"孤儿块"或"幽灵 inode"。

#### 1) `free_block()`：位图 + 组描述符 + 超级块

```c
group = (blk - first_data_block) / blocks_per_group;
bit   = (blk - first_data_block) % blocks_per_group;
位图 bit 清 0                     <- bg_block_bitmap
bg_free_blocks_count   + 1        <- 组描述符
s_free_blocks_count    + 1        <- 超级块
```

分配时是"三处一起减"，释放就是"三处一起加"。
这里加了一条 Linux 没有的保险：位本来就是 0 就报 `corrupt inode or directory entry`
， 重复释放是文件系统最容易变成"看起来正常、实则到处是洞"的错，
宁可红字报错，也不要静悄悄把它当成功。

#### 2) `ext2_truncate()`：顺序反了就漏块

```
i_block[0..11]   -> 直接 free_block()
i_block[12]      -> 读指针块，逐个 free 它指向的数据块，再 free 指针块本身
i_block[13]      -> 二级间接：递归一层（free_ptr_tree(level=2)）
i_block[14]      -> 三级间接：本内核从不分配，读到非 0 直接报 corrupt
```

指针块必须先读完再释放。如果先 `free_block(ptr)` 再想遍历里面的指针，
那块内容可能已经被下一个分配者覆盖了 ， 这是真实内核里踩过的经典坑。
`free_ptr_tree()` 用 `g_freebuf` 读指针块，而 `free_block()` 用 `g_freebm` 读位图，
两个缓冲必须分开（本轮就是这里先写成了共用一个，导致 18KB 文件删到第 13 块时
`ext2rm: I/O error`，因为指针块缓冲被位图内容冲掉了）。

#### 3) `remove_dir_entry()`：`rec_len` 反向合并

建文件时是"把前一项的 `rec_len` 砍小、剩下空间给新项"；删就是反过来：

```
原来:  [ "hello.txt" | rec_len=32 ][ "zhnew.txt" | rec_len=980 ]
删除:  把被删项的 rec_len 加到前一项上
结果:  [ "hello.txt" | rec_len=1012 ]
```

这样一块目录始终没有碎片，`e2fsck` 的 Pass 2 才不抱怨。
被删项正好是块里第一项时没有前驱可并，只能把 `inode` 置 0（Linux 也这么处理）。

#### 4) inode 的三件事：`links=0`、`i_dtime`、`i_blocks=0`

```
i_links_count = 0
i_dtime       = 删除时刻（0x14 偏移，不是 0x08！）
i_blocks      = 0
i_block[0..14]= 0
```

`i_dtime` 踩了个偏移的坑：ext2 inode 里 `0x08` 是 `i_atime`、`0x14` 才是 `i_dtime`。
先写成 `0x08` 时 `e2fsck` 报 `Deleted inode 18 has zero dtime` ，
它用"dtime 是否非 0"来判断"这个 inode 是不是被删过"。写错了不报别的，就报这一句。

#### 5) 验收

```
bash build/qemu_verify_m23.sh
  screen 1: ext2free 15183 -> ext2fill /big2.txt 18（15164）-> ext2rm（回 15183/4079）
            removed /big2.txt  inode 18  19 blocks freed
  screen 2: ext2ls / 里 big2.txt 没了、ext2cat 报 no such file、再删一次也报 no such file
  screen 3: 建一个 45 字节小文件（inode 又拿到 18）、删掉、计数回到 15183/4079，
            hello.txt 原样可读
宿主侧:
  e2fsck -fn  ->  17/4096 files, 1201/16384 blocks，与造镜像时的原始值完全相同
```

"回到原始值"是这一步最硬的判据：19 个块、1 个 inode、1 个目录项、父目录的
`rec_len` 全部还原，盘和没动过一样 ， 只有链路每一环都还对了才可能。

#### 6) 已知限制

- 不支持删目录：`ext2rm /docs` 会红字 `is a directory (rmdir is not supported yet)`。
  删目录要额外处理 `.` 和 `..` 的 `nlink`、父目录 `bg_used_dirs_count`，
  以及"目录里还有文件就不许删"的检查，留给下一步。
- 没有硬链接：`i_links_count` 恒为 1，所以"减到 0 才释放"的完整语义还没用上。

### VFS 写路径：touch 与 rm 落到 ext2 M24（已实现）

M20 的 VFS 只会 `list` / `read`。写请求根本到不了 ext2 ， `touch /mnt/x`
一直是 ramfs 在自己的树里造节点，而 ramfs 里压根没有 `/mnt` 这一层，所以
`ls /mnt` 看不到、重开 QEMU 就消失。M24 补齐 `create` / `unlink` 两个入口。

#### 1) 形状照着 inode_operations 来

```
vfs_create(path, data, len)   ≈  inode->i_op->create()
vfs_unlink(path)              ≈  inode->i_op->unlink()
```

两个函数都先 `vfs_resolve()`：没匹配到挂载点就返回 `VFS_ERR_NOENT`，
命令层看到这个错就照旧走 ramfs。这条"回落"是 M20 定下的规矩，
所以挂载表空着时 `touch` / `rm` 的行为一个字节都没变（M13/M14 的逐字节比对仍然过）。

#### 2) 大文件判断要用底层真实的 block_size

```c
if (len > (uint64_t)ext2_block_size() * 12u)
    ext2_create_big(...)     /* 走间接块 */
else
    ext2_create(...)         /* 12 个直接块够了 */
```

不写死 12KB ， 如果哪天镜像改成 4096 字节块，12 个直接块就是 48KB，
写死常量会让大文件被错判成"超限"。

#### 3) FAT16 明确拒绝写

`vfs_create` / `vfs_unlink` 里 FAT16 分支返回 `VFS_ERR_RO`，命令层翻成
`read-only file system`。M8 起 FAT16 这条链路就是只读的，
不假装能写、也不悄悄改去写 ramfs ， 报错比"看起来写成功"诚实。

#### 4) 两种输出风格本身就是证据

```
[zh@zh_OS ~]$ touch /mnt/vfsnew.txt
created /mnt/vfsnew.txt  (inode 18)          <- VFS：能报出 ext2 分配的 inode 号
[zh@zh_OS ~]$ touch /home/zh/fbfile.txt
created: /home/zh/fbfile.txt                 <- ramfs：老的 emit_ok 格式
```

同一台机器上两条路径、两种提示，正好说明请求走的是两套实现。
`inode 18` 这个号也不是随便编的：它来自 `alloc_inode()` 的返回值。

#### 5) 验收

```
bash build/qemu_verify_m24.sh
  screen 1: ext2mount -> mount ext2 /mnt -> ext2free 15183/4079
            -> touch /mnt/vfsnew.txt（inode 18，free inodes 4079 -> 4078）
            -> ls /mnt 里出现 vfsnew.txt
  screen 2: cat /mnt/vfsnew.txt（0 字节，什么都不打印）
            -> rm /mnt/vfsnew.txt（0 blocks freed）-> ls /mnt 里没了
            -> 再 rm 一次报 no such file -> ext2free 回到 4079
  screen 3: touch /home/zh/fbfile.txt -> "created: ..."（ramfs 风格）
            -> rm 掉 -> 回到初始
宿主侧:
  debugfs -R "ls -l /"  -> 没有 vfsnew.txt（真的删干净了）
  e2fsck -fn           -> 17/4096 files, 1201/16384 blocks，无 WARNING
```

`touch` 建的是 0 字节文件：`ext2_create(len=0)` 不分配数据块，只占 inode 和目录项，
所以屏幕上是 `free inodes -1、free blocks 不变`，`rm` 时 `0 blocks freed` ， 这两个数
就是"空文件到底占什么"的直接答案。

#### 6) 已知限制

- `mkdir /mnt/d` 还不行：ext2 的 `alloc_inode(is_dir=1)` 已经能正确维护
  `bg_used_dirs_count`，但"写 `.` / `..` 两个目录项 + 父目录 `nlink++`"这一整套
  还没接 VFS，`mkdir` 仍只走 ramfs（在挂载点里会报 `no such file or directory`）。
- `cat` 空文件不打提示：`cat` 命令本身没有 `ext2cat` 那种 `(N bytes)` 前缀，
  所以 0 字节文件看起来"没反应"，其实是对的。
- 写只新建、不追加：`vfs_create` 同名会报 `file exists`，没有 `O_TRUNC` /
  `O_APPEND` 语义 ， 现在还没有 fd 落到 ext2 上。
### 图形模式与分辨率：framebuffer 控制台 M25（已实现）

前面 24 步的屏幕一直是 VGA 文本模式：显存固定在 `0xB8000`，一个字符 2 字节，80×25。
这个模式的"分辨率"是硬件写死的（QEMU 下永远是 720×400），所以在文本模式里谈"调分辨率"没有意义。

M25 换掉的是显示后端：让 GRUB 把显卡切到图形模式（VBE），内核从 Multiboot2 里拿到
framebuffer 的地址、宽高、行跨距、色深，再自己用点阵字体把字一个个像素画上去。
这就是 Linux 的 `fbcon` 干的事。做完之后：

* 屏幕尺寸不再写死，文本行列是算出来的：`列 = 宽/8`、`行 = 高/16`
* 有了运行时改模式的能力（`res 1024x768`），不用重启换分辨率
* 内存里没有 `0xB8000` 那块字符缓冲了，一切都走线性帧缓冲

#### 1) 为什么要新写一套字符渲染

文本模式下"写字"是往 `0xB8000` 放一个编码，字符形状由显卡内的字符发生器画。
图形模式下没有字符发生器，显存里全是像素，一个字符要自己拼出来：

```
像素 (x0 + x, y0 + y) = 字模第 y 行的第 x 位 ? 前景色 : 背景色
```

字模来自 Linux 控制台字体 `Lat15-Fixed16.psf.gz`（实际是 PSF1：magic `36 04`、
`charsize = 16`、count 字段为 0 表示 256 个字形）。`build/mkfont.py` 把它转成 C 数组：

```
python3 build/mkfont.py /usr/share/consolefonts/Lat15-Fixed16.psf.gz drivers/font8x16.c
-> wrote drivers/font8x16.c: 95 glyphs
```

`drivers/font8x16.c` 里是 `const uint8_t g_font8x16[95][16]`，下标 = `ASCII - 32`，
每个字形 16 字节、每字节是该行 8 个像素（最高位在最左）。抽 `'Q'` 出来验证过：
`0x00,0x00,0x3C,0x42,...0x5A,0x66,0x3C,0x03,...` ， 中间那圈 `0x42` 就是 O 的左右两竖，
`0x5A`/`0x66` 是 Q 的斜脚。

#### 2) 三个新文件

| 文件 | 内容 |
| --- | --- |
| `drivers/font8x16.c` | 95 个 8×16 字形（`build/mkfont.py` 生成） |
| `drivers/font8x16.h` | `FONT_W 8` / `FONT_H 16` / `FONT_FIRST 32` / `FONT_LAST 126` |
| `drivers/fb.c` / `fb.h` | 标签解析、帧缓冲映射、清屏/写字符/滚屏、`res` 换模式 |

`drivers/` 本来就在 `build.sh` 的自动扫描列表里，所以这两支源码不用再 `SOURCES+=`。

#### 3) 从 Multiboot2 拿到屏幕

`boot/boot.asm` 的头里加了一个帧缓冲请求标签（type = 5），宽高色深都写 0：

```
    dw 5                        ; 帧缓冲标签
    dw 0                        ; flags
    dd 20                       ; size
    dd 0                        ; width  = 0：不指定
    dd 0                        ; height = 0：不指定
    dd 0                        ; depth  = 0：不指定
```

关键点：宽高写 0。写死一个（比如 1024/768/32）GRUB 只会照办那一个，菜单就再也没法
换档了；写 0 表示"你说得算"，GRUB 自己挑一个它拿得到的模式，然后在信息结构里塞一个
type = 8 的标签告诉内核"我给你的是这个"。

`kernel/kernel.c` 的 `kernel_main` 本来就有 `mb2_info`（`boot.asm` 第 51 行
`mov [mb2_info], ebx` 存下来的），M25 在 `phys_init` 之后接上：

```c
phys_init(mb2_magic, mb2_info);
(void)fb_init(mb2_info);   /* [ADD] M25 */
```

`fb.c` 里沿着标签链表走（每个标签 8 字节头，按 8 字节对齐跳到下一个），
碰到 `type == 8` 读出：

```
framebuffer_addr(u64)  pitch(u32)  width(u32)  height(u32)  bpp(u8)  type(u8)
```

只要 `type == 1`（RGB 直色）且色深是 32/24/16 就接。不是这种情况就返回 0，
调用方继续用 `0xB8000` ， 这样 ISO 在没有图形环境的机器上照样能起来。

#### 4) 帧缓冲不在低 1GB：补一段 2MB 大页映射

`paging_init()` 只恒等映射了低 1GB，而 QEMU 的 LFB 在 `0xFD000000`（约 3.95GB）。
不动页表，写第一个像素就是 #PF。`kernel/paging.c` 末尾追加：

```c
int paging_map_2mb_range(uint64_t phys, uint64_t bytes);
```

做法跟 Linux 的 `ioremap()` 一个思路：

* 按 2MB 粒度算 `PML4[i3]` / `PDPT[i2]` / `PD[i1]`
* 缺 PDPT 就填 `PDPT[idx]` 指向一张新页目录，缺页目录就从 `.bss` 里的
  `pd_pool[8][512]` 静态池拿一张（内核镜像在 1MB 处、恒等映射着，所以
  `VA == PA`，指针能直接当物理地址填进页表）
* 每一项填 `addr | PRESENT | WRITABLE | HUGE`，写完 `invlpg` 刷 TLB

为什么可以偷懒用静态池：这一步只需要映射一两块设备内存，用不着通用 `mmap`
（要拆页、要引用计数、要找 VMA）。等以后要做得像 Linux 的 `ioremap` / `vmalloc`，
再换成从页帧分配器拿页表。

#### 5) 输出后端切换：只改两个原语

`drivers/vga.c` 里所有输出最后都落到 `vga_clear` 和 `vga_putchar` 这两个函数
（`vga_print` / `vga_println` 只是循环调 `vga_putchar`）。所以 M25 在这两个函数开头各加
一个转发，所有调用方一个字都不用改：

```c
void vga_clear(enum vga_color fg, enum vga_color bg)
{
    if (fb_active()) { fb_clear(fg, bg); return; }   /* [ADD] M25 */
    ...
}

void vga_putchar(char c, enum vga_color fg, enum vga_color bg)
{
    if (fb_active()) { fb_putchar(c, fg, bg); return; }  /* [ADD] M25 */
    ...
}
```

颜色也要转一道：文本模式是 4 位调色板索引，图形模式要 24 位 RGB，
`fb.c` 里有一张 16 项的 VGA→RGB 表（黑 0x000000、浅灰 0xAAAAAA、亮绿 0x55FF55 ……），
观感跟原来一致。

滚屏也自己实现：把 `第 1 行..最后一行` 整体往上搬 16 个像素行（`memmove` 式逐字节搬），
最后一行用背景色填满。

#### 6) `videomode`：屏幕几何在哪看

```
[zh@zh_OS ~]$ videomode
framebuffer 1280x800x32  pitch 5120
text grid 160x50 cells (8x16 font)
```

* `pitch = 宽 × 色深/8`，反映"一行占多少字节"，是画像素时真正的跨距
* `160x50` 是算出来的：1280/8 = 160 列，800/16 = 50 行

这一步的意义：同一份内核代码，换分辨率后行列自动变。以前写死 80×25 的地方
（比如 `parse_vga.py` 那种读 `0xB8000` 的思路）在图形模式下全部失效。

#### 7) `res`：运行时改分辨率

长模式下已经调不到 `int 10h`（BIOS 中断只在实模式有），GRUB 也只在启动那一刻定模式。
运行中要换，只能直接跟显卡说话。QEMU / Bochs 的 VGA 提供一套 Bochs dispi 寄存器：

| 端口 | 作用 |
| --- | --- |
| `0x1CE` | 索引 |
| `0x1CF` | 数据 |

```
0x0 ID      读回来必须是 0xB0C0..0xB0C5，否则不是这套接口，直接失败
0x1 XRES    宽
0x2 YRES    高
0x3 BPP     色深
0x4 ENABLE  0x01 开启 | 0x40 用线性帧缓冲 -> 写 0x41
```

顺序是先 `ENABLE=0` 关掉，再写三个参数，最后 `ENABLE=0x41` 开回来。改完立刻按新宽度
重算 `pitch`、列、行，清屏，然后把几何重报一遍。

```
[zh@zh_OS ~]$ res 1024x768
framebuffer 1024x768x32  pitch 4096
text grid 128x48 cells (8x16 font)
[zh@zh_OS ~]$ res 800x600 24
framebuffer 800x600x24  pitch 2400
text grid 100x37 cells (8x16 font)
```

> 分隔符别敲错：命令里宽高之间用字母 `x`（`res 1024x768`），`*` 也认（`res 1024*768`）。
> 文档正文里写的 `1280×800` 那个 `×` 只是排版用的乘号，键盘上打不出来、命令也不认，
> 照着正文敲 `×` 会得到 `res: expected <width>x<height>  (x or *)`。

真机上会怎样：读不到 `0xB0Cx` 就直接红字 `res: the video device refused that mode`，
不写端口。真机换模式要靠 VBE BIOS 调用或者 GPU 自己的驱动，那是一条更长的路
（Linux 走的是 `drm` 那一套），这一步先把"内核能按任意分辨率排版"这件事做通。

换模式不再清屏（M26 之后）：内核多了整整一层字符缓冲，`res` 会把旧屏幕的
最后几行搬到新屏幕底部、按新几何重绘，见下一节。早期版本是直接清屏的。
Linux 的 fbcon 换模式后能重绘，是因为它留着 scrollback（`vc` 层），我们还没有。

#### 8) 验收

```
bash build/qemu_verify_m25.sh
```

一个 QEMU 实例，登录后依次：

| 屏 | 动作 | screendump 尺寸 | 屏上文字 |
| --- | --- | --- | --- |
| 1 | `videomode`（GRUB auto 给的档） | 1280×800 | `framebuffer 1280x800x32  pitch 5120` / `160x50` |
| 2 | `res 1024x768` | 1024×768 | `pitch 4096` / `128x48` |
| 3 | `res 800x600` | 800×600 | `pitch 3200`（32bpp）/ `100x37` |
| 4 | 再 `videomode` 复核 | 800×600 | 仍是 800×600 |

判据不是"看起来变了"，而是PPM 的宽高：`screendump` 出来多大，就说明显卡真的换了模式。

#### 9) 两个内核：文本模式留一条退路

这里有个坑必须写清楚：GRUB 只要在 Multiboot2 头里看到帧缓冲请求标签（type = 5），
就一定会给图形模式，连 `set gfxpayload=text` 也压不住。也就是说，加了标签之后，
内核就再也回不到 `0xB8000` 那套文本模式了 ， 而 M2..M24 的所有验收脚本都是读
`0xB8000` 抓屏（`build/parse_vga.py`），一进图形模式全变成空白屏。

解决办法：同一份源码编出两个内核，只差 boot 那一个 `.o`。

| 产物 | 编法 | GRUB 给什么 | 谁在用 |
| --- | --- | --- | --- |
| `build/zh_OS.elf` | `nasm -f elf64 boot/boot.asm` | 文本模式 80×25 | 历史留档：M2..M24 那批读 `0xB8000` 的验收脚本 |
| `build/zh_OS_fb.elf` | `nasm -f elf64 -DFB_REQUEST boot/boot.asm` | 图形模式 + fb 标签 | **唯一菜单项**，进 ISO 的就是它 |

`boot.asm` 里只加了一层条件汇编：

```asm
%ifdef FB_REQUEST
align 8
    dw 5 / dw 0 / dd 20 / dd 0 / dd 0 / dd 0
%endif
```

`build.sh` 的 `link_kernel()` 会先把 `boot_fb.o` 单独编出来，再把 `OBJECTS` 里的
`build/boot/boot.o` 换成它、其余目标文件原封不动地链第二遍。

> **M41 起菜单只剩一项。** 以前是"文本一项 + 图形一项（+ 两个固定分辨率变体）"，
> 用户明确要求"功能别东一个西一个"，所以 ISO 里只放 `zh_OS_fb.elf`，菜单只有
> `zh_OS 1.0 (x86_64)` 这一条：分辨率由固件自动挑，字号交给 `fontscale`。
> 文本内核还在编（`build/zh_OS.elf`），但不再进 ISO、也不占菜单项；哪天要重跑
> M2..M24 的老脚本，手工把它拷进 ISO 的 `/boot` 再补一条 cfg 即可。

（顺带一个时序细节：`set timeout=3`。验收脚本是 `sleep 4` 之后开始发 `sendkey`，
而 GRUB 菜单收到任何按键都会停住倒计时，所以超时时间不能拖到 4 秒以后，
否则脚本的第一下按键就把菜单按停了，永远进不去系统。现在只有一项，脚本连方向键都不用发。）

#### 11) 整屏字符缓冲：换分辨率不再丢屏（M26）

M25 的第一版是"算出像素就直接往帧缓冲写"。这在换模式时会露馅：模式一变，旧显存的
内容全部作废，能写的地方只剩新的一块，于是 `res` 只能清屏 ， 屏幕上说过的话全丢了。

真实的内核不是这样。Linux 的 `fbcon` 下面还有一层 `vc`（virtual console），存的是
字符，不是像素；模式一变，`vc` 原样留着，`fbcon` 按新的行列重新算一遍坐标再画一遍。
M26 补的就是这一层。

数据结构（`drivers/fb.c`）：

```c
#define FB_BUF_COLS 320u        /* 2560x1600 的 8x16 网格正好这么密 */
#define FB_BUF_ROWS 100u

struct fb_cell {                /* 4 字节/格，100*320*4 = 128KB，放 .bss */
    uint8_t ch;                 /* 字符（ = 空白格） */
    uint8_t fg, bg;             /* 存调色板号 0..15，不存 RGB：省空间，换色也不会失真 */
    uint8_t pad;
};
static struct fb_cell g_buf[FB_BUF_ROWS][FB_BUF_COLS];
static uint32_t g_used_rows;    /* 真正用到过几行（= 光标行 + 1） */
```

四个动作：

| 函数 | 作用 |
| --- | --- |
| `buf_put()` | 记账：往缓冲的一个格子里写 字符 + 前后景 |
| `draw_cell()` | 落像素：按缓冲里那一格画 8×16 点阵（全系统唯一真正画字的地方） |
| `fb_redraw()` | 整屏按缓冲重画（换模式后靠它把内容接回来） |
| `buf_clear()` | 清缓冲（`fb_clear` 里和显存一起清） |

`fb_putchar` 现在只剩"改光标 + `buf_put` + `draw_cell`"，滚屏也同步把缓冲整体上移一行、
末行补空格 ， 缓冲和显存永远是一致的，不会出现"字画了但缓冲里没有"。

换模式时怎么接回来（`fb_set_mode` 末尾）：

```c
keep = min(old_used_rows, 新行数, FB_BUF_ROWS);   /* 只搬真正用过的行 */
旧行 [old_used - keep, old_used)  ->  新行 [新行数 - keep, 新行数)
fb_redraw();
g_cy = 新行数 - 1;                                /* 光标贴底，接着往下滚 */
```

两个细节是有意这么定的：

1. 底部对齐，不是顶部对齐。历史留在屏幕下方、光标跟着贴到底部，
   这样"越新的内容越靠下"这条终端直觉不会被打断；屏幕变高时多出来的空间留在上方。
2. 只搬 used_rows。要是按"整个旧屏幕"搬，一堆空白行也会被搬过去 ，
   结果历史被顶到最上面、光标在屏幕最底下，中间留一大条空白（第一版就是这么错的，
   截图一眼就能看出来）。

实测（`bash build/qemu_verify_m25.sh`，脚本里已经去掉了 `clear`）：

```
1280x800  videomode                       <- 登录横幅 + 第一条 videomode
1280x800  res 1024x768                    <- 换档：旧内容整屏保留，底部对齐
1024x768  videomode -> pitch 4096 / 128x48   <- 新输出接在历史下面
800x600   res 800x600                     <- 再换一次，前面的历史仍然在
```

截图 `build/m25_verify/m25_2_1024.png` 里能同时看到 1280x800 时打的 `pitch 5120 / 160x50`
和换档后打的 `pitch 4096 / 128x48` ， 这就是"M26 之前根本做不到"的那件事。

还没做的：缓冲只有"可见的一屏"，没有滚出去的 scrollback（向上翻页要另存环形缓冲，
像 Linux 的 `vc_scrollback`）；也没有多个虚拟终端（Ctrl+Alt+F1/F2 切换）。

#### 12) 已知的坑

1. GRUB 的 `gfxpayload` 和帧缓冲标签会打架。标签里写死宽高，菜单里的
   `set gfxpayload=...` 就完全不起作用；标签写 0 又会让 GRUB 一律用"auto"（QEMU 下是
   1280×800）。所以"启动时选分辨率"这条路先放弃，改成 kernel 里用 dispi 换，
   这也更接近真实内核的行为（模式由驱动设，不由 bootloader 定死）。注意：只要标签在，
   `gfxpayload=text` 就压不住，所以才要编两个内核（见上一节）。
2. QEMU 的显卡被 GRUB 认成 Cirrus 时只能出 800×600×24。`insmod all_video` 会先加载
   Cirrus 驱动，它的模式表很窄；改用 `insmod vbe` 才能拿到大分辨率。
3. 换模式瞬间显示管线还在按旧跨距扫，立刻清屏会留一条上一屏的残影。先空转几十毫秒
   （`pause` 8M 次），再 `ENABLE` 关一次开一次逼它整屏重扫，最后连清两遍。
4. `outw` 的内联汇编约束要用 `"d"(port)`。用 `"Nd"` 时 GCC 可能给出内存操作数，
   `Error: operand type mismatch for 'out'`。

> 另外还有一个只在 QEMU 截图里看得到的现象：换模式后立刻 `screendump`，最上面会留
> 一条上一屏被裁掉一半的旧提示行（约 8 个像素的竖向上移）。内核报的几何数值、以及 PPM
> 的宽高都是对的，属于 QEMU 在 mode switch 瞬间对显示层的复制残留；真机上看不到。
> 留在这里是为了以后别人截图时不会以为内核算错了行列。
### 1920×1080 panic：帧缓冲没映射到那么远 M27（已修复）

这是 `res` 上线后第一个真机反馈：VirtualBox 里敲 `res 1920X1080`，直接

```
KERNEL PANIC: Page Fault (#PF)
error code = 0x0000000000000002
cr2        = 0x00000000E0201C00
rip        = 0x000000000010B7A8
```

#### 1) 先把 error code 读对

`0x2` 拆开看：bit0 `P=0`（页不在）、bit1 `W/R=1`（写）、bit2 `U/S=0`（内核态）。
也就是内核写了一个没映射的地址。`cr2` 是被访问的线性地址：`0xE0201C00`。

对比一下：VirtualBox 的 VBE LFB 基址通常在 `0xE0000000`，QEMU 是 `0xFD000000`。
`cr2 - 0xE0000000 = 0x201C00` ≈ 2.1MB 偏移，正好落在"已经画了一部分、然后越界"的位置。
`rip` 用 `bash build/sym.sh 0x10B7A8` 查出来在 `fb.c` 的写像素路径里。

#### 2) 根因：页表是按启动那一档建的

`fb_init()` 里只映射 GRUB 给的那一档：

```c
paging_map_2mb_range((uint64_t)g_phys, (uint64_t)g_pitch * g_h);
```

1280×800×32 → `5120 * 800 = 4,096,000` 字节，向上取整到 2MB 大页就是 6MB。

而 `res 1920X1080` 后需要 `1920*4*1080 = 8,294,400` 字节 ≈ 8.3MB，
也就是 2MB 大页要 5~6 张才够。`fb_set_mode()` 里只改了 `g_w/g_h/g_pitch` 就直接 `fb_redraw()`，
写到第 6MB 之后就 #PF，这不是显卡不支持，是内核自己没给那段显存建页表。

顺带说明为什么 VirtualBox 崩而 QEMU 没被发现：QEMU 也崩（我按同样流程复现到了
一模一样的 `error code=0x2 / rip=0x10B7D8`），只是之前的验收只跑了 1024×768 和 800×600，
那两档都比 6MB 小，永远踩不到这条线。

#### 3) 修法：换模式之前先把新尺寸映射好

`drivers/fb.c` 的 `fb_set_mode()`，在写 dispi 寄存器之前加一段：

```c
/* [ADD] M27：先把新尺寸要用的帧缓冲映射出来，再切模式。 */
if (!paging_map_2mb_range((uint64_t)g_phys,
                          (uint64_t)w * (uint64_t)(bpp / 8u) * (uint64_t)h)) {
    return 0;   /* 映射不出来就别切，宁可红字报错也不 panic */
}
```

两个关键点：

- 先映射后切模式。顺序反了没意义：模式切完显示端就开始按新跨距扫，
  只要新范围里有一段没映射，第一次 `fill_all` 就死。
- 可以反复调用。`paging_map_2mb_range()` 对已经存在的 PDPT/PD 是复用的，
  已经映射过的 2MB 页只是把同一项重写一遍，不会重复吃 `pd_pool`。
  所以 `1600×900 → 1920×1080 → 800×600 → 1280×800` 这样来回换都安全。

失败时返回 0，`cmd_res` 会打红字 `res: the video device refused that mode`，内核继续跑。

#### 4) 顺手修掉第二个毛病：换档后历史被压到屏幕最底下

修完 panic 第一次跑 1920×1080，屏是活的，但很难看：16 行历史被"底部对齐"搬到 67 行屏幕的最后，
中间空出 40 多行黑屏，光标吊在最底下。M26 的底部对齐是按"历史总是快满屏"设计的，
1080p 下不成立。

改成按装不装得下决定：

```c
keep = old_used < g_rows ? old_used : g_rows;
/* dst_row = i2 ， 历史贴顶部 */
...
g_used_rows = (keep < g_rows) ? keep : g_rows;
g_cy        = (keep < g_rows) ? keep : (g_rows - 1u);
```

- 历史够多（`keep == g_rows`）：搬最后 `g_rows` 行，屏满，和 M26 完全一致，1024→800 的验收不变；
- 历史装得下：贴顶部，光标紧跟历史最后一行，下面留白，这才像终端。

顺带把新屏"多出来的列"和"历史下面的空行"一起刷成空格，否则右侧会残留旧屏的像素。

#### 5) 验收

`build/_hd.sh`（QEMU `-vga std`，图形菜单项，登录后 `res 1920*1080`）：

```
m27_fix2 -> 1920 1080
```

截图 `build/m25_verify/m27_fix2.png` 上：

```
[zh@zh_OS ~]$ videomode
framebuffer 1280x800x32  pitch 5120
text grid   160x50 cells (8x16 font)
[zh@zh_OS ~]$ res 1920*1080
framebuffer 1920x1080x32  pitch 7680
text grid   240x67 cells (8x16 font)
```

没有 panic，历史完整留在屏幕上，提示符紧跟其后。修复前的对比图是
`build/m25_verify/m27_1080x.png`（同一处 #PF），留档用。

> 注意：QEMU 的 `sendkey` 送不出大写 `X`（键名表里没有），所以脚本里一律用 `res 1920*1080`。
> 真键盘上 `1920X1080`、`1920x1080`、`1920*1080` 三种都能过，解析器这三种分隔符都收。

#### 6) 这个坑的通用教训

凡是"运行时变大"的资源，页表都要跟着长：帧缓冲、用户栈、`brk` 堆、mmap 区域。
内核里没有缺页中断兜底的时候，唯一正确的做法就是"先建映射、再动指针"。
`fb_set_mode()` 现在就是这个顺序，`paging_map_2mb_range()` 也已经是幂等的。

### 大文件：二级/三级间接块 M28（已实现）

M22 让内核能写出超过 12KB 的文件，但只给 `i_block[12]` 建了一个指针块，
上限 `block_size * (12 + block_size/4)` ， bs=1024 时 268KB。
M28 把 ext2 的整棵指针树补齐，单文件上限变成约 16GB。

#### 1) 指针树的形状

```
i_block[0..11]   直接块                       12 个
i_block[12]      指针块 -> 数据块            256 个（一级间接）
i_block[13]      指针块 -> 指针块 -> 数据块   65536 个（二级间接）
i_block[14]      三层指针 -> 数据块           16777216 个（三级间接）
```

`bs=1024` 时一个指针块有 `1024/4 = 256` 个 u32 槽位，每层乘 256。
这就是 Linux `ext2_get_block()` 里 `add_branch()` 干的事：要给第 n 个逻辑块
找位置，先看路径上哪一层还没建，缺哪层补哪层。

#### 2) 写路径：`ext2_map_add()`

```
static int ext2_map_add(uint8_t *raw, uint32_t lb,   /* 逻辑块号 */
                        uint32_t *out_phys,          /* 拿到的物理块 */
                        uint32_t *out_ptrs, ...)     /* 新分配了几个指针块 */
```

- 逻辑块号先减 12、再减 256、再减 65536，落在哪一档就走哪一层；
- 每层的指针块都是 `alloc_block()` 拿的，拿完立刻清零点写下去（`map_alloc_ptr_block`）；
- 槽位写进指针块后马上写回盘，再返回数据块号 ， 顺序是"先指针、后数据"。
  中途掉电最多留下一个指向全零块的指针，`fsck` 只会说"块没用满"，
  不会说"指针指到没分配的块"。

配套的 `ext2_create_stream()` 换了写法：不再要求调用方把整份数据塞进内存。
每写一个数据块回调一次 `gen(off, buf, n, ctx)` 现生成内容 ， 2MB 文件
只占 4KB 左右的缓冲，16MB 的测试盘才装得下 2MB 文件。

失败要还账：`ext2_map_add()` 之后的任何一步出错（盘满 / I/O 错），
`map_rollback()` 会把已经分配的直接块、三层指针树、inode 全部释放掉。
不回滚就会在盘上留下"位图标着已用、没有 inode 引用"的块，
正是 `e2fsck` 报 `Block bitmap differences: -(…)` 的来源 ，
第一版验收时就是这么被 fsck 抓到的。

#### 3) 读路径：从"只认两层"到"有几层认几层"

M19 的 `copy_from_pointer_block(ptr, level, …)` 里写死了 `level == 2` 才递归，
本质是个两层特例。M28 改成：

```
if (level > 1u) {                       /* 有几层就往下走几层 */
    written = copy_from_pointer_block(child, level - 1u, buf, cap, written);
    continue;
}
```

并在 `ext2_read()` 末尾补上 `f.block[14]` 那一档（`level=3`）。

但 `ext2_read()` 只能从 0 读、`ext2cat` 又只缓冲 32KB，验证不了 2MB 文件的
尾巴。所以加了按偏移读的一对函数：

```
map_lookup(f, lb)       逻辑块 -> 物理块，纯查表不分配（≈ Linux ext2_bmap）
ext2_read_at(path, off, buf, maxlen, &got)   从任意偏移读
```

命令 `ext2tail <path> [bytes]` 就是它们的入口：算 `off = size - n`，
只把那几块读进来打印，2MB 文件也不用整份装内存。

#### 4) 释放：`free_ptr_tree` 每层一块缓冲（这一步踩了坑）

M23 的 `free_ptr_tree()` 是递归的，但所有层共用 `g_freebuf`。
一级间接（只有一层递归）看不出问题；二级间接里内层递归会把外层的
指针数组覆盖掉，外层再往下走拿到的就是垃圾块号，`free_block()`
一查位图就报错 ， 现象是 `ext2rm /big1m.txt` 直接红字
`ext2rm: I/O error`，而且目录项已经摘了、块也放了一半，盘处于半坏状态。

修法是给三层各配一块缓冲（`g_free_lv1/lv2/lv3` + `free_buf_for(level)`）。
递归深度最多 3，所以 3 块就够，不用动态分配。

#### 5) 新命令

```
ext2big  <path> [KB]     生成一个 KB 大小的文件（默认 1024，上限 4096）
ext2tail <path> [bytes]  读文件最后 N 字节（默认 128，上限 512）
```

`ext2big` 的内容是每 64 字节一行、行首带序号的正文，末尾 18 字节固定写
`END-OF-HUGE-WRITE!` ， 这一串必然落在 268KB 之后，只有二级间接块
写对了才读得到。命令还会打印这次用到了哪几层：

```
wrote /big2m.txt  inode 19  2097152 bytes, 2048 data blocks, 9 pointer block(s)
  indirect: i_block[12]=#1663  i_block[13]=#1920  i_block[14]=#0
```

#### 6) 验收

```
ext2big /big1m.txt 1024
  wrote /big1m.txt  inode 18  1048576 bytes, 1024 data blocks, 5 pointer block(s)
  indirect: i_block[12]=#634  i_block[13]=#891  i_block[14]=#0
ext2big /big2m.txt 2048
  wrote /big2m.txt  inode 19  2097152 bytes, 2048 data blocks, 9 pointer block(s)
  indirect: i_block[12]=#1663  i_block[13]=#1920  i_block[14]=#0
ext2tail /cat2m.txt 200
  ext2tail: /cat2m.txt (size 2097152, from offset 2096952)
  ... 行尾 ...END-OF-HUGE-WRITE!
ext2rm /big1m.txt
  removed /big1m.txt  inode 18  1029 blocks freed        (1024 数据 + 5 指针)
```

宿主侧（WSL）：

```
debugfs -R "stat /big2m.txt"
  Size: 2097152   Blockcount: 4114
  BLOCKS: (0-11):1651-1662, (IND):1663, (12-267):1664-1919, (DIND):1920,
          (IND):1921, (268-523):1922-2177, ...                  <- DIND 就是 i_block[13]
  TOTAL: 2057
e2fsck -fn  ->  18/4096 files, 3258/16384 blocks，五个 Pass 全过、0 错误
```

`Blockcount 4114 = (2048 数据 + 9 指针) * 2`（按 512 字节扇区算），
和命令打印的 `2048 data blocks, 9 pointer block(s)` 对得上。
删掉 1MB 文件之后盘回到 3258 块、`big1m` 的 inode 也没了 ，
"放掉 1029 块且 fsck 干净"是递归释放写对了的最硬判据。

#### 7) 已知限制

- 三级间接块未实测：要文件超过 64MB 才会走到 `i_block[14]`，
  16MB 测试盘装不下；加上 ATA PIO 逐扇区写，2MB 就要一分半，
  64MB 在可接受时间内跑不完。代码三条路径都在，但只有二级间接有实测数据。
- 没有块组均衡：`alloc_block(0, …)` 永远从第 0 组找空块，
  大文件会集中在一处；Linux 用 `ext2_new_block` 的 goal 参数做就近分配。
- `ext2big` 上限 4096KB：这是命令自己的参数限制，不是文件系统限制。

### UEFI 双启动 + 更大的帧缓冲 M29（已实现）

真机（RedmiBook 14 2026）只有 UEFI，没有 BIOS 兼容层。M29 把 ISO 做成
BIOS + UEFI 双启动，同时把控制台能吃的分辨率上限抬到真机那块屏。

#### 1) 一张 ISO 两个 El Torito 入口

`build.sh` 的 `build_iso()` 不再交给 `grub-mkrescue`，改成手工拼：

- BIOS 侧：把 `/usr/lib/grub/i386-pc` 的 `*.mod`、`*.lst`、`eltorito.img`
  拷进 `iso/boot/grub/i386-pc/`，再让 `xorriso -as mkisofs` 以
  `-b boot/grub/i386-pc/eltorito.img` 建第一个启动入口，
  `--grub2-mbr .../boot_hybrid.img` 带上混合 MBR；
- UEFI 侧：`-eltorito-alt-boot -e EFI/efi.img` 是第二个入口，
  `efi.img` 是一个 8MB 的 FAT 镜像（`dd` + `mformat -M 512` + `mmd`
  + `mcopy`），里面只有 `EFI/BOOT/BOOTX64.EFI`；
- 最后 `-isohybrid-gpt-basdat` 让同一个 ISO 也能直接写进 U 盘。

`BOOTX64.EFI` 由 `grub-mkstandalone` 生成（`-O x86_64-efi`），并把两个内核
ELF 一起塞进 GRUB 的 memdisk：

```
grub-mkstandalone -d build/grub-efi -O x86_64-efi   --modules="multiboot2 normal iso9660 part_msdos part_gpt video all_video gfxterm boot"   -o build/BOOTX64.EFI   boot/grub/grub.cfg=<efi_cfg> boot/zh_OS.elf=<...> boot/zh_OS_fb.elf=<...>
```

#### 2) 踩到的坑：UEFI 下找不到内核

第一版没塞 memdisk，EFI GRUB 起来后报：

```
error: file '/boot/zh_OS_fb.elf' not found.
```

原因是 UEFI 固件把 ISO 交给 GRUB 后，EFI 侧的 `iso9660` 驱动没能枚举到
光驱（BIOS 侧同一个 ISO 正常）。把内核放进 memdisk，再 `set root=(memdisk)`
就与光驱枚举彻底解耦：GRUB 从内存里读 ELF，`multiboot2` 直接加载。

#### 3) 控制台容量抬到 480×160，模式上限 3840×2160

真机是 2880×1800，按 8×16 点阵算是 360×112 字符 ， 老缓冲（320×100）装不下。
`FB_BUF_COLS/ROWS` 提到 480×160，`fb_set_mode()` 的上限从 2560×1600
提到 3840×2160。缓冲变大后 `fb.c` 里的历史滚动逻辑不用改，只是整屏重绘
的代价变高了一点。

验证：`build/qemu_m29.sh` 同一张 ISO 跑两遍 ， BIOS 侧到 1280×800 登录界面，
UEFI 侧（`OVMF_CODE_4M.fd` + `OVMF_VARS_4M.fd`）到 800×600 登录界面。
OVMF 起得慢，菜单要等 6～14 秒才出现。

### PCI 枚举 M30（已实现）

要在真机上碰硬盘，第一步是找到存储控制器 ， 而 SATA 控制器的位置只能从
PCI 配置空间问出来。M30 新增 `drivers/pci.c`：

- 只走 0xCF8/0xCFC 这对端口（`bus<<16 | slot<<11 | func<<8 | off`），
  不依赖 ACPI 的 MMCONFIG；
- `pci_scan()` 扫 bus0 的 32 个 slot，`header_type` bit7 置位的设备
  再展开 func1..7；
- `pci_find_class(cls, sub, &dev)` 按类找设备，`pci_bar_mmio(dev, i)`
  取第 i 个 BAR 的 MMIO 基址（跳过 IO BAR，64 位 BAR 取低 32 位）；
- `pci_enable_mem_busmaster()` 置命令寄存器 bit0/1/2（IO + Memory + Bus Master），
  少了 Bus Master 位，DMA 一条都发不出去。

`pci` 命令输出这台机器上的 7 个设备，其中

```
0:4.0 8086:2922 class 01/06  [AHCI]
```

就是 QEMU 的 ich9-ahci；真机上对应的是 Intel 的 SATA 控制器。

### AHCI：让内核真的读写 SATA 盘 M31（已实现）

这是"能在自己电脑上用盘"的核心一步。`drivers/ahci.c` 做的事按顺序是：

1. `pci_find_class(0x01, 0x06)` 找控制器，`pci_bar_mmio(dev, 5)` 取 ABAR；
2. ABAR 一般在 3GB 以上，低 1GB 的恒等映射盖不到，先
   `paging_map_2mb_range(bar & ~0xFFF, 0x200000)` 把它映进来
   （注意这个函数成功返回 1、失败返回 0，跟常见约定相反）；
3. `GHC.AE` 置位，逐端口看 `PI` 位图、`PxSIG == 0x00000101`、`PxSSTS.DET == 3`；
4. 起端口：先清 `ST` 和 `FRE` 再等 `CR` 归零 ， `FRE=1` 时写 `PxCLB`/`PxFB`
   会被控制器直接丢弃；复位后还要等 `SSTS.DET` 回到 3，否则命令会被设备丢掉；
5. 命令表 / FIS / PRDT 全部用静态数组（1024 / 256 / 128 对齐），
   靠恒等映射把虚拟地址当物理地址填给控制器；
6. 发命令（CFIS 的 0x27/0x80，命令码 0x25 读 / 0x35 写，LBA 48 位，count=1），
   命令头 DW0 = `CFL 5 | W | PRDTL 1`，DW2 = 命令表物理地址，然后置 `PxCI` 轮询清零，
   最后看 `PxTFD` 的 `ERR/DF`。

#### 踩到的坑（都是"看起来成功，数据是 0"）

| 现象 | 根因 |
| --- | --- |
| `ahci: no SATA controller`，ABAR 一直是 0 | `paging_map_2mb_range()` 成功返回 1，代码按"非 0 即失败"判，把成功当失败 |
| 命令链路全绿（`IS=0x1`、`TFD=0x50`、`CI=0`）但数据全 0 | PRDT 的 DBC 写到了偏移 8；AHCI 1.3 里偏移 8 是保留，DBC 在偏移 12，控制器读到 DBC=0 就只搬 1 个字节 |
| `PxCLB/PxFB` 回读是自己写的值，但 FIS 区始终是 0 | 改这两个寄存器时 `PxCMD.FRE` 必须为 0，只清 `ST` 不够 |

`ata.c` 里 `ata_read_sector` / `ata_write_sector` / `ata_disk_present`
都加了 `ahci_ready()` 前置分支，于是 `ext2mount` / `ext2ls` / `ext2create`
在 SATA 盘上不需要改一行代码就能用。

验证（`build/qemu_m31.sh`，`-device ich9-ahci` + `ide-hd` 挂一块 ext2 镜像）：

```
ahci: ABAR 0xfebf1000  CAP 0xc0141f05  PI 0x0000003f
  active port 0  signature 0x00000101
  lba2 head = 00 10 00 00  magic 0xef53  (ext2 OK)
ext2 mounted from the primary IDE disk
```

写路径用 `build/qemu_m31write.sh` 验：内核里 `ext2create /ahciw.txt hi-from-ahci`
之后，宿主 `e2fsck -fn` 干净、`debugfs -R "stat /ahciw.txt"` 能看到 inode 18、
size 11 ， 说明写是真的落到镜像上了。

### NVMe：PCIe SSD M32（已实现）

AHCI 只覆盖 SATA。现在笔记本上的 SSD 基本都是 NVMe，所以 M32 补上这条路。
`drivers/nvme.c` 与 AHCI 是两种完全不同的模型：

| | AHCI | NVMe |
| --- | --- | --- |
| 触发方式 | 写 `PxCI` 中的一个位 | 往 SQ 门铃写新的 tail |
| 命令形状 | 命令表 + FIS + PRDT | 64 字节的队列项 |
| 完成方式 | 轮询 `PxCI` 清零 | 完成项里 16 字节，靠 phase 位判新 |
| 数据地址 | PRDT 项 | 命令里的 PRP1（可挂 PRP list） |

实现步骤：

1. `pci_find_class(0x01, 0x08)` 找控制器，`pci_bar_mmio64(&dev, 0)` 取 BAR0
   ， 新增的 64 位版本，因为 NVMe 的寄存器组常常被固件放到 4GB 以上；
2. BAR0 同样先 `paging_map_2mb_range(bar & ~0xFFF, 0x200000)`；
3. 关 `CC.EN` 等 `CSTS.RDY` 归零，写 `AQA`/`ASQ`/`ACQ`，再开
   `CC.EN | IOSQES(6) | IOCQES(4)`，等 `CSTS.RDY == 1`；
4. `Identify Controller`（拿型号字符串）→ `Identify Namespace List`（拿 NSID）
   → `Identify Namespace`（拿 `NSZE` 与 `LBAF[].LBADS`，即块大小与容量）；
5. 建一对 I/O 队列（`Create I/O CQ` 然后 `Create I/O SQ`，各 8 项）。

读 / 写各是一条 I/O 命令：`Read(0x02)` / `Write(0x01)`，`CDW10-11` 是 64 位 SLBA，
`CDW12` 的 NLB=0 表示 1 块，数据地址在 `DW6`（PRP1）。数据先落到内部的 512 字节
对齐缓冲，再 memcpy 给调用方 ， 省掉"缓冲区跨 4KB 页要挂 PRP2"的麻烦。

#### 踩到的坑：PRP1 写在了 DW12

和 AHCI 那次 DBC 偏移错一模一样：字段位置记错，控制器就按 0 处理。
NVMe 的命令头里 `DW0` 是 opcode/CID、`DW1` 是 NSID、`DW4-5` 是 MPTR，
`DW6` 才是 PRP1，`DW10` 往后才是命令专属字段。第一版把 PRP1 写到 `DW12`：

- `Identify` 返回 status 0（"成功"），缓冲区却全是 0；
- `Create SQ` 的 `addr` 在 QEMU trace 里是 `0x0`；
- I/O 读 LBA2 失败。

把 PRP1 改到偏移 24（DW6）之后立刻正常。教训与 M31 相同：这类寄存器/结构体
布局错误不会报错，只会静默地"成功但没数据"。

#### 验证

```
nvme: BAR0 0xfebb0000  VS 0x00010400
  model QEMU NVMe Ctrl
  nsid 1  block 512  sectors(512) 32768
  lba2 head = 0x00 0x10 0x00 0x00  magic 0xef53  (ext2 OK)
ext2 mounted from the primary IDE disk
```

`pci` 里对应 `0:4.0 1b36:0010 class 01/08 [NVME]`；`ext2mount` / `ext2ls /` 直接可用。
写路径用 `build/qemu_m32write.sh` 验：内核里 `ext2create /nvme1.txt hinvme` 之后，
宿主 `e2fsck -fn` 干净（17→18 files），`debugfs -R "stat /nvme1.txt"` 看到 inode 18、
size 7。

### USB 键盘：xHCI + HID（M33，已实现）

这是"能不能上真机"的最后一块硬骨头：笔记本没有 PS/2，登录界面要能打字就必须
自己驱动 xHCI 控制器、枚举 HID 键盘。`drivers/xhci.c` 的做法是一条最短路径：

```
PCI 0x0C/0x03 -> BAR0 -> 映射 2MB -> 停控制器 -> 复位
  -> CONFIG / DCBAAP / CRCR -> 事件环 + ERST -> RS=1
  -> 端口复位 -> Enable Slot -> Address Device(EP0)
  -> 读设备/配置/字符串/端点描述符 -> SET_CONFIGURATION -> SET_PROTOCOL(boot)
  -> Configure Endpoint(中断 IN) -> 常驻 4 个 IN 传输
```

报告处理后接到已有的键盘抽象：`keyboard_feed_char()` / `keyboard_feed_special()`，
所以登录、行编辑、方向键翻历史全都照旧工作，PS/2 那条路也没动。

#### 踩到的坑（每个都是"不报错、只是不工作"）

1. runtime 区不是从 +0x00 开始。第一个 interrupter 寄存器组在 `RTSOFF + 0x20`：
   `+0x00` 是 MFINDEX，`IMAN` 在 `+0x20`，`ERSTSZ` 在 `+0x28`，`ERSTBA` 在 `+0x30`，
   `ERDP` 在 `+0x38`。按 +0x00 写会把 `ERSTSZ` 写进 MFINDEX，事件环永远不登记，
   所有命令超时（`err=07`）。
2. Address Device 之前必须先 Enable Slot（命令 type 9），slot id 取命令完成
   事件的 `DW3[31:24]`；`DCBAA[slot]` 也要等拿到 slot 之后再填。否则控制器回
   `CC_SLOT_NOT_ENABLED_ERROR`。
3. Endpoint Context 的字段布局：`EP Type` 在 `DW1` 的 bits 5:3（3 位编码，
   Control=4、Interrupt IN=7），`CErr` 在 `bits 2:1`，`MaxPacketSize` 在
   `DW4 bits 31:16`（低 16 位是 Average TRB Length），`Interval` 在 `DW0 bits 23:16`。
   第一版把 `EP Type` 写成 `7 << 18`、MPS 放进 DW4 低位，控制器直接判
   `unimplemented endpoint type (0x0)`。
4. Link TRB 的 cycle 位不能事后改写。环末的 Link 带 `TC=1`，控制器跳到环首
   时会自己翻转 cycle；软件绕回时只翻自己的 cycle、绝不去改 Link。改早了（控制器
   正读到一半）就会"敲十几个键之后整条通路彻底静默"。
5. 多个 IN 传输别共用一块报告缓冲。3 个传输共用一个 8 字节缓冲时，一次轮询
   里批处理好几条事件，全都读到最新那份报告，中间的按键就被覆盖丢了。改成每个
   槽位独立缓冲、按事件里的 TRB 地址反查槽位。
6. 一次只挂 1 个传输会丢键。shell 刚启动那几毫秒很忙，键盘状态被设备合并，
   3 个字符只到 1 个。最后定为常驻 4 个传输：忙的时候也有坑位接住报告。

走到环尾（255 个键左右）不玩 cycle 技巧，而是重新 `Configure Endpoint` 拿一个
干净的新环，代价只是每 255 个键多发一条命令。

#### 验证

`build/qemu_m33.sh`：`-device qemu-xhci` + `-device usb-kbd`，登录 root/zh 后跑 `usb`，
再输入 `abcdef` 回车、按上方向键调历史、再跑一次 `usb`：

```
[USB] xHCI keyboard up
usb: BAR0 0xfebb0000  ports 8  slots 64
  port speed 3  slot 1  HID ep 0x81
  reports 19  last key usage 0x28
  ring enq 23  pending 4  evt deq 12
```

第二次 `usb` 里 reports 从 19 涨到 47，说明 10 次按键（含回车与方向键）全部送达。
长串输入用 `build/qemu_m33ovl.sh` 压 22 个字母，`abcdefghijklmnopqrstuv` 一个不少。

### 真机分辨率：GRUB 菜单 + 软件字体缩放（M34，已实现）

真机上 `res` 三个模式全被拒，原因不是"这个模式不支持"，而是接口不存在：
`res` 用的是 Bochs VBE 扩展（dispi）私有寄存器（端口 `0x1CE/0x1CF`，先验 `0xB0C0:0xB0C5`），
那是 QEMU/Bochs 虚拟显卡的东西，真机 Intel 核显上没有这套寄存器，所以连 `1024x768`
都会被拒。而 `ExitBootServices` 之后内核也调不到 GOP 的 `SetMode`，真机上改分辨率
只能由 GRUB 在启动那一刻完成。

做法一（M41 已废弃）：曾经给每个目标分辨率编一个内核变体。

`boot.asm` 的 Multiboot2 帧缓冲请求标签（type 5）可以用 `-DFB_W/-DFB_H/-DFB_D` 写死宽高深，
M34 时期 `build.sh` 因此多编过 `zh_OS_fb1800.elf`（2880x1800x32）和
`zh_OS_fb1080.elf`（1920x1080x32）两个变体，好在真机上从菜单里挑。

合并成单一启动项后这条路废掉了（用户要"功能集中"，不要一屏菜单），只保留
`zh_OS_fb.elf`：宽高写 `0/0/0`，让 GRUB 按固件原生模式给。真机实测这条就是
2880x1800（`bench` 写出 20250 KB = 2880×1800×4，可反证），不需要写死。

> 踩坑：在菜单项里写 `set gfxpayload=1920x1200x32` 是没用的。只要内核头里带帧缓冲
> 请求标签，GRUB 就按"请求里写的宽高"去要模式，`gfxpayload` 被静默忽略。
> 另一条教训更贵：**请求一个固件里不存在的模式 = 黑屏**。GOP 切不过去，内核拿不到
> 帧缓冲标签就退回 VGA 文本模式，而 UEFI 下没有 VGA 文本硬件，屏幕一片黑。

做法二：软件字体缩放（`fontscale`）。

真机 2880x1800 面板、8x16 字体 = 360x112 格，字只有屏宽的 1/360，看着很小。
`fontscale 2` 把每个字模像素画成 2x2 的块，格子变 16x32，立刻变成 180x56 格；
`fontscale 3` 是 120x37 格。纯软件，不动显卡模式，任何固件都能用。

M34 之后**启动时按宽度自动选倍数**（≥2400 → 3x，≥1500 → 2x，其余 1x），
原生 2880x1800 直接就是能看的 120x37，不必再手敲。

实测（真机 Redmi Book 14 2026，2880x1800）：

```
[root@zh_OS /root]# bench
bench: wrote 20250 KB to the framebuffer in 6850K cycles -> 0.33 cycles/byte   WC bytes 0 KB
```

`20250 KB` 正好是 2880 × 1800 × 4，说明拿到的就是原生模式；`0.33 cycles/byte`
说明这块内存的写本来就跟普通内存一样快（Intel 核显的显示读取走 LLC，CPU 写缓存对显示可见），
**不需要 MTRR/PAT 那套写合并**，强行改成 WC 反而更慢。

#### 收口：GRUB 只剩一个启动项（M41）

菜单从"4 个 BIOS 项 + 3 个 UEFI 项"（文本 80x25 / 图形可换分辨率 / 2880x1800 / 1920x1080）
缩成**一个** `zh_OS 1.0 (x86_64)`，理由很直白：功能东一个西一个，用户每次都得琢磨该点哪一项。

落地改动（`build.sh`）：

- `write_grub_cfg()` / `write_efi_grub_cfg()`：各只写一条 `menuentry`，都加载
  `zh_OS_fb.elf`（宽高 `0/0/0` 的帧缓冲请求）；
- `build_iso()`：ISO 里只放 `zh_OS_fb.elf` 一份内核（17,283,072 → 16,066,560 字节；
  之后为了菜单字体再加 2,413,171 字节的 `unicode.pf2`，最终 ISO 18,483,200 字节）；
- `build_efi_image()`：EFI memdisk 同样只带这一份；
- `link_kernel()`：删掉 `link_fb_variant 2880 1800` / `1920 1080` 两行，不再编固定分辨率变体。

顺手修的两个显示问题：

1. **gfxterm 边框乱码**。菜单走 `gfxterm` 却没有 `loadfont`，GRUB 用不到 unicode 字体，
   边框的制表符全渲染成 `▁`。现在把 `/usr/share/grub/unicode.pf2` 拷进
   `iso/boot/grub/fonts/`（EFI 侧塞进 memdisk），cfg 里先
   `insmod font` + `loadfont ...` 再 `insmod gfxterm`，边框恢复正常；
2. **分辨率掉到 800x600**。`set gfxpayload=keep` 才能把菜单用的模式原样交给内核；
   不写 keep 时 GRUB 会按请求标签另挑一个，实测 QEMU 直接掉到 800x600。
   现在保留 `keep`：QEMU(UEFI) 菜单 1280x800、BIOS 800x600，真机仍然是原生 2880x1800。

#### 登录提示符也能编辑了（M42）

症状：在 `login:` 那一行敲 `abcdef`、按两下 `←`、再按 Del，屏幕毫无变化，
看上去就是"删除键又坏了"。真因不在键盘：

- shell 用的是 `read_line_with_history()`（`kernel/console_hist.c`），←/→/Del/Home/End 都支持；
- 登录页用的是 `read_line()`（`kernel/console.c`），原来只认"字符 + 退格 + 回车"，
  **特殊键一条都没处理**（方向键走的是另一条 special 缓冲，`keyboard_getchar()` 根本看不到）。

改法：把 `kernel/console.c` 换成一个带行内编辑的公共实现，`read_line()` 和
`read_password()` 都走它（密码模式回显 `*`）：

- ←/→ 移动插入点，Del 删插入点右边一个字符，Home/End 跳行首行尾；
- 退格删插入点左边一个字符，**先把屏幕光标退回被删的那一格再重画**——漏了这一步，
  空格会打在行尾外面，被删的字留在屏幕上，又变成"退格没反应"的假象；
- 插入/删除都靠"从插入点重画剩余字符 + 退格把光标退回来"，文本模式和帧缓冲模式同一套代码。

顺带在登录横幅上加了一行构建时间：

```
  +------------------------------------------+
  |          zh_OS 1.0 (x86_64) Login        |
  |     tty0  |  x86_64  |  Multiboot2        |
  |     build  Nov 17 2026  18:29:53         |
  +------------------------------------------+
```

这行的 `__DATE__`/`__TIME__` 就是编译时刻，和 `dmesg` 首行一致。以前"我到底刷没刷新盘"
全靠猜，现在进系统一眼就能对上 `zh_OS-1.0.iso` 的文件时间。

实测（VirtualBox，Bochs VGA 640x480）：

- `login:` 行敲 `abcdef` + `←` `←` + Del → `abcdf` ✔
- `login:` 行敲 `abc` + 退格两次 → `a` ✔
- 登录后 shell 里同样 `abcdf` ✔，`keys` 计数 `special/del` 正常增长

> 已知差异：QEMU 的 BIOS (`-vga std`) 下 GRUB 只给 800x600x24（`text grid 100x37`），
> 真机是 2880x1800（`fontscale` 自动 3x）。这是虚拟显卡的模式表问题，不是内核回归。

#### Del 能删但屏幕不消失（M44）

两个症状连着出现：登录提示符按 Del 有反应，shell 里敲命令按 Del 像没按；把行尾语义补上之后，
又露出更真实的一层——字符在缓冲区里确实删掉了（回车执行出来的命令是对的），屏幕上那个字还在。

根因一：**Del 是前向删除**。光标停在行尾时右边没有字符，`delete_at_cursor()` 直接 `return`，
看起来就是"按键坏了"；登录那边显得能用，是因为当时光标被 `←` 挪到了行中间。

根因二：**shell 那份行编辑器少了一步光标回退**（`kernel/console_hist.c`）。
退格（以及行尾 Del 借用的退格）先把 `g_len`/`g_pos` 各减一，但屏幕光标还停在原来那一格；
`redraw_tail_erase()` 是从"当前光标位置"开始写空格擦字的，于是空格打在了被删字符的**右边一格**，
被删的字留在屏幕上。`kernel/console.c` 在 M42 已经补过 `vga_move_cursor(-1)`，shell 这份一直没补。

改法：

- `delete_at_cursor()`：光标在行尾且行不为空时改调 `backspace_at_cursor()`，删左边一个字；
- `backspace_at_cursor()`：重画之前先 `vga_move_cursor(-1)`，把屏幕光标退到被删的那一格；
- 两个编辑器（`kernel/console.c` / `kernel/console_hist.c`）保持同一套逻辑。

实测（QEMU BIOS 800x600，fontscale 1 和 3 各跑一遍）：

- shell `abcdef` + Del（行尾）→ 屏幕 `abcde`，没有残留 ✔
- 接着退格 → `abcd` ✔
- `abcd` + `←` + Del（行中）→ `abc` ✔
- fontscale 3 下同样是 `abcde` / `abcd` / `abc`，按字块重画正确 ✔
- VirtualBox 里 `abcdef` + `←` `←` + Del → `abcdf` ✔

#### 鼠标快速移动会"走反"（M43）

症状：指针慢慢移动正常，稍微快一点就反向、或者只往一个方向跑。

三个原因叠在一起：

1. **采样率被设成 10 包/秒**（`0xF3 0x0A`）。10pps 下快速甩手只能采到一两个包，一次位移被压成
   很大的 delta，很容易超过 8 位能表示的范围，直接撞溢出位。改成 `0xF3 0x64`（100 包/秒）。
2. **溢出位以前是"整轴清零"**。`flags & 0x40`（X 溢出）/ `0x80`（Y 溢出）置位时把 `dx`/`dy` 直接写 0，
   快速移动时那一轴等于丢帧，手感就是"卡一下"或者被另一轴带着画出斜线、看着像走反。
   现在按符号位（bit4 = X 符号、bit5 = Y 符号，1 = 负）把位移钳到 ±127，方向保留。
3. **滚轮鼠标是 4 字节一包**。如果设备（或 BIOS）把鼠标留在 IntelliMouse 4 字节模式，
   3 字节解析会永久错位——滚轮字节被当成包头，后面的字节全跟着串，表现正是"快速移动乱跳/反向"。
   初始化时用 `0xF2` 读设备 ID（0x03 = 滚轮、0x04 = 五键），命中就按 4 字节拼包，滚轮字节丢掉。

还有一个初始化残留：`0xF6` 复位后鼠标会连发 `0xFA`(ACK) + `0xAA`(自检通过) + `0x00`(设备 ID)，
原来只读了 ACK，后两个字节留在 8042 输出缓冲里，被 IRQ12 当成包数据 -> 开局就错位。
新增 `aux_drain()`，复位和开启上报之后都把残留的 AUX 字节读干净。

`mouse` 命令新增两行诊断：

```
  desync   : 0
  dev id   : 0x00
```

`desync` 记的是"包头 bit3 不是 1"的丢弃次数，`dev id` 是 `0xF2` 读到的设备 ID。
真机上指针要是还乱跳，先看这两个数：`desync` 一直涨 = 包格式对不上（多半还是 4 字节鼠标没被识别）；
`dev id` 是 `0x03`/`0x04` 而 `desync` 不涨 = 已经按 4 字节在解析。

实测（QEMU BIOS，monitor `mouse_move`，800x600）：

- 初始 `400,300` -> `mouse_move 100 0` x3 -> `700,300`（向右）✔
- `mouse_move 0 100` x3 -> `700,599`（向下，撞底边钳住）✔
- `mouse_move -400 0` -> `300,599`（向左）✔
- `mouse_move 0 -400` -> `300,199`（向上）✔
- 大位移 `mouse_move 300 0` x3 -> `799,300`（QEMU 拆成 9 个包，`packets 9`、`desync 0`）✔

#### 鼠标滚轮上下翻控制台（M46）

M35 的 PgUp / PgDn 已经能往回翻历史，但得按键盘；`mouse` 里的滚轮字节在 M43 是被"丢掉"的。
M46 把它接上：滚轮向上 = 往回翻（看更早的输出），滚轮向下 = 往前翻（回到最新），一格 3 行。

**让鼠标进 4 字节滚轮模式**（`drivers/mouse.c`）：在 `0xF2` 读设备 ID 之前先送 IntelliMouse 魔术序列
`0xF3 0xC8` -> `0xF3 0x64` -> `0xF3 0x50`（每条等 ACK，然后 `aux_drain()`）。
成功后再读 `0xF2` 就是 `0x03`（滚轮）/ `0x04`（五键），数据包变成 4 字节。

**解析**：`mouse_handle_irq()` 的 `default:` 分支现在处理第 4 个字节（原来直接丢），
按有符号 8 位累加到 `g_wheel`；`mouse_wheel_take()` 取走并清零，`mouse_wheel_events()`
给 `mouse` 命令当计数器。

**两个行编辑器**（`kernel/console.c` 登录、`kernel/console_hist.c` shell）在 `for (;;)` 顶部取滚轮量：

```c
if (fb_active()) {
    int32_t wheel = mouse_wheel_take();
    if (wheel != 0) {
        (void)fb_view_scroll(wheel * 3);   /* 一格滚 3 行 */
        fb_cursor_show();
    }
}
```

> 坑一：`fb_putchar()` 只要写任何一个字符就会把 `g_view_off` 清 0 并整屏重画（`drivers/fb.c:794`），
> 所以**千万别用打印字符的方式去调试滚动**——打完 `#` 视图就被拉回最新了，看着像"滚轮没反应"。
> 真要标记就用 `fb_fill_rect()` 画像素。
>
> 坑二：QEMU monitor 的 `mouse_move dx dy dz` 里 **dz 的符号和 PS/2 滚轮字节相反**：
> `dz = -1` 才是"向上滚"（内核收到 Z=+1）。一开始按 `dz = +1` 测，看着完全没反应，其实是方向反了。

`mouse` 命令新增一行：

```
  wheel    : 6
```

实测（QEMU BIOS 800x600，`build/qemu_wheel4.sh`）：`help` 铺满一屏 -> 上滚 3 格（`mouse_move 0 0 -1` x3）
-> 视图回到更早 9 行 -> 再上滚 3 格 -> 再往前 9 行 -> 下滚 6 格 -> 精确回到最新，
`mouse` 里 `dev id: 0x03`、`wheel: 12`。PgUp / PgDn 的老用法没变。

## M48 - HTTP 下载器（wget）

`wget <http://host[:port]/path> [ext2_path]` 把远端文件直接写进 ext2；默认存 `/download.bin`。
`wget -n <url>` 只测网络吞吐，不落盘。

实现要点：

- 自带极简 TCP 客户端：SYN / SYN-ACK / ACK 握手、随机源端口、每段 ACK（4KB 合并），
  校验 IP/TCP 伪首部校验和；接收按序号判断，乱序回 ACK 等重传。
- HTTP/1.0 GET。`wget` 落盘只接受 `Content-Length`（不支持 chunked）；浏览器内存取页
  额外支持 chunked 和“读到连接关闭”两种 body。301/302/303/307/308
  最多跟 3 跳，支持绝对地址与 `/path` 相对地址（相对地址会带上原端口）。
- 边收边写：`ext2_create_stream()` 的生成回调里直接向 TCP 要下一块，不整文件进内存。
- 目标文件已存在则先删除（覆盖下载）；下载中断会删掉半截文件，不留垃圾。
- 打印 `bytes saved`、总耗时、平均速度，以及 `net stats: segs/bytes/txwait_ms/gap_avg_ms/gap_max_ms`。

实测结论（同一条 1MB 文件）：

- VirtualBox NAT（82540EM）：1.69 s，约 **577 KB/s**，段间隔约 2 ms。
- QEMU 10.2.1 user net（e1000）：25.5 s，约 **38 KB/s**，段间隔稳定 34 ms。
  裸 socket 服务器（TCP_NODELAY、一次性 sendall）也是同样结果，说明限速在
  QEMU 的 slirp/网卡模拟，不在本内核的 TCP 栈。
- 5GB 的 Windows ISO 在 QEMU 里按此速度要几十小时，VirtualBox 约 2.4 小时；
  真机 e1000 不受这个 34 ms 节奏限制，但 ext2 每分配一个块都要写位图/组描述符/超级块，
  大文件仍是瓶颈，后续要做批量分配 + 多扇区 ATA 写。

已知限制：M48 当时只支持 `http://`，TLS 已在 M50 补上；必须有 `Content-Length`；
没有断点续传（失败要整段重下）。

## M49 - 批量写盘提速（diskspeed）

M48 下载大文件时暴露出真正的瓶颈不在 TCP，而在 ext2 的逐块写盘：

- 每分配一个块都要读改写位图、组描述符和超级块；
- 每写一个块一条 ATA WRITE 命令，PIO 逐字搬 512 字节；
- 跨入间接块后，每写一个数据块还要反复读改写指针块。

M49 的做法：

- `ata_write_run(lba, buf, nsec)`：一条 WRITE SECTORS 命令最多 255 个扇区，
  逐扇区等 DRQ，整条命令结束再等 BSY；NVMe/AHCI 退化为逐扇区。
- ext2 `alloc_run()`：在位图里找连续空闲块，一次标记整段、只写一次位图/GDT/超级块。
- 指针树缓存：一级/二级/三级间接块各自缓存，切换父块时才落盘，最后统一 flush。
- `ext2_create_stream()` 按 `EXT2_RUN_MAX = 32` 块成段分配，`g_runbuf` 填满后
  一次 `ata_write_run` 落盘。
- M49b：PIO 数据搬运从逐字 `outw/inw` 改成 `rep outsw/rep insw`。
  VirtualBox 下每次端口 I/O 都有 VM 陷入，逐字版实测约 18 ms/扇区（53 KB/s）；
  一条指令搬完整个扇区后升到 1566 KB/s（29 倍）。

实测（8 MB 文件，`diskspeed 8`，ext2 1KB 块，随后 `e2fsck -fn` + 全量 pattern 校验）：

| 环境 | 旧路径 | M49b |
|---|---|---|
| QEMU 10.2.1（IDE/PIO） | 1 MB 3.15 s（325 KB/s），7 MB 超 30 s 未完 | 8 MB 2.26 s（**3624 KB/s**） |
| VirtualBox VM `1`（PIIX4） | 2 MB 38.1 s（53 KB/s） | 8 MB 5.23 s（**1566 KB/s**） |

两个环境都通过 `e2fsck -fn`（18 files, 9426/16384 blocks）和 8 MB 全量
`PATTERN OK`；`wget` 1 MB 落到 ext2 后字节比对一致（QEMU 24.0 s / 40 KB/s，
VBox 2.46 s / 396 KB/s，均为网络限速而非写盘限速）。

已知限制：现有测试镜像只有 16 MB，1 KB 块下三级间接块路径仍未实测；
更快的下一步是把 PIO 换成 Bus Master DMA。

## M50 - HTTPS/TLS 1.2（wget 支持 https）

`wget` 现在直接吃 `https://`：`wget https://host[:port]/path [ext2_path]`，
重定向到绝对 https 或相对路径也能跟。握手信息会逐行打印
（ClientHello / ServerHello / certificate / x25519 key exchange / handshake ok）。

实现要点：

- 新增 `drivers/sha256.c`（SHA-256 + HMAC-SHA256）、`drivers/aes_gcm.c`
  （AES-128 + GCM，S-box 由 GF(2^8) 求逆现场生成）、`drivers/x25519.c`
  （TweetNaCl 精简版 Curve25519）、`drivers/p256.c`（M52.3 补的 NIST P-256）、
  `drivers/tls.c`（TLS 1.2 客户端）。
- 套件只开 `ECDHE_RSA_WITH_AES_128_GCM_SHA256` 与
  `ECDHE_ECDSA_WITH_AES_128_GCM_SHA256`，曲线支持 x25519 和 secp256r1，PRF 用 P_SHA256。
- ClientHello 带 SNI、supported_groups、ec_point_formats、signature_algorithms；
  首条记录版本按 RFC 用 0x0301，之后 0x0303。
- 记录层加解密：AAD = seq || type || 0x0303 || len，explicit nonce = seq，
  固定 IV 4 字节；Finished 做双向校验。
- 证书只收不验：等价于 `curl -k`，握手成功时会打印
  `tls: handshake ok (certificate not verified)`。链路是加密的，但不防中间人。
- 加解密模块先在宿主侧用标准向量自测（`build/test_crypto.c`）：
  SHA-256("abc")、NIST SP800-38D 的 GCM ct/tag、RFC 7748 的 x25519
  公钥与共享密钥全部对上，再进内核联调。

实测：

- 本地 Python HTTPS 服务（`build/tls_srv.py`，TLS1.2 only、同一套件，1 MB `big.bin`）：
  QEMU 27.13 s / 35 KB/s，`tls.bin` 与源文件 `cmp` 一致，`e2fsck -fn` 干净；
  VirtualBox 0.72 s / **1355 KB/s**，1,000,000 字节一致。
- 真实公网 GitHub raw：`README.md` 166,341 字节，QEMU 8.25 s / 19 KB/s，
  与宿主机 `curl` 下载的文件逐字节一致（`REAL_HTTPS_MATCH 166341`）。

已知限制：

- 只支持 TLS 1.2，不支持 TLS 1.3；只支持 x25519 / secp256r1 + AES-128-GCM 两组套件，
  少数只开 TLS1.3/ECDSA 套件的站点会握手失败。
- 不校验证书链、域名和有效期，存在中间人风险；下载系统 ISO 请只在可信网络里做，
  后续计划加 `--pin <sha256>` 指纹锁定。
- 仍要求 `Content-Length`，不支持 chunked；没有断点续传；大文件（GB 级）
  的 TLS 长连接与超时策略还没实测。

## M51 - 图形桌面（desktop）

从 M51 起 zh_OS 不再只是"内核 + 文本 Shell"，而是一个带图形外壳的操作系统。
在 Shell 里输入 `desktop` 进入桌面，`Esc` 退回到文本模式；退出时清屏并重新打印提示符。

桌面外壳：

- 渐变壁纸 + 抽象装饰圆，全部按当前帧缓冲分辨率实时计算（QEMU 800x600 / VBox 640x480 都适配）。
- 顶部状态栏：左 `Activities`，中间 RTC 时钟（读 CMOS，失败时退回 uptime），
  右侧 `zh_OS`、信号条和电源圆点。
- 底部 Dock：Terminal / Files / Settings / About 四个自绘图标，点击启动应用。
- Activities 总览：整屏应用网格，点磁贴启动；`o` / `Tab` 切换，`Esc` 关闭总览。
- 键盘 `1`..`4` 直接启动四个应用，方便没有鼠标的自动化测试。

窗口管理器：

- 四个应用窗口，固定 Z 序、点击提层、标题栏拖动、右上角关闭按钮；
- 圆角窗口 + 投影 + 标题栏，应用图标、内容全部是像素原语和 8x16 点阵字画出来的；
- 鼠标用 PS/2 IRQ12 的当前位置和按键做边沿检测，拖拽时不抢中断；
- 每次状态变化整屏重画，重画期间先把软件指针藏起来，画完再恢复，避免指针残影。

实测：

- QEMU BIOS 800x600：进入桌面、点 Dock 打开 Files、拖动标题栏、Activities 总览、
  点磁贴再次启动 Files、两次 Esc 回 Shell，全部按预期，截图见
  `build/m25_verify/m51_desktop.png` / `m51_files.png` / `m51_drag.png` /
  `m51_overview.png` / `m51_tile_files.png` / `m51_shell.png`。
- VirtualBox VM `1` 640x480：`desktop` 启动、`o` 总览、`2` 打开 Files、
  `Esc` 回 Shell，全部通过，截图见 `m51_vbox_*.png`。

已知限制：应用内容是静态演示页，Terminal 还没把真实 Shell 输出接进窗口；
没有双缓冲 / 局部重绘，拖动大窗口时整屏重画；没有窗口缩放、最小化、多工作区；
鼠标指针仍是 M37 的十字，不是 GNOME 箭头。下一步是应用框架和输入事件队列，
再让 Terminal 变成真正的窗口内 Shell。

## M52 - 桌面 2.0（compositor + 窗口内应用）

M52 保留 M51 的整体视觉，但把桌面从“每次直接用显存重画”改成真正的合成器，
并把 M51 列出的缺口补成可交互功能。

合成与指针：

- `drivers/fb.c` 增加 1920×1080 的 32bpp 后台缓冲：`fb_back_begin()` 后所有
  `fb_*` 绘制落到内存，`fb_back_present_all()` 再按行一次性拷到显存；
  非 32bpp 或超分辨率时自动退回直绘，桌面逻辑不假定缓冲一定成功。
- 桌面使用 28×40 经典箭头指针：轮廓取自 Adwaita 默认光标，按极简主义 V5
  「陶烬褐」的金边（#FEC060）重上色；保存/还原指针覆盖区背景，逐像素 alpha
  混合，移到屏幕边缘时只裁切、不改变热点位置。
- 壁纸、窗口阴影、圆角、图标、文字仍全部由像素原语和 8×16 点阵字体生成；
  唯一的外部位图资源是上面的指针像素表（`gui/cursor_classic.h`），
  授权与来源见 `gui/CURSOR_LICENSE.txt`。

窗口管理：

- 五个应用窗口（Terminal / Files / Settings / About / Browser）支持点击提层、标题栏拖动、
  双击标题栏最大化、右上角关闭/最大化/最小化。
- 边框 6px 拖拽缩放，限制最小 240×150，并保证窗口不会被拖出屏幕。
- `Tab` 在当前工作区已打开的窗口间循环焦点；`Ctrl+1`..`Ctrl+5` 从任何焦点直接启动应用；
  `Ctrl+O` 从任何焦点开/关 Activities 总览（Terminal 聚焦时单独按 `o` 会打进命令）。
- 两个工作区：顶栏圆点显示当前区，`PgUp`/`PgDn`、`Ctrl+Left`/`Ctrl+Right` 或点顶栏圆点切换；
  Dock 图标下的绿点表示应用正在运行。

窗口内应用：

- Terminal：窗口内直接接 `shell_command_table[]`（约 80 条内核命令），不再是 8 条
  迷你命令。`help` 列出全部命令名，`help <cmd>` 走内核的详细说明；`ls` / `cd` / `cat` /
  `uname` / `date` / `meminfo` / `res` 等命令直接执行；`su [user]` 在终端内显示
  `Password:` 和星号回显，校验后更新当前会话，提示符随 `root` / 普通用户切换；
  `su root` 后 `useradd` 可用。18 行 × 52 列，支持退格、回车和绿色块光标。
  需要独占键盘、切任务/地址空间或重启关机的命令被挡下，见 M52.1。
- Files：直接调用 `ramfs_lookup()` 读取真实内存文件系统，根目录下能看到 `bin`、`home`、
  `root`；可进入子目录、点 `..` 返回上级，左侧 Home/Root/bin/root 是快捷入口；
  文件显示字节数。
- Settings：显示当前帧缓冲分辨率、RTC 日期时间、uptime 和渲染/输入路径，不再写死 800×600。
- About：显示 `ZH_OS_VERSION_TEXT` 和 “self-made operating system”。
- 顶栏：中间时钟点开日历（日期 + 当前时间），铃铛点开通知中心，右侧点开快捷设置；
  Wi-Fi / Sound / Night Light 只是本地 UI 开关状态，没有对应驱动。

实测：

- QEMU BIOS 800×600：`desktop` 进入、点 Dock 开 Files、进入 `/home` 再回根、最大化/还原、
  边框缩放、最小化、Dock 再打开、`Tab` 切焦点、`PgDn`/`PgUp` 双工作区、
  Activities 总览、三次 Esc 回 Shell，全部通过；截图见
  `build/m25_verify/m52b_desktop.png`、`m52b_home.png`、`m52b_max.png`、
  `m52b_resize.png`、`m52b_min.png`、`m52b_tab.png`、`m52b_ws2.png`、
  `m52b_overview.png`、`m52b_term_ls.png`、`m52b_calendar.png`、`m52b_quick.png`。
- VirtualBox VM `1` 640×480：`desktop` 启动、`Ctrl+2` 打开 Files、`Ctrl+O` 总览、
  `PgDn` 切工作区、Esc 回 Shell，全部通过；截图见 `m52_vbox_desktop.png`、
  `m52_vbox_files.png`、`m52_vbox_overview.png`、`m52_vbox_ws2.png`。
- 指针皮肤增量：QEMU 800×600 验证了桌面居中、右下角裁切、左上角、Dock 点击、
  浅色 Files 窗口、快速横向移动无残影；VirtualBox 640×480 验证桌面与 Files。
  截图见 `m52c2_desktop.png`、`m52c2_edge.png`、`m52c2_light.png`、
  `m52c2_trail.png`、`m52c_vbox_desktop.png`、`m52c_vbox_files.png`。
  指针素材来源与授权说明见 `gui/cursor_classic.h` 头部注释。

#### M52.1 - Terminal 接完整命令表

M52 初版的 Terminal 只有 `help/ls/date/uname/echo/open/clear/exit` 八条本地分支，
所以内核里明明有的 `su`、`res` 会报 `command not found`。M52.1 改成直接复用
`shell/shell.c` 的 `shell_command_table[]`，不再维护第二份命令表：

- `shell_parse_line()` 负责切参数，`shell_lookup_command()` 查表，找到后调用
  `cmd->fn(argc, argv)`；未知命令才回 `zhsh: <cmd>: command not found`。
- `drivers/vga.c` 增加输出钩子：`vga_putchar()` 在 GUI 终端打开时把字符交给窗口，
  `sh_print` / `vga_print` / 命令里直接写 VGA 的输出都能被捕获；`clear` 不经过钩子，
  由终端本地清历史。
- `su [user]` 不再推给文本控制台：终端显示 `Password:`，输入以 `*` 回显，回车后
  调 `user_auth()`；成功后更新 `zh_current_user`，提示符从 `[zh@zh_OS ~]$` 切成
  `[root@zh_OS ~]#`。`su root` 之后 `useradd` 可用。
- `passwd [user]` 也在窗口内完成：先 `New password:` 再 `Retype new password:`，
  两次都以 `*` 回显，匹配后调 `user_set_password()`；失败/空密码/不一致都有提示。
  从 ISO 启动时 `users_save()` 写盘失败会额外警告“重启丢失”。
- `res` 允许执行：`fb_set_mode()` 成功后桌面按新分辨率重画；`term_clamp_windows()`
  把普通窗口拉回屏内、最大化窗口重新铺满、指针重新居中。
- 终端改为 18 行 × 52 列，`help` 的 80 条命令名能在一屏内显示完，长输出按 52 列折行，
  不再在 64 列处被窗口裁掉。
- Files 从浅色内容区改成全深色：侧栏、路径栏、文件名全部深底浅字，和 Terminal 一致，
  不再出现左边黑、右边白的混搭。文件列表按窗口实际高度裁剪，超出部分显示右侧滚动条，
  鼠标滚轮可上下翻；不会再出现条目画到窗口外、掉在壁纸上的情况。Terminal 里可用
  `open files [path]` 直接打开指定目录（如 `open files /bin`）。
- 仍然挡下需要独占键盘、切任务/地址空间、重启关机或递归启动桌面的命令：
  `login logout reboot shutdown desktop sh3 ring3 syscall taskrun elf fd wr spawn
  argv mm cow demand sig vmx mouse draw fontscale bench`。它们会提示
  `gui: needs text console/keyboard; press Esc`，不是静默失败。

实测：

- QEMU 800×600：`help` 列出全部命令、`uname` 回 `zh_OS 1.0 (x86_64)`、`ls /` 列出
  `bin/ home/ root/`、`res 1024x768` 真的切到 1024×768 并重绘桌面、`help res` 回
  `res Switch resolution at runtime: res 1024x768 (M52)`、`su` 输密码 `zh` 后切到
  root、`whoami` 回 `root`、`passwd` 两步输入后提示
  `password updated (RAM only, reset on reboot)` 并警告 ISO 只读。截图见
  `m52d_help.png`、`m52d_ls.png`、`m52d_res.png`、`m52d_help_res.png`、
  `m52d_su_prompt.png`、`m52d_su_typed.png`、`m52d_su.png`、`m52d_whoami.png`、
  `m52d_passwd_new.png`、`m52d_passwd_new_typed.png`、`m52d_passwd_retype.png`、
  `m52d_passwd_done.png`。
- VirtualBox VM `1` 640×480：`help`、`ls /`、`su` 星号回显与 root 切换、
  `whoami`、`passwd` 成功写盘（无只读警告）、`res 800x600` 全部通过；截图见
  `m52d_vbox_desktop.png`、`m52d_vbox_help.png`、`m52d_vbox_ls.png`、
  `m52d_vbox_su_prompt.png`、`m52d_vbox_su.png`、`m52d_vbox_whoami.png`、
  `m52d_vbox_passwd_done.png`、`m52d_vbox_res.png`。
- Files 深色与裁剪：QEMU 1024×768 执行 `open files /bin`，列表只画在窗口内，右侧出现
  滚动条与 `wheel to scroll`；`mouse_move 0 0 1` 滚轮后列表从 `jobdemo.elf` 翻到
  `cowdemo.elf`，滚动块同步移动。VirtualBox 640×480 的 `/bin` 同样裁剪在窗口内，
  没有条目掉到壁纸上。截图见 `m52d_files_bin.png`、`m52d_files_scrolled.png`、
  `m52d_vbox_files_bin.png`。
- 六套回归 `m36e/m37/m38/m38n/m39/m40` 全部 `exit 0`。

已知限制（这一版没有实现，不能当成已完成）：

- 只有 ASCII 8×16 点阵，没有中文字库，也没有输入法；桌面文字全部是英文。
- 没有音频驱动、真实 Wi-Fi/音量/电池状态，快捷设置里的开关只是 UI 状态。
- 没有 VT-x 虚拟机管理器；宿主 Hyper-V/VBS 占着 VT-x，QEMU TCG 也不提供 VMX，
  类 Docker 的 VM 功能仍停留在 `vmx` 探测阶段。
- 没有包管理器/安装器、应用进程隔离、剪贴板、拖放、多显示器/DPI 缩放；
  终端应用仍和桌面同在内核态运行。


#### M52.2 - 内置轻量浏览器

桌面加入第 5 个应用 Browser，定位是“能取网页、能读文字、能看缩略图”的最小浏览器，不在内核里塞
完整排版引擎：

- 入口：Dock 第 5 个地球图标、Activities 第 5 个磁贴、`Ctrl+5` / 数字 `5`，或 Terminal
  里执行 `open browser`。也可以直接带地址：`open browser http://10.0.2.2:8000/index.html`。
- 顶部工具栏：`<` 后退、`>` 前进、`R` 重载、URL 输入框；打开时 URL 框自动聚焦，
  输入后回车加载，`Ctrl+L` 重新聚焦，`Backspace` 在非编辑状态回退，`Ctrl+R` 重载。
- 起始页 `about:start` 内置在 `gui/desktop.c`，不联网也能看到使用说明和
  `http://example.com/`、`http://10.0.2.2:8000/` 两个示例链接。
- HTTP/HTTPS 取页走新增的 `net_http_get_mem()`：TCP/HTTP 层直接把响应 body 读进
  262,144 字节（256 KB）的内存缓冲，不建 ext2 文件、不落盘；超时 8,000 ms。
  body 支持三种传输方式：`Content-Length`、`Transfer-Encoding: chunked` 流式解码，
  以及没有长度、靠连接关闭（FIN）结束的响应。响应头缓冲 8 KB。`wget` 仍走原来的
  落盘路径，只支持 `Content-Length`，`net_http_get()` 行为不变。
- HTML 解析只做文本：跳过 `script/style/head`，识别 `p/div/br/h1/h2/h3/li/a/img`，
  解码 `&amp; &lt; &gt; &quot; &apos; &nbsp;` 和数字实体；`<a href>` 转绝对/相对 URL，
  点蓝字链接即可跳转；`<img src>` 抓取并解码成 240×160 缩略图，每页最多 4 张，
  也读取 `og:image` 作为页面主图。CSS、JavaScript、表单和视频都不支持。字体只有 ASCII 点阵，UTF-8 中文等非 ASCII 字符会被跳过，
  所以英文站点显示较好，中文站点文字会缺失。
- 正文按 67 字符、优先在空格处折行，避免把单词硬切成两半；右侧滚动条 + 鼠标滚轮翻页，
  历史最多 10 条，新导航会截断当前位置之后的前进记录。
- 页面大小上限 262,144 字节；超出时状态栏报
  `Page too large (max 256 KB)`；其他失败报 `Load failed: DNS/TCP/HTTP/TLS`，
  e1000 不存在时报 `No e1000 network card`。

实测：

- QEMU 800×600：`open browser` 显示起始页；`open browser http://10.0.2.2:8000/index.html`
  成功取回测试页 772 字节，标题/段落/链接/实体/`[alt]`/列表全部按文本渲染；
  `long.html` 6 次滚轮从 `Paragraph 03` 翻到 `Paragraph 20`；`Backspace` 回到
  `about:start`；鼠标点击 `example.com` 链接能发起导航。截图见
  `m52e_browser_start.png`、`m52e_browser_index.png`、`m52e_browser_long_top.png`、
  `m52e_browser_long_scrolled.png`、`m52e_browser_index_back.png`、`m52e_click_second.png`。
- VirtualBox VM `1` 640×480：起始页完整显示；NAT 下取回同一测试页 772 字节；
  `Backspace` 回起始页。截图见 `m52e_vbox_browser_start.png`、
  `m52e_vbox_browser_index.png`、`m52e_vbox_browser_back.png`。
- 测试服务：QEMU 用 WSL 内 `python3 -m http.server 8000`，VBox 用 Windows 侧同一服务，
  客户机都通过 `10.0.2.2:8000` 访问；测试页在 `build/http_test/`。
- 真实外部站点（QEMU 800×600）：`http://example.com/` 返回 577 字节，
  `https://example.com/` 返回 577 字节，`http://bing.com/` 返回约 199 KB；状态栏显示
  `Loaded N bytes, 1 img`，页面顶部显示 Bing 当日主图（240×135 JPEG 缩略图）。Bing 页面
  本身大量中文标签因 ASCII 字体限制被跳过，只显示 `MSN`、`Office`、`Outlook` 等英文导航文字。
  截图见 `m52e_browser_example.png`、`m52e_browser_https.png`、`m52e_browser_bing.png`。
- 本地图片页（QEMU）：`http://10.0.2.2:8000/images.html` 一次显示 4 张图
  （真实 Bing JPEG、PNG RGB、PNG RGBA、BMP），状态栏 `Loaded 469 bytes, 4 img`；
  滚轮后显示第 4 张和尾部文字。截图见 `m52e_browser_images.png`、
  `m52e_browser_images_scrolled.png`。
- 分块传输（QEMU）：本地 `build/chunked_server.py` 用 HTTP/1.1 发 6 个 chunk，
  浏览器显示 `Chunked transfer works`，状态栏 `Loaded 219 bytes`，截图见
  `m52e_browser_chunked.png`。
- VirtualBox VM `1` 640×480：`http://example.com/` 577 字节、`http://bing.com/`
  约 199 KB 均实际显示；`https://www.bing.com/` 状态栏 `Loaded 202020 bytes,` 并显示
  Bing 当日主图（640×480 下右边缘裁掉 `1 img` 字样）。截图见 `m52e_vbox_example.png`、
  `m52e_vbox_bing.png`、`m52e_vbox_bing_images.png`。

已知限制：

- 不是 Chromium：没有 CSS 布局、DOM、JavaScript、表单、Cookie、下载管理；没有
  gzip/deflate 解压，遇到压缩响应会显示乱码；重定向最多 3 层。
- 图片只支持 JPEG baseline（不含 progressive）、8 位非隔行 PNG（灰度/RGB/调色板/RGBA）
  和 24/32 位未压缩 BMP；不支持 GIF、WebP、SVG、CSS `background-image`、16 位 PNG。
  每页最多 4 张、每张 240×160，超过 1 MB 的图片不抓取；JPEG 用 DC 系数出图，大图
  只有 1/8 分辨率的马赛克观感。
- 字体只有 ASCII 点阵，没有中文/Unicode 字体，中文网页只能显示其中的英文和数字。
- 单连接、同步取页，加载时整个桌面会停在 `Loading...`，没有后台线程/取消按钮。
- HTTPS 复用现有 TLS 客户端；证书校验和现代站点兼容性仍受 M48 限制。
- URL 框是单行文本，超长地址只显示前 71 个字符，光标不会自动横向滚动。

#### M52.3 - 浏览器图片管线与 P-256 TLS

浏览器不再只显示文字，网页里的真实照片可以出图：

- 新增 `drivers/image.c` / `drivers/image.h`，统一入口
  `img_make_thumb(data, len, out, &w, &h)`，输出固定 240×160、`0x00RRGGBB` 像素。
  JPEG 只支持 baseline/SOF0，用每个 8×8 块的 DC 系数直接出 1/8 分辨率缩略图；
  PNG 支持 8 位非隔行（灰度/RGB/调色板/RGBA），自带 zlib inflate 和五种 PNG filter；
  BMP 支持 24/32 位未压缩。
- `gui/desktop.c` 的 `struct brow_line` 增加 `src[]` 和 `img`，每页最多 4 个图片槽
  （`BROW_IMG_MAX`），单图抓取上限 1 MB。HTML 解析出 `<img src>` 后按条目计算行高，
  图片行高 `img_h+8`，文本行 16，滚轮和滚动条都按可变行高工作。
- 根路径、相对路径、`//host`、`http(s)://` 统一由 `brow_abs_url()` 拼接；
  `&amp;`/`&#38;` 会被还原。抓图失败或超出 4 张时退回 `[web image]`/`[image]` 文本占位。
- 额外扫描 `<meta property="og:image" content="...">`，把主图插到页面顶部 0 号槽。
  Bing 首页的主要视觉是 CSS/JS 背景图，正文里没有 `<img>`，靠 og:image 才能显示当日照片。
- 状态栏成功时显示 `Loaded N bytes, M img`；无图时只显示字节数。

TLS 侧补了 NIST P-256：

- 新增 `drivers/p256.c` / `drivers/p256.h`：8 个 32 位 limb、Montgomery 乘法
  （R=2^256，n0=1）、Jacobian 坐标标量乘法、affine 输出和曲线点校验。
  ClientHello 的 `supported_groups` 现在是 `x25519(29), secp256r1(23)`，服务器选哪个就走哪个。
- 修复 P-256 的 ClientKeyExchange 长度：handshake body 是 `1 + 65 = 66` 字节，
  加 4 字节 handshake 头共 70 字节，不能按 71 发。这个 1 字节的尾巴会让 OpenSSL/Bing
  把后续 CCS 当成 unexpected message。
- 用本地 OpenSSL `s_server -groups P-256` 验证完整握手（ServerHello → Certificate →
  ServerKeyExchange → CKE → CCS → Finished → 应用数据），再用真实 Bing 验证。
  Bing 的 TLS 前置要求是 ClientHello 里必须有 P-256；只给 X25519 会在 ClientHello 后
  直接被重置连接，日志表现为 `tls: handshake read failed`。

实测：

- QEMU 本地图片页 `images.html`：真实 Bing JPEG、PNG RGB、PNG RGBA、BMP 共 4 张，
  状态栏 `Loaded 469 bytes, 4 img`；截图 `m52e_browser_images.png`、
  `m52e_browser_images_scrolled.png`。
- QEMU `http://bing.com/` 与 `https://www.bing.com/`：约 199 KB，状态栏
  `Loaded N bytes, 1 img`，顶部显示 Bing 城市照片；截图 `m52e_browser_bing_http_images.png`、
  `m52e_browser_binghttps_p256b.png`。
- QEMU 本地 P-256 OpenSSL 服务器：浏览器显示 s_server 的 1666 字节会话页；
  截图 `m52e_browser_local_tls.png`，服务端日志确认 `read finished`。
- VirtualBox 640×480：`https://www.bing.com/` 显示同一张主图，状态栏
  `Loaded 202020 bytes,`；截图 `m52e_vbox_bing_images.png`。

已知限制：图片解码器不支持 progressive JPEG、GIF/WebP/SVG、16 位 PNG 和
CSS 背景图；每页最多 4 张；TLS 仍不校验证书，P-256 只实现 ECDHE，不做签名。

#### VT-x 探测：`vmx`（M47）

类 Docker 的虚拟机要走硬件虚拟化，第一块试金石是"VT-x 到底能不能打开"。`drivers/vmx.c` 只做探测：

- `vmx`：CPUID.1:ECX[5]、`IA32_FEATURE_CONTROL`（是否已锁 / 是否允许 SMX 外 VMXON）、
  `IA32_VMX_BASIC`（VMCS 修订号）、CR0/CR4 固定位、二级控制能力位（EPT / unrestricted guest）、
  `IA32_VMX_EPT_VPID_CAP`；
- `vmx on`：按 SDM 修 CR0/CR4 固定位、置 CR4.VMXE，在 4KB 对齐区域上真的执行 `VMXON`，
  成功立刻 `VMXOFF`，之后把 CR0/CR4 恢复原值。

实测（三个环境都不给 VT-x）：

- **QEMU 默认 CPU**：`cpuid vmx: no`，`vmx on` 主动跳过（硬试会 #UD）；
- **QEMU `-cpu max`**：仍然 no —— TCG 后端不实现 VT-x 指令，`-cpu help` 里的 `vmx*`
  特性名只对 KVM/WHPX 之类加速器有意义；
- **VirtualBox VM `1`**：`modifyvm --nested-hw-virt on` 能设上（`showvminfo` 显示
  `nested-hw-virt="on"`），但 VBox.log 里写着
  `HM: HMR3Init: Attempting fall back to NEM: VT-x is not available` ——
  宿主机 VT-x 被 Hyper-V/VBS 占着，VBox 退回 WHPX/NEM，自然也没法把 VT-x 透给来宾；
  引导后 `cpuid vmx` 仍是 no；
- **云主机 Linux**：容器环境，没有 `/dev/kvm`。

结论：内核里的 hypervisor 只能在**真机**（zh_OS 原生启动时 Windows 不在跑，VT-x 是空的）
或**支持嵌套虚拟化的 Linux + KVM** 主机上验证。

> 探测做了故障安全：`rdmsr` / `wrmsr` / `vmxon` 各有一个汇编桩，`kernel/isr.c` 收到 #GP/#UD
> 时若 `rip` 落在桩的 insn 标签上就改到 fixup 继续，失败变成返回值 0，而不是整机 panic。
> VirtualBox 的第一次探测正是靠这个从 panic 变成一行 `#GP`。

> 真机要腾出 VT-x 需要关的是 Hyper-V / 内存完整性（VBS），**不是 Secure Boot**；
> 关前者不影响 Windows 正常启动，Secure Boot 可以一直开着。

#### 量一量：`memtype` / `bench` / `wc`（M34）

- `memtype`：打印 `MTRRdefType` 和每一条 variable MTRR（base / size / type），最后一行报
  "帧缓冲有多少字节被 WC 的 MTRR 盖住"。
- `bench`：整屏写一遍 32 位字，用 `RDTSC` 数周期，输出 `cycles/byte`。真机实测 0.33。
- `wc on` / `wc off`：**运行时**才动 PAT 与 MTRR（启动时一律不动，见下）。

#### 滚屏为什么不再"一行一行蹦"（M34 修正）

第一版滚屏是"从显存读整屏 → 搬上去一行 → 写回显存"。2880x1800x32 一屏 20MB，
而显存的**读**在任何内存类型下都不走缓存（WC 只合并写，不加速读），
等于每换一行搬 40MB，于是 `help` 一行一行往外冒。

现在改成：把整屏字符缓冲（`g_buf`）上滚一行，再按缓冲整屏重画 ——
纯写、零显存读，流量砍一半以上，WC 装没装上都快。`fill_all` 与 `draw_cell`
的 32bpp 路径也都改成连续 32 位写。

#### 黑屏那两次：改内存类型必须晚于"能看见"

M34 期间连续两次真机全黑（连原本能用的 auto 项也黑），根因是引导早期就改
IA32_PAT / 插 MTRR：

- `drivers/mtrr.c` 早期版本会把固件给 MMIO 空洞留的 UC MTRR 腾出来，再把残段补回去，
  并且允许一条 MTRR 比帧缓冲多罩 16MB（后来放宽到 64MB）。帧缓冲前后紧挨着显卡的
  寄存器 BAR 与 GTT 窗口，多罩出去的那段一旦变成 WC，显示控制器就不再扫屏 → 全黑。
- 这段发生在 `fb_init` 里，即**内核一行日志都还没打印之前**，所以黑了也没有任何信息。

现在的规则：

1. `fb_init` 只做普通映射（不动 PAT、不动 MTRR），启动永远走安全路径；
2. `mtrr_wc_range()` 与任何已有 MTRR 重叠就返回 0，一个字节都不改；不重叠也只允许
   "刚好装下"（`max_over = 0`）；
3. 想加速就进系统后手动 `wc on`，黑了断电重启即可恢复。

#### 命令行编辑：Tab 补全 / 行内光标 / help <cmd>（M36）

M35 之前只能"末尾追加 + 退格"，`help` 也只能整页列出。现在：

| 操作 | 键 |
| --- | --- |
| 补全命令名 | `Tab`（唯一命中直接补全并跟一个空格；多命中列出候选） |
| 光标左/右移 | `←` / `→` |
| 跳到行首 / 行尾 | `Ctrl-A` / `Ctrl-E` |
| 删光标处字符 | `Del` |
| 查单条命令 | `help <cmd>`，支持唯一前缀（`help ext2c` 会列出候选） |

实现上只动了三处：`kernel/console_hist.c` 的插入/删除改成"从光标处重画剩余字符"，
`drivers/fb.c` 新增 `fb_move_cursor()`（只挪光标、不擦字符——原来的 `\b` 是"退格并擦除"，
拿它当移动用会把后面的字吃掉）与软件块光标 `fb_cursor_show/hide()`，
`shell/shell.c` 注册了 `shell_complete()` 回调，`shell/commands.c` 加了 `help_one()`。

#### 鼠标与图形原语（M37）

M36 之前屏幕只能写字。M37 把帧缓冲当画布用，并接上了 PS/2 鼠标。

**图形原语**（`drivers/fb.c`，颜色统一 `0xRRGGBB`）：

| 函数 | 说明 |
| --- | --- |
| `fb_draw_pixel(x, y, rgb)` | 单点 |
| `fb_fill_rect(x, y, w, h, rgb)` | 实心矩形 |
| `fb_draw_line(x0, y0, x1, y1, rgb)` | Bresenham 直线 |
| `fb_draw_rect(x, y, w, h, rgb)` | 空心矩形 |
| `fb_draw_circle(cx, cy, r, rgb)` | 中点法空心圆 |

**PS/2 鼠标**（`drivers/mouse.c`）：走 8042 的 AUX 口（命令口 `0x64` / 数据口 `0x60`）
+ IRQ12。初始化序列 `0xA8` 开 AUX → 读配置字节（`0x20`）置位 `0x02`（IRQ12）、
清 `0x20`（开 AUX 时钟）→ 写回（`0x60`）→ `0xF6` 默认参数 → `0xF3 0x0A`（10 包/秒）
→ `0xE6`（1:1 比例）→ `0xF4` 开始上报，每步都校验 `0xFA`。最后
`pic_clear_mask(2)`（级联）+ `pic_clear_mask(12)`。

3 字节包解析：byte0 的 bit0/1/2 是左/右/中键、bit3 是同步位（为 0 就丢掉这一包重新对齐）、
bit4/5 是 X/Y 符号、bit6/7 是溢出；byte1 = dx、byte2 = dy，屏幕 Y 轴取反。

**软件指针**：十字准星（黑描边 + 白细线），半径 `6 * g_scale`（上限 24）。画之前先把
`(2r+3)^2` 个像素的背景存进 `g_ptr_save`，移动时先还原再画。这里有个坑：**只靠"存背景
再还原"不够**——如果存背景那一刻屏幕内容和字符缓冲不一致（刚开机、刚滚过屏、刚换过字体
倍率），还原就会把旧内容留在屏上，变成洗不掉的残影。所以 `ptr_erase()` 在还原像素之后，
还会把指针压到的那几个字符格按 `g_buf` 重画一遍，以字符缓冲为准。另外指针初始位置放在
屏幕正中（不是 0,0），否则准星会被夹到左上角、正好压在第 0 行的开机日志上。

**8042 数据口是键盘和鼠标共用的**。`keyboard_handle_irq()` 原来无条件 `inb(0x60)`，
会把鼠标的位移包当扫描码吃掉，屏幕上就冒出乱字符（M37 期间踩到的"第 0 行 `[i`"就是
这个）。现在两边都先读状态口 `0x64`：键盘只在 `(status & 0x01) && !(status & 0x20)`
时读数据，鼠标只在 `status & 0x20` 时读、否则直接返回，谁也不抢对方的字节。

**两个新命令**：

| 命令 | 作用 |
| --- | --- |
| `mouse` | 打印 `present / pointer / position / buttons / aux_skip / packets` |
| `mouse on` / `mouse off` | 开关软件指针 |
| `draw demo` | 蓝实心矩形 + 白描边 + 绿线 + 红圆，验证原语 |
| `draw clear` | 清屏（等同 `clear`） |
| `draw rect/line/circle/pixel ...` | 单次调用某个原语，坐标和颜色支持十进制与 `0x` 十六进制 |



`help` 一屏装不下，以前只能看到最后 37 行。现在把"滚出屏幕的每一行"存进一个
512 行的环形缓冲（`g_hist`，480 列 × 4 字节 ≈ 0.98MB，静态 `.bss`，不进镜像），
翻页只是换一个起点重画：

| 键 | 作用 |
| --- | --- |
| `PgUp` / `Shift+↑` / `Ctrl+↑` | 往回翻一屏 |
| `PgDn` / `Shift+↓` / `Ctrl+↓` | 往前翻一屏 |
| `Home` | 翻到最旧一行 |
| `End` | 回到最新（等价于 `fb_view_live()`） |

实现要点：

- 只有 `fb_scroll` 真正滚屏时，才把 `g_buf[0]` 这一行推进历史；
- `fb_redraw()` 按 `g_view_off` 拼接"历史 + 实时屏"，屏幕第 0 行 =
  总行数 − 往回翻的行数；
- 翻着历史时只要有新输出（`fb_putchar`），立刻回到最新并重画，免得看起来像卡死；
- `clear`（`fb_clear`）连历史一起清空，和终端行为一致；
- 笔记本上 PgUp/PgDn 常要按 `Fn`，所以额外收 `Shift/Ctrl + ↑/↓`。

#### ACPI 表发现 / MCFG-ECAM / 64 位地址映射（M38）

M38 解决的是"真机上配置空间根本读不出来"这一类问题。

**`acpi.c` 只读解析**：`acpi_init()` 先吃 Multiboot2 的 ACPI 标签（type 14/15），拿不到就
在 `0xE0000..0xFFFFF` 里按 16 字节步进扫 `"RSD PTR "`；RSDP 校验 20 字节和，rev>=2 再校验
36 字节扩展和。rev>=2 走 XSDT（64 位项），否则 RSDT（32 位项）。每张表都要过表头 36 字节
校验和 + 整表 checksum，最多缓存 40 张。

这里有个坑值得记：**Multiboot2 的 ACPI 标签不是"指向 RSDP 的指针"，而是把 RSDP 本体整份
复制在标签里**（spec 原话 "contains a copy of RSDP"）。按指针解引用会读出一串 ASCII
（`0x20445352` = `"RSD "`），一直报 `no RSDP found`。把 `tag+8` 当作 RSDP 地址本身去校验
就对了。

**MCFG → ECAM**：`pci.c` 的 `ecam_probe()` 从 MCFG 取第 0 段（基址 / segment / bus 范围），
把这一段按 2MB 大页映进内核，之后 `pci_config_read32/write32` 优先走
`base + (bus-lo)<<20 | slot<<15 | func<<12 | off`，只有 bus 不在 `lo..hi` 或没有 MCFG 时
才退回 `0xCF8/0xCFC`。`pci` 命令第一行会打印当前用的是哪个后端。

**任意 64 位物理地址的 2MB 映射**：`paging_map_2mb_range()` 以前只允许 PML4[0] 覆盖的
低 512GB。真机的 64 位 BAR 常被固件丢到很上面（QEMU/OVMF 给的 NVMe BAR 是
`0xC000000000` = 768GB），这条限制直接把驱动挡死。现在按 PML4 索引动态分配 PDPT
（静态池 8 张，覆盖 4TB），PD 池也从 8 张扩到 32 张。

**结果**：q35 + OVMF 下 `acpi` 能列出 FACP/APIC/HPET/MCFG/WAET/BGRT 六张表，
`pci` 显示 `via ECAM @ 0xe0000000`；接一颗 `-device nvme` 后，`pci` 认到
`0:3.0 1b36:0010 class 0x01/0x08 [NVME]`，`nvme` 直接跑通：`nsid 1 / block 512 /
sectors 32768`，`nvme` 命令打印的是完整 64 位 BAR（`0x000000c0:0x00000000`）。

**新命令**：

| 命令 | 作用 |
| --- | --- |
| `acpi` | 打印 RSDP 地址/版本/OEM、逐表 `签名 len @ 地址`、MCFG 各段 `ecam/seg/bus`、PCI 配置空间后端 |

#### SMP 第一步：MADT 解析（M39）

M39 只做"把参数先拿到"，不急着启动 AP。

`smp_init()` 在 ACPI 表里找 `"APIC"`（MADT，表长在偏移 4），头部 44 字节
（36 通用 + LAPIC 地址 4 + flags 4），然后逐条条目解析：

- type 0（Processor Local APIC）：`apic_id` 在 +2，enabled 看 +4 的 bit0；
- type 9（Processor Local x2APIC）：16 字节，32 位 `x2apic_id`；
- type 1（I/O APIC）：id / MMIO 地址 / gsi_base；
- type 2（Interrupt Source Override）：ISA IRQ → GSI + flags；
- type 5（LAPIC 地址覆盖）。

条目长度字段一旦对不上就立刻停，不猜。末尾再用 CPUID.1H 的 `EBX[23:16]` 取
"最大逻辑处理器数"做交叉校验；本核的 APIC ID 从 MSR `0x1B`（APIC_BASE）拿基址，
再加 `0x20`（LAPIC ID 寄存器）读出来。

q35 + `-smp 4` 实测：`4 usable CPU(s)`，`cpu0..cpu3 apic_id 0..3`，
`lapic base 0xfee00000`，`ioapic0 id 0 @ 0xfec00000 gsi_base 0`，
5 条 ISA IRQ→GSI 覆盖（`IRQ0→GSI2`，flags `0x000d`），
`this cpu: apic id 0`，`cpuid max logical processors 4`。

**还没做**：AP trampoline、INIT-SIPI-SIPI、每核栈、每核 runqueue，以及
把 8259A 换成 LAPIC/IOAPIC 接管中断。这一阶段先把 CPU/APIC/IOAPIC/ISO 的
全部参数落进 `drivers/smp.c` 的静态表，后面真要起 AP 时直接取。

| 命令 | 作用 |
| --- | --- |
| `smp` | 打印可用 CPU 数/条目数、逐核 apic_id（含 disabled / x2APIC 标记）、LAPIC 基址、I/O APIC 的 id/地址/gsi_base、ISA IRQ→GSI 覆盖、本核 apic id 与 apic_base_msr、CPUID 最大逻辑处理器数 |

#### e1000 网卡 + ARP/ICMP ping（M40）

`drivers/e1000.c` 只认 Intel 的以太网卡：QEMU 的 `-device e1000` 报 82540EM
（PCI `8086:100e`），e1000e 报 `8086:10d3`，本驱动用到的寄存器部分两者一致
（`-nic user,model=e1000` 和 `model=e1000e` 都实测过：link up，ping 4/4 回包）。

- BAR0 走 2MB 映射 + bus master，CTRL.RST 复位后等它自清；
- MAC 先读 `RAL/RAH`，为 0 就走 `EERD` 读 EEPROM 前三个字；
- 8 个 TX / 8 个 RX 描述符，纯轮询收发，一个中断都不开；
- `RCTL = EN|BAM|BSIZE_2048|SECRC`，`TCTL = EN|PSP|CT=0x10|COLD=0x40`；
- 以太网类型字段按小端写（ARP 是 `0x0608`、IPv4 是 `0x0008`）。

**两个坑都值得记**：

1. **校验和要按网络序写**。`csum16()` 算出来的是"网络序数值"，直接塞进小端
   `uint16_t` 字段会写成字节反的，slirp 直接丢包。现象很迷惑：ARP 通（ARP 没有
   校验和），ping 全超时。加一层 `csum16_be()` 交换字节后 4/4 回包。
2. **`STATUS.LU` 是 bit1（0x2），不是 bit2**。`status 0x7d` 里 LU 明明是 1，
   代码按 `0x4` 判就一直打印 link down。

默认网络参数按 QEMU user-mode（slirp）的固定约定：本机 `10.0.2.15/24`，
网关 `10.0.2.2`，`net ip a.b.c.d` 可以改本机地址。

实测（q35 + OVMF + `-nic user,model=e1000`）：

```
[zh@zh_OS ~]$ net
net: e1000 8086:100e, link up
  mac 52:54:00:12:34:56
  ip 10.0.2.15  mask 255.255.255.0  gw 10.0.2.2
  status 0x0000007d
  tx 0  rx 0
[zh@zh_OS ~]$ ping
PING 10.0.2.2 via e1000
  arp reply: 52:55:0a:00:02:02
  reply from 10.0.2.2  seq 1 rtt <10 ms
  reply from 10.0.2.2  seq 2 rtt <10 ms
  reply from 10.0.2.2  seq 3 rtt <10 ms
  reply from 10.0.2.2  seq 4 rtt <10 ms
```

| 命令 | 作用 |
| --- | --- |
| `net` | 网卡型号/MAC/链路 + 本机 IP、掩码、网关 + 收发计数；`net ip a.b.c.d` 改本机地址 |
| `ping [a.b.c.d \| hostname]` | 先 ARP（外网地址先 ARP 网关），再发 4 个 ICMP echo，逐个打印回包与 RTT（100Hz 的 tick，`<10 ms` 表示不足一个 tick）；域名先走 M45 的 DNS 客户端 |

#### 域名 ping：最小 DNS 客户端（M45）

`ping www.baidu.com` 以前直接报 `bad IPv4 address`：`cmd_ping` 只认点分十进制，内核里没有 DNS。

`drivers/e1000.c` 里加了一个够用就行的 DNS 客户端：

- UDP 53 端口，手工拼 RFC 1035 查询（一个 QNAME、QTYPE=A、QCLASS=IN），不压缩、不做 EDNS；
- 先问 `10.0.2.3`（QEMU slirp / VirtualBox NAT 的 DNS），失败再问 `8.8.8.8`，各 800ms 超时；
- 回包按事务 ID 配对，跳过问题区，遍历 answer 找 `TYPE=1 / CLASS=1 / RDLENGTH=4` 的 A 记录；
- 顺带补了"下一跳"：目标不在 `10.0.2.0/24` 时先 ARP 网关，以太帧发给网关 MAC，
  IP 头里的目的地址仍是最终目标。以前 `net_ping` 直接 ARP 目标地址，外网地址永远 `arp: no reply`。

`cmd_ping` 的行为：

```
root@zh_OS /root]# ping www.baidu.com
  dns: www.baidu.com -> 180.101.49.44
PING 180.101.49.44 via e1000
  arp reply: 52:55:0a:00:02:02        <- 网关 10.0.2.2 的 MAC
  reply from 180.101.49.44  seq 1 rtt 10 ms
  reply from 180.101.49.44  seq 2 rtt 10 ms
  reply from 180.101.49.44  seq 3 rtt 10 ms
  reply from 180.101.49.44  seq 4 rtt 10 ms
```

实测：QEMU（`-nic user,model=e1000`）和 VirtualBox VM `1`（NAT + 82540EM）都是 4/4 回包；
`ping 10.0.2.2` 这种纯 IP 的老用法没变。

> 说明：只做 A 记录、不缓存、不做 TCP 回退（答案超过 512 字节才需要）。IPv6 / AAAA 不在范围内。


> **VirtualBox 里网卡要改成 Intel PRO/1000。** 新建 VM 默认网卡是 Am79C973（PCnet），
> `e1000.c` 不认，`ping` 会直接报 `no e1000 controller`。两种改法等价：
> GUI 里"设置 -> 网络 -> 高级 -> 适配器类型"选 **Intel PRO/1000 MT Desktop (82540EM)**，
> 或者命令行 `VBoxManage modifyvm "1" --nic1 nat --nictype1 82540EM`。
> 实测（VM `1`，NAT）：`ping 10.0.2.2` -> `PING 10.0.2.2 via e1000`，4/4 回包。
>
> 另外 `ping www.baidu.com` 会报 `bad IPv4 address`：`ping` 只接受点分十进制 IP，
> 内核还没有 DNS 解析，这不是网卡的问题。


#### 修正：删除键（Del）在两条键盘路径上都能用

行内删除早就实现了，但两条输入路径各漏了一种编码，所以"Del 按下去没反应"：

- **PS/2**：带 E0 前缀的 `0xE0 0x53` 一直是对的；小键盘 / 部分笔记本只发裸 `0x53`
  （没有 E0），以前落到 `keymap[0x53] == 0` 被丢掉。现在裸 `0x53` 单独判成 `KEY_DEL`。
- **USB HID**：`xhci.c` 只给 Home / PgUp / End / PgDn / 方向键（`0x4A/0x4B/0x4D..0x52`）
  做了特殊键映射，**HID usage `0x4C`（Delete）漏了**，所以在 USB 键盘上按 Del 完全没有
  事件。补上 `0x4C -> KEY_DEL`。

验证：`abcdef` + ←← + Del，PS/2 与 `-device qemu-xhci -device usb-kbd` 两条路径
都得到 `abcdf`，光标停在原被删字符的位置。顺带记一笔：行编辑器里 `Home` 目前仍是
"没实现"（只支持 Ctrl-A 回行首），所以按 Home 不会动光标。

#### 同名删除后重建：本来就通，两个文件系统都实测过

`rm` 之后再用 `touch` / `mkdir` 建同名条目，两条实现路径都不留残留：

- **ramfs**：`ramfs_rm()` 先把节点从父链摘掉（`node_detach`），再 `kfree(data)`、`kfree(node)`；
  `ramfs_create()` / `ramfs_write_file()` 建之前都会 `node_find_child()` 查名，摘干净之后
  同名随便建，连类型翻转也行（文件 → 目录、目录 → 文件）。只删空目录，非空返回 `not empty`。
- **ext2**：`ext2_unlink()` 把目录项 inode 置 0、`rec_len` 并给前一项，同时释放数据块和 inode；
  `ext2_create()` 再建时位图和目录项都是干净的，所以同名会**复用同一个 inode**。

QEMU 实测（同一份 ISO）：

```
[zh@zh_OS ~]$ touch a
created: a
[zh@zh_OS ~]$ rm a
removed: a
[zh@zh_OS ~]$ mkdir a        <- 同名换成目录
created: a
[zh@zh_OS ~]$ ls
a/
...
[zh@zh_OS ~]$ mkdir d
created: d
[zh@zh_OS ~]$ rm d
removed: d
[zh@zh_OS ~]$ touch d        <- 同名换成文件
created: d
[zh@zh_OS ~]$ ls
d 0
```

ext2 侧（`ext2mount` 之后，镜像 `build/ext2img/ext2_rw24.img`）：

```
[zh@zh_OS ~]$ ext2create /same.txt hello1
created /same.txt  inode 18  7 bytes written to disk
[zh@zh_OS ~]$ ext2rm /same.txt
removed /same.txt  inode 18  1 blocks freed
[zh@zh_OS ~]$ ext2create /same.txt hello2
created /same.txt  inode 18  7 bytes written to disk
[zh@zh_OS ~]$ ext2cat /same.txt
hello2
```

inode 18 被回收复用，`ext2ls /` 里只有一个 `same.txt`，没有残留的第二条目录项。

复现脚本：`build/qemu_rm.sh`（ramfs 文件/目录同名）、`build/qemu_reuse.sh`（类型翻转）、
`build/qemu_ext2rm.sh`（ext2 同名重建）。

### 图形模式下的光标：从"整格反色"改成下划线

真机上第 1 项（text mode 80x25）里 Del 看得见效果，第 2 项（framebuffer）里却像"没反应"。
根子不在按键：图形模式的光标原来是**整格反色**，它会把光标所在的那个字符整个盖住。
按 `<-` 之后光标压住的字符看不见，再按 Del 只是把后面一个字符搬到这个格子里（还是被盖住），
肉眼看就像什么都没发生。真机 2880x1800 + `fontscale 3` 一格 24x48 像素，这个错觉更明显。

改法：

- `fb_cursor_show()` 不再反色整格，改成在格子底部画一条 **2x g_scale 像素的下划线**，
  字符始终可读，光标位置一眼能看到；
- `fb_move_cursor()` 移动前先 `fb_cursor_hide()` 擦掉旧下划线，不再留残影。

QEMU 实测（第 2 项 framebuffer，1280x800）：`abcdef` + `<-` `<-` + Del → `abcdf`，
下划线停在原被删字符的位置；`fontscale 3`（53x16 格）同样正常。

### `keys`：按键到底有没有进内核

真机上再遇到"某个键没反应"，先别猜，敲 `keys`：

```
[zh@zh_OS ~]$ keys
keys: ps/2 codes 57, last 0x1c | special 3, del 1 | chars 23 | usb ready 0 last usage 0x00
```

- `ps/2 codes` 是 IRQ1 收到的扫描码总数，`last` 是最后一次的原始码；
- `special` 是特殊键（方向键 / PgUp/PgDn / Home/End / Del）事件数，`del` 单独计 Del；
- `chars` 是进输入缓冲的普通字符数；
- `usb ready` / `last usage` 是 USB HID 那条路的（`last usage` 就是 HID 用法码，Del 是 `0x4c`）。

用法：先 `keys` 记一组数，按几下键，再 `keys` 比差值。计数涨了说明键到了内核，
问题在行编辑/渲染；不涨说明键根本没到驱动（要查键盘接线/IRQ/路径）。

顺带记一笔**偶发渲染问题**：`ext2ls` 偶尔会有一行最左边的第一个字符没画出来（`lost+found`
显示成 `ost+found`），数据是对的，重跑同一条命令就正常。暂按帧缓冲重画/光标时序的偶发问题记着，
没定论。

### 真机还差什么（现状）

| 项 | 状态 |
| --- | --- |
| UEFI 启动 | 已实现，OVMF 实测到登录界面 |
| PCI 枚举 | 已实现 |
| SATA（AHCI）读写 | 已实现，QEMU 实测 |
| NVMe | 已实现，QEMU 实测读 + 写 |
| USB 键盘（xHCI + HID） | 已实现，QEMU 实测登录/输入/方向键。真机枚举到三个 xHCI（`0:13.0` / `0:13.2` / `0:20.0`），驱动已改为逐个尝试，不再只认第一个（旧版因此报 err 5）
| 运行时改分辨率（`res`） | 真机不可用：Bochs VBE dispi 私有接口不存在；现在靠 GRUB 自动挑原生模式 + `fontscale` 调字号（M41）
| 软件字体缩放（`fontscale`） | 已实现，真机原生 2880x1800 自动 3x（120x37），`bench 0.33 cycles/byte`
| 帧缓冲滚屏 | 已改为"字符缓冲上滚 + 整屏重画"，不再读显存
| 命令行编辑 | Tab 补全 / ←→ / Ctrl-A,E / Del / `help <cmd>`（M36） |
| 删除键（Del） | PS/2 的 `0xE0 0x53` 与裸 `0x53`、USB HID 的 `0x4C` 三条路都映射到行内删除 |
| 同名删除后重建 | ramfs 文件/目录都支持（含文件 <-> 目录类型翻转）；ext2 同名复用同一 inode，QEMU 实测 |
| 控制台翻历史 | 已实现（M35），PgUp/PgDn 或 Shift+↑/↓ 翻 512 行环形缓冲
| 图形原语 + PS/2 鼠标 | 已实现（M37），QEMU 实测指针移动、按键、`draw demo` |
| ACPI 表 + MCFG/ECAM | 已实现（M38），q35 实测 6 张表、ECAM 配置空间可用 |
| NVMe over ECAM（64 位 BAR） | 已实现（M38），QEMU 实测 768GB BAR 也能正常 Identify/读扇区 |
| SMP 信息（MADT） | 已实现（M39），`smp` 报 4 核 / APIC ID / I/O APIC / IRQ 覆盖；真起 AP 未做 |
| 网卡 + ARP/ICMP | 已实现（M40），QEMU `-device e1000` 实测 ping 通网关 10.0.2.2（4/4 回包） |
| ACPI 关机 | 已实现：`shutdown` 走 FADT PM1a_CNT + DSDT `_S5_`，QEMU / VirtualBox 实测断电退出；无 FADT 时回退停机 |
| ACPI 重启 | 未实现 |

## 八、实现说明（摘要）

- 引导：Multiboot2 要求 bootloader 以 32 位保护模式跳入内核。`boot/boot.asm` 先建
  PML4/PDPT/PD（512 个 2MB 大页映射低 1GB）、开 PAE/LME/PG，再远跳进 64 位；
  进入内核后由 `gdt.c` / `paging.c` 重建 GDT 与页表。
- 中断：`interrupt.asm` 的 48 个 stub 统一栈帧（错误码占位 + 中断号 + 15 个通用寄存器，
  共 176 字节），公共入口显式 `and rsp, ~0xF` 保证 SysV ABI 对齐；`isr.c` 分发异常与 IRQ，
  `pic.c` 把 IRQ0-15 重映射到向量 32-47；`keyboard.c` 中断侧只入 256 字节环形缓冲。
- 行输入：`console.c` 的 `read_line()` / `read_password()` 共用一块 128 字节静态缓冲，
  连续两次调用必须读到就拷贝（`login.c`、`shell.c`、`commands.c` 都遵守）。
  也因此彩色提示符由 Shell 自绘、再传空提示 `read_line("")`。
- 账户：`users.c` 只存 FNV-1a 64 位哈希，`user_auth()` 无论账户是否存在都先算一次哈希；
  `user_add()` 仅 root，`user_set_password()` 普通用户只能改自己。
  `users_persist.c` 在不动既有账户逻辑的前提下，通过 `user_table_entry()` /
  `user_table_reset_and_load()` 两个只读桥接函数完成整表导出与整表覆盖加载。
- ramfs：`fs/ramfs.c` 用 `kmalloc` 建 inode 树（名长 32、最多 32 个子女），
  路径解析支持绝对/相对、`.`/`..`，最多 8 段；写操作前检查
  「root 全树 / 普通用户限 `/home/<name>` 子树」，越权返回 `RAMFS_ERR_PERM`。
  当前目录由 `shell.c` 的 `shell_cwd_fn_t` 钩子取到提示符里打印。
- ATA：`drivers/ata.c` 纯 PIO、轮询式，`ata_init()` 用 IDENTIFY（0xEC）探测主盘并缓存
  存在标志；读写均按 LBA28 组装 `0x1F2..0x1F6`，400ns 延时靠连读四次 `0x3F6`。
  16 位端口读写必须用内联汇编的 `%w1` 修饰符（`"d"` 约束会生成 `%edx`，汇编器拒绝 `out/in`）。
- FAT16：`fs/fat16.c` 先解析 BPB 求出 FAT 表 / 根目录 / 数据区起始 LBA，
  再按 8.3 目录项 + FAT 簇链（≥`0xFFF8` 为链尾）遍历；名字匹配大小写不敏感，
  列举时跳过卷标、LFN 与 `.`/`..`；全程只读，不写任何扇区。
- Shell：`shell.c` 主循环读行 → 立即拷贝 → 切分 argv[16] → 查静态命令表；
  `logout` 返回 `SHELL_LOGOUT` 让 `kernel_main` 重新进入登录流程。
  各命令实现分散在 `commands.c`（基础命令）与 `cmd_ramfs.c` / `cmd_disk.c` /
  `cmd_fat.c` / `cmd_time.c`（后续增量功能），命令表统一在 `commands.c` 末尾追加。
- 会话循环：`kernel_main` 末尾为 `for (;;) { login_screen(); shell_run(); }`，
  进入循环之前完成 `ata_init()` + `users_load()` 与 `[ATA]` 日志。

## 九、文件职责速查

| 文件 | 职责 |
| --- | --- |
| `kernel/version.h` | 统一版本号宏（banner / uname / 登录横幅 / GRUB 菜单） |
| `boot/boot.asm` | Multiboot2 头、32->64 位入口、临时页表、16KB 栈 |
| `kernel/gdt.c` `paging.c` | 64 位 GDT、4 级页表与 CR3 |
| `kernel/idt.c` `interrupt.asm` `isr.c` `pic.c` | 中断门、stub、分发、8259A 重映射 |
| `kernel/console.c` | 行编辑器（共享静态缓冲） |
| `drivers/vga.c` `keyboard.c` | 彩色文本输出、PS/2 键盘 IRQ1 |
| `drivers/vmx.c` `vmx.h` | M47：Intel VT-x 能力探测 + VMXON/VMXOFF 试运行 |
| `drivers/pit.c` | PIT 100Hz 计数器（uptime / date / 日志 tick） |
| `drivers/ata.c` `ata.h` | ATA PIO 读写扇区、主/从盘探测、`diskinfo` |
| `users/users.c` `login.c` | 内存态账户表、FNV-1a 哈希、登录界面与 3 次失败重来 |
| `users/users_persist.c` | 账户表序列化到 LBA 200-207（8 扇区 / 4KB） |
| `shell/shell.c` `commands.c` | 彩色提示符、统一输出宏、76 条命令表 |
| `shell/cmd_ramfs.c` | `ls/cd/pwd/cat/mkdir/touch/rm`（ramfs） |
| `shell/cmd_disk.c` | `diskinfo`（ATA 磁盘与持久化扇区） |
| `shell/cmd_fat.c` | `fatmount/fatls/fatcat`（FAT16 只读） |
| `fs/ramfs.c` `ramfs.h` | 内存文件系统：inode 树、路径解析、home 写权限；`/bin`、`/lib` 公开只读 |
| `fs/fat16.c` `fat16.h` | FAT16 只读：BPB 解析、8.3 名、簇链跟随 |
| `mm/heap.c` `heap.h` | 2MB 静态池 first-fit 堆（合并、越界/重复 free 报错） |
| `arch/cpuinfo.c` | CPUID 采集（vendor / brand / family-model-stepping / 特性） |
| `kernel/klog.c` `history.c` | 内核日志环（128 槽）、Shell 历史召回 |
| `kernel/task.c` `task.h` | M4 进程与调度：TCB、引导帧、时钟抢占、环形轮转、异常杀任务 |
| `kernel/task_switch.asm` | M4 `zh_sched_enter` / `zh_sched_leave` / `zh_resume_frame`（按中断帧换人） |
| `kernel/vmm.c` `vmm.h` | 进程地址空间：每进程 PML4/PDPT/PD/32×PT、64MB 低窗口 + 64MB 堆、4KB 页映射、CR3 切换、fork 整页克隆 |
| `kernel/string.c` | freestanding `memcpy` / `memset`，供编译器生成的结构体拷贝和大块清零使用 |
| `kernel/elf.c` `elf.h` | M6 ELF64 装载器：头校验、PT_LOAD 逐段映射拷贝、.bss 清零、取 e_entry；N4 ET_DYN + AT_PHDR/PT_INTERP 记录 |
| `kernel/tss.c` `tss.h` | M1 7 项 GDT + 64 位 TSS（RSP0 每任务重写） |
| `kernel/ring3.asm` `ring3.h` | M2 进 ring3 保存内核现场 / `usermode_resume` 回内核 |
| `kernel/usermode.c` | M1 ring3 自检：拼机器码、页表 U/S 置位、iretq 降权 |
| `kernel/syscall.c` `syscall.h` | M2 `int 0x80`：write/ticks/exit/cpl（M4 加 putc/sleep） |
| `mm/phys.c` `phys.h` | M3 Multiboot2 内存图 + 4KB 页帧位图分配器 |
| `shell/cmd_user.c` `cmd_syscall.c` `cmd_memmap.c` `cmd_task.c` `cmd_vmm.c` `cmd_elf.c` | `ring3` / `syscall` / `memmap` / `tasks,taskrun` / `vmspace` / `elf` |
| `kernel/kernel.c` | 初始化各子系统，最后进入登录 + Shell 循环 |
| `build.sh` / `setup.sh` / `check.sh` | 构建 ISO / 配置环境 / 环境体检 |
| `启动虚拟机.cmd` / `build/vbox_start.ps1` | Windows 一键启动 VirtualBox 测试机：重挂最新 ISO 到 IDE 的 DVD 位再 `startvm`（`-DryRun` 只打印命令） |

---

## 最近更新：N6 批次 2（2026-11-28）

- 新增 26 个 syscall：`readv` / `ioctl` / `fcntl` / `dup` / `dup2` / `getcwd` / `statfs` /
  `fstatfs` / `mincore` / `capget` / `capset` / `getppid` / `getrlimit` / `setrlimit` /
  `sched_getparam` / `sched_get/setscheduler` / `personality` / `time` / `gettimeofday` /
  `membarrier` / `msync` / `flock` / `ftruncate` / `truncate` / `fallocate` / `mremap`。
  `mremap` 故意回 `ENOSYS`，让 glibc 的 `realloc` 走 malloc+copy 退路。
- 验收命令 `elf n6sys`（`user/n6sys.c`，全部走 `syscall(NR_xxx)` 直调）：
  QEMU 与 VirtualBox 双环境同一份输出，`N6 PASS: readv/ioctl/fcntl/getcwd/statfs/mincore/cap/rlimit/time`。
- 修掉"4KB 栈装不下 glibc"的老问题：`task_create_elf_common()` 原来按程序名前缀白名单给 64KB 栈，
  新程序忘了登记就只分一页，崩在 ld.so 的 `rip=0x4030a82a`、`cr2=0x43fffecf`。判定改成
  "只要带 `PT_INTERP` 就给 64KB"，静态 `glibcdemo` 走原来的名字分支。
- `dup` / `F_DUPFD` 现在从 fd 3 起分配，不再把 0/1/2 的隐式控制台抢掉。
- **fd 表从 32 扩到 128**（`ZH_MAX_FDS`）：Chromium 启动要 100+ 个 fd，
  原来第 30 个 open 就 EMFILE。验收里连续开 100 个，最后一个 fd 是 99。
- **加了伪设备** `ZH_FD_DEV`：`/dev/null`（读回 0、写吃掉）、`/dev/zero`（回全零页）、
  `/dev/urandom`（RDTSC+xorshift64*，不用 RDRAND）、`/dev/shm/<name>`
  （等同 memfd 的匿名节点）。`open` 在 ramfs 之前拦截这四条路径。
- 本版 ISO：**22,194,176 字节，MD5 `0f0ee9f9c39e598ff496e24916d6d2ed`**。
- N6 剩余的大头写在 `docs/Chromium原生路线.md` 末尾：文件页按需映射、1GB → 48-bit 用户空间、
  可写文件系统 / `/dev/shm` / `/proc`、fd 表扩容、多进程沙箱。

## 最近更新：N6 批次 4（2026-11-28）

- **磁盘 pak 通路**：`build/n6/pack.py` 把目录打成单文件镜像（`ZHPAK001` + 条目表 + 512 对齐），
  `fs/pakfs.c` 挂载时**只建 ramfs 节点、一个字节的内容都不读**。节点新增
  `on_disk / disk_lba / disk_off`，`ramfs_node_read_at` 现场按扇区发
  `ata_read_sector_slave`。216MB 的 chrome 目录这样常驻内存为 0。
- 验收命令 `elf pak`（第二块盘 IDE0 slave，LBA 0）：
  `mounted files: 2`、`hello.txt 20 字节内容正确`、`big.bin` 1MB 偏移 100000 读到 96（want 96），
  QEMU 输出 `N6 PASS: pak mount + disk-backed read`。
- **修掉 ATA PIO 的老 bug**：`ata_insw` 原来用 `rep insw`，实测只搬回第一个字、其余是栈垃圾。
  内核以前从没读过磁盘内容（ISO 由 BIOS 引导），所以一直没暴露。改成逐字 `inw` 后数据才正确。
- `ramfs_register_dir()`：内核态建目录跳过普通用户权限。`elf pak` 时 shell 用户是 zh，
  根目录对 uid=1000 不可写，`ramfs_mkdir("/chrome")` 会返回 PERM。
- **N6.1（mmap 文件页按需）试过但回滚**：ld.so 用 `MAP_FIXED` 把同一个 .so 的段拼到与
  `elf_load_at` 预装段重叠的地址，按需映射无论清页还是保留旧页，第一次访问都会读到别的段的
  文件偏移（实测 `cr2=0x40040358` / `cr2=0`）。`linux_mmap` 的文件分支保持逐页预拷贝；
  文件页按需只能用在 ELF 装载路径（下一步 `elf_load_from_node`）。
- 本版 ISO：**22,216,704 字节，MD5 `edbefda2031ef49bbbaeb4c23a265ed4`**。

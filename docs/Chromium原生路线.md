# zh_OS 原生 Chromium 长期路线

- 项目：zh_OS 1.0（x86_64，freestanding C + NASM）
- 决策日期：2026-11-22
- 决策：**放弃以远程 Edge 作为主线，改为原生 Chromium 长期路线。**
- 远程 Edge PoC 的处理：**已于 2026-11-29 全部删除**（`drivers/rfb.c/.h`、桌面 Edge 应用、宿主 RFB 服务脚本与截图），不再保留备份。
- 目标：Chromium 进程真正运行在 zh_OS 上，不依赖宿主机、不依赖远程桌面；Edge 品牌、微软账号、同步和 Copilot 不在目标内。

---

## 1. 先说清楚“原生”的含义

“原生”在这里不是“把 Chromium 源码改写成 zh_OS 私有 API”，而是：

1. Chromium 的二进制和渲染进程在 zh_OS 的 CPU 上执行；
2. 网页解析、JavaScript、排版、网络请求都由 zh_OS 内的 Chromium 完成；
3. 宿主机只负责构建和调试，不参与运行时；
4. 关机后不依赖 Windows、WSL、Edge 或任何远程服务。

在这个定义下，路线分两层：

| 层级 | 做法 | 定位 |
|---|---|---|
| A2 Linux ABI 兼容层 | zh_OS 实现 Linux x86_64 系统调用、ELF、glibc 所需语义，直接运行上游 Chromium Linux 构建 | **先走这条**，最快得到真实 Chromium |
| A1 Chromium 平台层原生移植 | 把 Chromium 的 `base`、`net`、`Ozone` 等平台适配改成 zh_OS 原生接口 | A2 跑通后再做，工作量和风险更高 |

A2 不是“远程浏览器”，也不是“虚拟机里跑 Linux”；Chromium 进程和 zh_OS 内核直接交互。它仍然是原生执行，只是系统调用 ABI 采用 Linux 兼容形态。

---

## 2. 为什么不能直接拉 Chromium 源码

当前 zh_OS 的用户态平台与 Chromium 的要求不在一个量级：

| 能力 | 当前 zh_OS | Chromium 最低要求 |
|---|---|---|
| 系统调用 | `int 0x80`，3 个参数，私有调用号 | x86_64 `syscall`，6 个参数，Linux 调用号 |
| 任务 | `TASK_MAX=4`，无 pthread | 数十到数百线程，`clone`/`futex`/TLS |
| ELF | 只支持 `ET_EXEC` | `ET_DYN`、`ld.so`、重定位、`dlopen` |
| 内存 | 每进程 2MB 窗口，无通用 `mmap` | 数 GB 虚拟地址空间、文件映射、共享内存 |
| 文件 | ramfs/ext2/FAT16 的最小接口 | `openat`、`statx`、`getdents64`、`memfd`、`/proc` |
| 网络 | 自定义 TCP/TLS 客户端 | BSD socket、IPv6、epoll、TLS 1.3、HTTP/2 |
| 图形 | 内核态 framebuffer 合成器 | Skia、共享 surface、Wayland/X11、输入法 |
| 字体 | 8×16 ASCII 点阵 | FreeType、HarfBuzz、ICU、CJK 字体 |

所以第一步不是 `git clone chromium`，而是先把“能运行一个 Linux 用户态程序”的地基做出来。直接导入 Chromium 只会得到几万个编译/链接错误，无法形成反馈环。

---

## 3. 总体架构

```
┌─────────────────────────────────────────────────────────────┐
│ Chromium (Linux x86_64 build, Ozone/Wayland later)          │
│  ├─ browser process                                         │
│  ├─ renderer / GPU / network / utility processes            │
│  └─ glibc or musl + libc++ + ICU + Skia + BoringSSL         │
├─────────────────────────────────────────────────────────────┤
│ Linux ABI personality (zh_OS native kernel module)          │
│  ├─ syscall/sysret entry, 6 args, Linux numbers             │
│  ├─ clone/futex/TLS/arch_prctl                              │
│  ├─ mmap/mprotect/munmap/brk                                │
│  ├─ openat/read/write/statx/getdents64/epoll/socket         │
│  └─ /proc, /dev, memfd, shared memory                       │
├─────────────────────────────────────────────────────────────┤
│ zh_OS kernel                                                │
│  ├─ VMM / physical frames / demand paging / COW             │
│  ├─ scheduler / signals / task and thread model             │
│  ├─ VFS / ext2 / FAT16 / page cache                         │
│  ├─ e1000 / TCP/UDP / DNS                                   │
│  └─ framebuffer / input / timer                             │
└─────────────────────────────────────────────────────────────
```

图形层先走 **Chromium Ozone headless**（无窗口，输出 DOM/截图），再走 **Ozone/Wayland**。zh_OS 需要一个最小 Wayland compositor，负责 surface、共享内存、键盘鼠标和窗口装饰；这比直接改 Chromium Views 更可控。

---

## 4. Gate 计划

每个 Gate 都是硬门槛，不通过不进入下一阶段。当前状态以本文件更新日为准。

| Gate | 目标 | 验收标准 | 状态 |
|---|---|---|---|
| N0 | 路线冻结 | 远程 PoC 停止迭代；本文件入库；旧 ISO/截图保留 | 完成 |
| N1 | Linux 系统调用地基 | ring3 用 `syscall` 指令完成 `write`/`getpid`/`mmap` 最小调用并正确返回；`int 0x80` 旧路径不回归 | 已完成：N1.1/N1.2/N1.3 |
| N2 | 任务与线程 | 64+ 任务/线程；`clone`、`futex`、每线程 TLS、`arch_prctl`；pthread 创建/join 测试通过 | 核心已完成：N2.1-N2.4；真实 glibc pthread 留到 N4 验证 |
| N3 | 内存与文件 | `mmap` 匿名/文件映射、`munmap`、`mprotect`、`brk`；`openat`、`read`、`write`、`statx`、`getdents64`、`memfd_create`、`/proc/self/maps` | 已完成：N3.1 内存 + N3.2 文件核心；细节限制见 N3 记录 |
| N4 | 动态用户态 | `ET_DYN`、`ld.so` 类加载、GOT/PLT 重定位、TLS、构造函数；静态 musl 程序和动态 glibc 程序都能跑 | N4.1 已完成：ET_DYN static PIE + `R_X86_64_RELATIVE`；N4.2a 已完成：Linux 初始栈；N4.2b1 已完成：`PT_INTERP` 装载/交棒（测试 interp）；N4.2b2a 已完成：真实静态 glibc 程序跑进 `main()` 并返回 0；N4.2b2b1 已完成：用户窗口扩到 4MB + 4MB 堆；N4.2b2b2 已完成：真 `ld.so` 装载真 `libc.so.6`，动态 glibc 程序 `main()` 返回并干净退出 |
| N5 | 运行时与网络 | 动态 glibc 多线程/信号/`execve` 闭环；BSD socket、TCP/UDP、IPv6、`epoll`、DNS、TLS 1.3；能取 `https://example.com` | N5.1 已完成：动态 glibc `pthread_create/join`；N5.2a 已完成：64MB+64MB 固定窗口 + 默认 8MB 线程栈；N5.2b 已完成：PTE 页表惰性分配；N5.2c 已完成：1GB arena（低 64MB + 960MB 堆）+ 2bit/页位图；N5.2d 已完成：16TB 起 2TB 高区 + VMA 链表 + 1GB/2GB PROT_NONE 保留；**N5.3 已完成：Linux `execve` 把动态 glibc 程序经 `ld.so` 送进 `main()`，`fork`+`wait4` 收尸闭环**；**N5.4a 已完成：ring3 BSD socket + 真实客户端 TCP 收发**；**N5.4b 已完成：UDP + DNS，glibc `getaddrinfo` 能解析域名**；**N5.4c 已完成：epoll + eventfd，Chromium 的 message loop 有底座了**；**N5.4d 已完成：timerfd + 真信号投递（rt_sigframe/rt_sigreturn），定时器与崩溃处理有底座了**；**N5.5 已完成：getrandom/prctl/affinity/sysinfo/getres/sleep/faccessat/dup3/ppoll + pipe2，Chromium 启动前置面齐了**（TLS 改由 Chromium 自带的 BoringSSL 负责，不再自研；自研 TLS 降级为可选） |
| N6 | headless Chromium | 上游 `chrome-headless-shell` 在 zh_OS 内启动，`--dump-dom https://example.com` 输出正确 DOM，`--screenshot` 生成 PNG | 未开始 |
| N7 | 有界面 Chromium | Chromium Ozone/Wayland 连接 zh_OS compositor；地址栏、标签页、滚动、键鼠、中文显示可用 | 未开始 |
| N8 | 日常可用 | 多进程/沙箱、下载、Cookie、书签、历史、设置、崩溃恢复；10 个固定 URL 全部通过 | 未开始 |

现实预期：N1-N4 是平台工程，N5-N6 才看到“Chromium 启动”，N7 才谈得上“像 Edge 一样用”。这不是下一版功能，而是跨版本的长期项目。

---

## 5. 第一步：N1.1 系统调用门

现在立刻做的不是 Chromium，而是把系统调用入口换成 x86_64 形态：

1. 新增 `syscall` 指令入口，设置 `IA32_STAR`、`IA32_LSTAR`、`IA32_FMASK`、`EFER.SCE`；
2. 入口保存用户 `rip/rsp/rflags`，切到当前任务内核栈，构造与现有 `struct regs` 兼容的帧；
3. 扩展参数读取：`rdi`、`rsi`、`rdx`、`r10`、`r8`、`r9`，返回值写回 `rax`；
4. 保留现有 `int 0x80` 分发作为兼容路径，先不删除；
5. 新增一个 ring3 测试程序：用 `syscall` 调用 `write`、`getpid`、`ticks`，打印结果后 `exit`；
6. 在 QEMU 和 VirtualBox 双环境跑通，旧 `syscall`/`fork`/`exec` 回归不退化。

验收输出应类似：

```
[syscall64] write -> 24
[syscall64] getpid -> 3
[syscall64] ticks -> 12345
[syscall64] PASS
```

### N1.2 紧随其后

- 每任务 syscall 暂存区（不能用一个全局变量，阻塞系统调用切换任务会串帧）；
- 任务槽从 4 扩到 64，TCB 动态分配或静态池扩容；
- `clone` 的最小线程语义：共享地址空间、独立栈、独立 TLS；
- `futex` 的 wait/wake 最小实现，先支持 pthread mutex/condvar。

### N1.1 验收记录（2026-11-22）

已落地：

- `kernel/syscall64_entry.asm`：x86_64 `syscall` 入口，切到当前任务内核栈，构造与 `struct regs` 一致的帧；
- `kernel/syscall64.c`：`IA32_STAR`、`IA32_LSTAR`、`IA32_FMASK`、`EFER.SCE` 初始化，复用现有调用号分发；
- `syscall64` 命令：ring3 用 `syscall` 调 `write`、`ticks`、`cpl`、`exit`；
- `TASK_MAX` 仍是 4，`int 0x80` 旧路径保留。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N1.1 PASS`，write 42 字节，cpl=3，旧 `syscall` int 0x80 仍 PASS | `build/m25_verify/n1_1_syscall64.png`、`n1_1_qemu_int80.png` |
| VirtualBox（640×480，headless） | `N1.1 PASS`，write 42 字节，cpl=3 | `build/m25_verify/n1_1_vbox_syscall64.png` |

ISO 备份：`build/zh_OS-1.0-n1_1-syscall64.iso`，MD5 `21EFD3D69AF81039294B757B9890A1FD`。

当前限制：syscall 入口的用户现场还是全局暂存，只适合单 CPU、单线程自检；进入 N1.2 后必须改成每任务字段，并同时把任务槽扩到 64。

### N1.2 验收记录（2026-11-22）

已落地：

- `TASK_MAX` 从 4 扩到 64，用户 2MB 窗口改为 `g_user_windows[64]` 懒分配；
- `task_t` 增加 `syscall_rsp / syscall_rip / syscall_rflags`，任务切换用 `save_syscall_ctx()` / `load_syscall_ctx()` 在 TCB 与汇编全局槽之间搬运；
- `syscall64_kstack` 随任务内核栈切换；
- 新增 `syscall64` 的姊妹命令 `syscall64task`：用真实 `task_create` 建 TCB，在 2MB 用户窗口执行 `write`，再走 `sys_exit -> task_exit -> shell`。

首轮失败与修复：`task_create` 老路径不建独立地址空间，`space_ready=false`，但仍有自己的 `user_base`；`task_user_window_current()` 原来直接返回 0，导致 `copy_from_user` 把用户缓冲区判成越界。改为对合法 `g_current` 直接返回 `user_base`，`space_ready` 只表示是否独立 CR3。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N1.2 PASS`，write 42 字节，cpl=3，task 退出回 shell；同屏 `N1.1 PASS`、`int 0x80` 仍 PASS | `build/m25_verify/n1_2_qemu_syscall64task.png` |
| VirtualBox（640×480，headless） | `N1.2 PASS`，write 42 字节，cpl=3 | `build/m25_verify/n1_2_vbox_syscall64task.png` |

ISO 备份：`build/zh_OS-1.0-n1_2-syscall64task.iso`，MD5 `6C2A846C6BB2A38A4A14FC59C7B20E0E`。

仍未完成：`clone`、`futex`、每线程 TLS、`arch_prctl` 和 Linux 调用号表；这些属于 N2/N1 的剩余部分。

### N1.3 验收记录（2026-11-22）

已落地：

- `syscall64_dispatch()` 增加 Linux ABI 模式，只在新命令 `syscall64linux` 中启用，旧 `syscall64` 继续使用 zh_OS 私有号；
- Linux 号表先覆盖 `write=1`、`getpid=39`、`mmap=9`、`exit=60`，参数按 System V AMD64 ABI 走 `rdi/rsi/rdx/r10/r8/r9`；
- `mmap` 最小实现：只接受匿名 `MAP_PRIVATE|MAP_ANONYMOUS`，在任务 2MB 用户窗口的 1MB 偏移处返回地址；独立地址空间会实际分配 4KB 页并写入页表，老 `task_create` 路径直接使用已映射的大页；
- `syscall64linux` 自检在真实 TCB 里依次调用 write/getpid/mmap，再从 ring3 往 mmap 页写 `0x5A5A5A5A` 并读回。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N1.3 PASS`，write 36 字节、getpid=0、mmap 指针合法、用户写读回标记一致；同屏 N1.1/N1.2 仍 PASS | `build/m25_verify/n1_3_qemu_syscall64linux.png` |
| VirtualBox（640×480，headless） | `N1.3 PASS`，同上 | `build/m25_verify/n1_3_vbox_syscall64linux.png` |

ISO 备份：`build/zh_OS-1.0-n1_3-linuxabi.iso`，MD5 `51408BECF5B3754AEB4713E137F8CD4E`。

当前限制：mmap 仍只支持窗口内固定地址，不支持任意地址、`MAP_FIXED`、文件映射和 `munmap/mprotect`；这些要在 N2 的地址空间扩展里补。

### N2.1 验收记录（2026-11-22）

已落地：

- `task_clone_current()`：新线程 TCB 不复制页表，直接继承父线程的 CR3 / `user_base`；只复制 22 qword 中断帧，把 `rax` 置 0、`rsp` 换成调用者给的线程栈。
- Linux 号 `clone=56` 接进 `syscall64_dispatch`；参数按 Linux `clone(flags, stack, ptid, ctid, tls)` 读取。
- 线程 TCB 新增 `tgid`、`is_thread`、`fs_base`、`clear_child_tid`；`space_ready=0` 表示“不拥有页表”，退出时不能回收父线程地址空间。
- 新增 `syscall64thread` 自检：父线程 `clone(CLONE_VM|...SYSVSEM)`，子线程在共享窗口 `res[4]` 写 flag 后 exit；父线程 sleep 后读 flag。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N2.1 PASS`，child tid=1，seen flag=0x600DF00D，threads created=1，ctid 被退出清零；N1.1/N1.2/N1.3 同屏仍 PASS | `build/m25_verify/n2_1_qemu_syscall64thread.png` |
| VirtualBox（640×480，headless） | `N2.1 PASS`，同上 | `build/m25_verify/n2_1_vbox_syscall64thread.png` |

ISO 备份：`build/zh_OS-1.0-n2_1-clonethread.iso`，MD5 `2983F4B318E6140303683BE69ECC622B`。

仍未完成：`futex`、每线程 TLS 的 FS 基址切换、`arch_prctl`、fd/信号表真正共享；这些在 N2.2/N2.3 已继续推进，剩余项见文末。

### N2.2 验收记录（2026-11-22）

已落地：

- `TASK_FUTEX` 状态、TCB 的 `futex_addr / futex_waiting`；
- `task_futex_wait_current()`：校验用户字，值不匹配返回 `-EAGAIN`，匹配则保存中断帧、标 `TASK_FUTEX`、`schedule_away()`；
- `task_futex_wake()`：按用户地址把等待线程改回 `READY`，并把其帧的 `rax` 写 0；
- Linux 号 `futex=202`，支持 `FUTEX_WAIT`（op 0）与 `FUTEX_WAKE`（op 1），忽略 `FUTEX_PRIVATE_FLAG`；
- `syscall64futex` 自检：`clone` 子线程先写 ready，再 `FUTEX_WAIT(var,0)` 阻塞；父线程 sleep 后把 var 写 1 并 `FUTEX_WAKE(var,1)`，子线程醒来写 flag。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N2.2 PASS`，child tid=1，woken flag=0xF00DF00D；N1/N2.1 同屏仍 PASS | `build/m25_verify/n2_2_qemu_syscall64futex.png` |
| VirtualBox（640×480，headless） | `N2.2 PASS`，同上 | `build/m25_verify/n2_2_vbox_syscall64futex.png` |

### N2.3 验收记录（2026-11-22）

已落地：

- TCB 增加 `fs_base`；任务切换在 `sched_tick()` / `schedule_away()` / `task_run_all()` 里保存旧线程的 `IA32_FS_BASE`（MSR `0xC0000100`）并加载新线程的值；
- `arch_prctl(ARCH_SET_FS)` 同时写 TCB 和当前 CPU 的 FS 基址；`ARCH_GET_FS` 把值写回用户缓冲区；
- `clone` 的 `tls` 参数写入子线程 `fs_base`，调度时自动生效；
- `syscall64tls` 自检：`ARCH_SET_FS` 指向 TLS 页，用户态 `mov eax, fs:[0]` 读回 `0x11223344`，再用 `ARCH_GET_FS` 读回基址。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N2.3 PASS`，fs:[0]=0x11223344，GET_FS=0x1A00000 | `build/m25_verify/n2_3_qemu_syscall64tls.png` |
| VirtualBox（640×480，headless） | `N2.3 PASS`，同上 | `build/m25_verify/n2_3_vbox_syscall64tls.png` |

ISO 备份：`build/zh_OS-1.0-n2_3-threadtls.iso`（N2.3 基础版，MD5 `C9502A2A7E6ED6FA1958F45F791E0334`）、`build/zh_OS-1.0-n2_3-join.iso`（含 CLEARTID join，MD5 `E0C7C837EBF8C905F5B5D421ECEA630F`）。

### N2.4 验收记录（2026-11-22）

已落地：

- TCB 的 fd 表从内嵌数组改成 `fd_storage[ZH_MAX_FDS] + zfile_t *fds`：进程创建时指向自己的后备表，`clone(CLONE_FILES)` 的线程直接指向父线程表；
- 信号 handler 同样改成 `sig_handler_storage[ZH_SIG_MAX] + uint64_t *sig_handler`，`CLONE_SIGHAND` 的线程共享同一张表；
- `ZH_MAX_FDS` 从 8 扩到 32；
- fork 仍复制 fd 表内容，线程才是真正共享指针；
- `syscall64thread` 增加指针相等检查并打印 `shared fd table / shared sighand`。

结果：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N2.1 PASS`，`shared fd table : yes (CLONE_FILES)`、`shared sighand : yes (CLONE_SIGHAND)`、ctid=0 | `build/m25_verify/n2_1_qemu_syscall64thread.png` |
| VirtualBox（640×480，headless） | 同上 | `build/m25_verify/n2_1_vbox_syscall64thread.png` |

ISO 备份：`build/zh_OS-1.0-n2_4-sharedtables.iso`，MD5 `B0BE934E6CDC6D6ECB37A05BABF1F85C`。

N2 的核心 ABI 已齐：clone、futex、TLS/arch_prctl、CLEARTID join、共享 fd/sighand。真实 glibc `pthread_create/join` 还要等 N4 的 libc/动态用户态，不能在这里假装已经跑过。

### N3.1 验收记录：内存（2026-11-22）

已落地：

- `kernel/vmm.h` 增加第二段 2MB 用户堆窗口：`VMM_USER_HEAP_BASE=0x40200000`，`vmm_space_t` 增加 `heap_pt_pa / heap_top / heap_desire[512]`；
- `vmm_space_create` 分配第五张页表帧 `heap_pt_pa`，`pd[1]` 指向它；`vmm_space_clone / destroy / map / probe / want / COW` 全部识别两段窗口；
- `vmm_heap_alloc / vmm_heap_brk / vmm_unmap_range / vmm_protect_range`：匿名堆只登记按需页，第一次访问才分配物理帧；
- `vmm_page_fault` 的地址范围检查从 `VMM_USER_SPAN` 扩到 `VMM_USER_TOTAL_SPAN`，堆窗口缺页也能落到 `vmm_demand_fault_here`；
- `kernel/task.c` 增加 `vmm_current_space_ptr()`，让 `mmap/brk` 改 TCB 里的真实 `heap_top`，而不是一份副本；
- Linux ABI 增加 `mmap=9`（匿名 + 文件）、`mprotect=10`、`munmap=11`、`brk=12`；
- `syscall.c` 的 `user_ptr_ok` 现在同时接受主窗口与堆窗口，否则 `read/write` 无法处理 Chromium 的堆缓冲。

N3.1 自检 `syscall64mmap`：`task_create_va` 建独立四层页表进程，`mmap(8192)` 返回 `0x40200000`，两页分别写 `0xDEADBEEF/0xCAFEBABE` 并读回；`brk(0)=0x40202000`；`mprotect` 改只读后仍可读；`munmap` 成功。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N3 PASS`，mmap ptr=1075838976，page0/page1 标记正确，brk=1075847168，mprotect/munmap=0 | `build/m25_verify/n3_qemu_syscall64mmap.png` |
| VirtualBox（640×480，headless） | `N3 PASS`，同上 | `build/m25_verify/n3_vbox_syscall64mmap.png` |

### N3.2 验收记录：文件与 mmap（2026-11-22）

已落地：

- Linux ABI 增加 `read=0`、`close=3`、`lseek=8`、`openat=257`、`getdents64=217`、`statx=332`、`memfd_create=319`；
- `openat` 支持 `O_CREAT/O_TRUNC/O_DIRECTORY`，普通文件走 `file_open/file_creat`，目录走新增的 `file_open_dir`；
- `write` 对 fd>=3 走 `file_append`；`lseek` 直接改 `zfile_t.off`；`statx` 按 Linux `struct statx` 偏移填 `mask/nlink/mode/ino/size/blocks`；
- `getdents64` 直接遍历目录节点 `children`，输出 `linux_dirent64` 头 + 名字；
- `memfd_create` 新增 `ramfs_create_anon_file()` + `file_create_anon()`，匿名节点只由 fd 持有，不挂目录树；
- 文件 mmap：`mmap(fd, off)` 把文件内容按页拷进新物理页再建 PTE；`/proc/self/maps` 先返回一个格式正确的最小合成 maps 文件。

N3.2 自检 `syscall64file` / `syscall64memfd`：

- `syscall64file`：openat create/write/lseek/read/close/statx/getdents64，再对同一文件做 `mmap` 文件映射并读回首 dword，最后 open/read/close `/proc/self/maps`；
- `syscall64memfd`：memfd_create + write/lseek/read/close。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N3 FILE PASS`（open fd=0，write/read=14，statx size=14，getdents=32，file mmap mark=1713386318，proc read=128）；`N3 MEMFD PASS` | `build/m25_verify/n3_qemu_syscall64file.png`、`n3_qemu_syscall64memfd.png` |
| VirtualBox（640×480，headless） | 同上，`N3 FILE PASS` + `N3 MEMFD PASS` | `build/m25_verify/n3_vbox_syscall64file.png`、`n3_vbox_syscall64memfd.png` |

ISO 备份：`build/zh_OS-1.0-n3-memfiles.iso`，MD5 `5F3C79DA1E36B9FA29F311196FE397B8`。

N3 当前限制（不装成完成品）：

- 文件写是 append 语义，`pwrite`/随机写/`ftruncate` 还没做；
- `statx` 只填基础统计，时间戳、设备号、mount id 仍为零；
- `/proc/self/maps` 是合成文本，不是从真实页表遍历生成；
- 文件 mmap 没有做 MAP_PRIVATE 的写时复制，写文件映射页会直接改页缓存副本；
- memfd 还没接 seals、共享内存和 `memfd_create` 的命名/CLOEXEC 语义；
- `clone3`、`rseq`、`epoll`、socket 仍属于 N4/N5。

### N4.1 验收记录：ET_DYN / static PIE（2026-11-22）

已落地：

- `elf_load_into()` 接受 `ET_DYN`，在 `VMM_USER_BASE` 上加 `load_bias`；段边界改按 PIE 的相对 `p_vaddr` 检查；
- 解析 `PT_DYNAMIC`，遍历 `DT_RELA/DT_RELASZ` 和 `DT_REL/DT_RELSZ`，内核自己处理 `R_X86_64_RELATIVE`；
- `R_X86_64_IRELATIVE`、`DT_NEEDED`、`DT_JMPREL/PLTRELSZ` 及 `PT_INTERP` 明确报错，留给 N4.2 的 ld.so，不静默跑错；
- 新增 `user/piedemo.c`：`-fPIE -pie --no-dynamic-linker` 链接到 0，里面放一个函数指针，链接器必须生成 `.rela.dyn`；内核不改指针，调用就会跳错；
- `build.sh` 为 `piedemo` 单独走 PIE 编译/链接路径，其余用户程序仍是固定地址 `ET_EXEC`；
- 新增 `elf pie` 命令；普通 ELF 任务现在可由 `syscall64_set_linux_abi(1)` 切到 Linux 号表；
- 修复 `sys_write()` 在任务 CR3 下直接访问线性帧缓冲 `0xfd000000` 导致的 #PF：先把用户串拷进内核栈，再切到内核 CR3 输出，最后切回任务 CR3。

N4.1 自检 `elf pie`：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.1 PASS`，ET_DYN=1，bias=0x40000000，entry=0x40001010，relocs=1，unsupported=0，exit 0，faults=0 | `build/m25_verify/n4_qemu_elfpie.png` |
| VirtualBox（640×480，headless） | 同上，`N4.1 PASS` | `build/m25_verify/n4_vbox_elfpie.png` |

ISO 备份：`build/zh_OS-1.0-n4-pie.iso`，MD5 `96B6AE777D2B80DD2912938E9B6C3057`。

N4.1 当前限制（不装成完成品）：

- 只支持 static PIE 的 `R_X86_64_RELATIVE`；GOT/PLT 的外部符号解析还没有；
- `PT_INTERP` 和 `DT_NEEDED` 还不装载 `ld.so` 与共享库；
- 还没有 Linux 启动栈的 `argc/argv/envp/auxv` 完整布局，因此真实 glibc 静态/动态程序还不能假设能直接跑；
- `DT_INIT_ARRAY`/构造函数由程序自己处理，内核装载器不调用。

### N4.2a 验收记录：Linux 初始栈（2026-11-22）

已落地：

- `elf_image_t` 增加 `phdr/phent/phnum/has_interp/interp[128]`；`AT_PHDR` 不再用文件偏移，而是找到包含 `e_phoff` 的 `PT_LOAD`，按 `bias + p_vaddr + (e_phoff - p_offset)` 算内存地址；`PT_INTERP` 路径会被记录，但仍明确拒绝，留给 N4.2b；
- `task.c` 新增 `build_linux_stack()`：栈页顶端往下留 `0x200` 字节，`rsp=0x401ffe00`，依次铺 `argc/argv/envp/auxv/argv[0]`；`AT_PAGESZ/AT_PHDR/AT_PHENT/AT_PHNUM/AT_ENTRY/AT_BASE/AT_EXECFN/AT_NULL` 都有真实值，`AT_BASE` 暂为 0；
- `task_create_elf()` 已接入 `build_linux_stack()`，普通 ELF 进程不再拿旧的 `0x401ffff8` 裸栈；
- `user/user.ld` 改为 `PHDRS { all PT_LOAD FILEHDR PHDRS; }`，ELF 头和程序头一起装进第一个 `PT_LOAD`，这样 `AT_PHDR` 真能读到内存里的 `phdr`；`hello/forkdemo/execdemo` 的入口随之变为 `0x40000080`；
- `vmm_space_create()` 现在把内核 PDPT 整套条目抄进任务 CR3，再覆盖用户窗口项；修掉任务里 `sys_write` 切到内核 CR3 打屏时 `0xfd000000` 帧缓冲缺映射的 #PF；
- 新增 `user/auxdemo.c`：`naked _start` 先把初始 `rsp` 交给 `aux_main`，逐项读 `argc/argv/envp/auxv`，并验证 `AT_PHDR` 指向的第一个 `p_type` 是 `PT_LOAD`；
- 新增 `elf aux` 命令；`build.sh` 把 `auxdemo` 加入嵌入清单。

N4.2a 自检 `elf aux`：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.2a PASS`，entry=0x40000080，phdr=0x40000040，phnum=1，用户程序打印 `N4.2a PASS`，exit 0，faults=0 | `build/m25_verify/n4_qemu_aux.png` |
| VirtualBox（640×480，headless） | 同上，`N4.2a PASS` | `build/m25_verify/n4_vbox_aux.png` |

同一轮 QEMU/VBox N1-N4 回归仍 PASS；另跑了 `elf`（hello）、`elf fork`、`elf exec`，三者在 QEMU 下均 PASS：

- `build/m25_verify/regress_elf_hello.png`
- `build/m25_verify/regress_elf_fork.png`
- `build/m25_verify/regress_elf_exec.png`

ISO 备份：`build/zh_OS-1.0-n4.2a-stack.iso`，MD5 `CC4BB32792FD4754245D692D5A7ABE3F`。

N4.2a 当时限制（部分已被 N4.2b1 接掉）：

- N4.2a 阶段 `PT_INTERP` 仍被拒绝；N4.2b1 已能装测试 interp，但真 `ld.so` 尚未装载；
- `execve` 路径还没有重建 Linux 初始栈；
- 用户 ELF 目前是一个 RWX 的 `PT_LOAD`（头和代码/数据同段），只为先把 `AT_PHDR` 跑通，后面要拆成 R/RX/RW 段；
- 没有 `AT_RANDOM`、`AT_HWCAP`、`AT_SYSINFO_EHDR`、`AT_PLATFORM` 等 glibc 早期初始化还会读的键；
- `auxdemo` 只验证布局，不验证 `ld.so` 的 `_dl_start`。

### N4.2b1 验收记录：PT_INTERP 交棒（2026-11-22）

已落地：

- `elf_image_t` 增加 `load_base/main_entry/interp_base/interp_entry`；`elf_load_into()` 不再一看到 `PT_INTERP` 就失败，而是记录路径和装载基址；
- `task_create_elf()` 改为公共实现 + 两个入口：旧入口仍不带 interpreter；新增 `task_create_elf_dyn()`，先装 main，再把 interp 装进同一个地址空间，boot 到 interp；
- `build_linux_stack()` 的 `AT_ENTRY` 用 main 的入口，`AT_BASE` 用 interp 的装载基址；这样 interpreter 能分清“我”和“主程序”；
- `user/dyn.ld` 用 `PT_INTERP` + 一个 `PT_LOAD` 生成带 interpreter 的 `dyndemo.elf`；`user/interp.ld` 把测试 interpreter 固定装在 `0x40080000`；
- 新增 `user/dyndemo.c`（只有 `.interp` 段和死循环入口，用来证明没跑到主程序）与 `user/interp.c`（naked `_start` 读初始栈，校验 `AT_BASE/AT_ENTRY/AT_PHDR`）；
- 新增 `elf dyn` 命令；build.sh 单独为 `dyndemo`/`interp` 走定制链接脚本。

N4.2b1 自检 `elf dyn`：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.2b PASS`，main entry=0x400000c0，interp base=0x40080000，interp entry=0x40080270，exit 0，faults=0 | `build/m25_verify/n4_qemu_dyn.png` |
| VirtualBox（640×480，headless） | 同上，`N4.2b PASS` | `build/m25_verify/n4_vbox_dyn.png` |

同轮 N1-N4 回归仍 PASS；`elf`/`elf fork`/`elf exec` 回归仍 PASS。

ISO 备份：`build/zh_OS-1.0-n4.2b-interp.iso`，MD5 `6C4C057B4F7B21B75BB8DCC48A2AF0C7`。

N4.2b1 当前限制（不装成完成品）：

- `interp` 是测试程序，不是真的 `ld.so`；它不解析 `DT_NEEDED`、不加载 libc、不做 GOT/PLT 符号解析；
- 主程序还是固定地址 `ET_EXEC`，interp 也是固定地址 `0x40080000`；
- 只支持一个 interpreter，未按路径从 VFS 打开 `/lib/interp.elf`；
- 用户地址窗口仍只有 2MB + 2MB 堆，装不下真实 libc/Chromium；
- `execve` 路径仍未重建 Linux 初始栈，也未处理动态 main。

### N4.2b2a 验收记录：真实静态 glibc（2026-11-22）

已落地：

- 新增 `user/glibcdemo.c`，用宿主机 gcc 静态链接：`-m64 -static -O2 -no-pie -Wl,-Ttext-segment=0x40000000 -Wl,-z,noexecstack`，生成 `build/glibcdemo.elf`（816888 字节，4 个 `PT_LOAD`，entry `0x400017a0`）；
- `elf glibc` 命令接入装载器；`task_create_elf_common()` 对 `gl` 开头程序额外映射 15 页，共 64KB 栈（`0x401f0000..0x401fe000`，顶部仍 `0x401ffe00`），普通 ELF 仍只给一页；
- `build_linux_stack()` 补 `AT_RANDOM=25` 与 16 字节非零随机区（`stack_va+0x180`）；glibc `__libc_start_main` 会直接解引用 `_dl_random`，缺这个键就 #PF `cr2=0`；
- `syscall64.c` 补 Linux `exit_group=231`、`set_tid_address=218`、`set_robust_list=273`、`rseq=334`（返回 `-ENOSYS` 走回退）、`clock_gettime=228`（PIT 100Hz uptime），并把 `readlinkat=267`、`prlimit64=302`、`getrandom=318` 明确返回 `-ENOSYS`，不再打印 unknown。

N4.2b2a 自检 `elf glibc`：

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.2b2a static glibc: linking libc.a, running __libc_start_main`；entry=0x400017a0，segments=4，pages=178；`N4.2b2a: static glibc reached main()`；`N4.2b2a PASS: static glibc reached main() and returned 0` | `build/m25_verify/n4_qemu_glibc.png` |
| VirtualBox（640×480，headless） | 同上，`N4.2b2a PASS` | `build/m25_verify/n4_vbox_glibc.png` |

同轮 QEMU/VBox N1-N4.2b1 回归仍 PASS，`elf`/`elf fork`/`elf exec` 未回归失败。

ISO 备份：`build/zh_OS-1.0-n4.2b2a-static-glibc.iso`，MD5 `06919B36B1A70CB2773404FF1A76F29B`。

N4.2b2a 当前限制：

- 这是**静态** glibc，不是真 `ld.so` + 共享库；`PT_INTERP` 仍只装测试 interp；
- 用户窗口 2MB 能塞 816KB 的静态 glibc，但真实 libc（约 2.1MB）+ ld.so 塞不下，下一步必须先扩用户 VA；
- `AT_RANDOM` 只是固定非零字节，不是密码学随机；`clock_gettime` 是 uptime，不是 RTC 墙钟；
- `DT_INIT_ARRAY`/构造函数仍未由内核处理，静态 glibc 自己跑通不代表共享库构造器链路完整。

### N4.2b2b1 验收记录：用户 VA 扩到 4MB + 4MB 堆（2026-11-22）

已落地：

- `VMM_USER_SPAN` 从 2MB 扩到 4MB（1024 个 4KB 页），`VMM_USER_HEAP_BASE` 从 `0x40200000` 移到 `0x40400000`，`VMM_USER_TOTAL_SPAN` 8MB；
- 低窗口和堆窗口各用 `phys_alloc_frames(2, 12)` 拿两张连续 PTE 页；PD[0]/PD[1] 指低窗口的两张，PD[2]/PD[3] 指堆窗口的两张；
- `VMM_ENTRIES` 改为 1024，`desire/heap_desire` 各 1024 字节；`zero_page()` 和 PDPT 复制循环仍按 512 项走，避免把一页写成两页；
- 新布局：低窗口 `0x40000000..0x403fffff`，堆 `0x40400000..0x407fffff`；栈顶仍是低窗口最后 4KB `0x403ff000`。

验收：`elf glibc` 在 QEMU/VirtualBox 双环境仍 `N4.2b2a PASS`；同轮 N1-N4.2b1 回归无 FAIL。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.2b2a PASS: static glibc reached main() and returned 0` | `build/m25_verify/n4_qemu_glibc.png` |
| VirtualBox（640×480，headless） | 同上 | `build/m25_verify/n4_vbox_glibc.png` |

ISO 备份：`build/zh_OS-1.0-n4.2b2b1-va4mb.iso`，MD5 `49A3959216697F1C6A0269E1687FD2B2`。

N4.2b2b1 当前限制：

- 4MB 低窗口能装下 libc（约 2.1MB）+ ld.so（约 0.2MB）+ 小测试程序，但还没真正装；
- 真实 `ld.so` 会把共享库映射到高地址（`0x7f...`），当前页表只覆盖 `0x40000000..0x407fffff`，要么让 ld.so 接受低地址，要么扩出高地址窗口；
- `elf_load_into()` 仍把所有 ET_DYN 的 bias 固定为 `0x40000000`，装第二个 ET_DYN（ld.so/libc）会重叠，需要改成“按指定 base 装载”；
- 文件 `mmap` 还忽略 `addr`，不支持 `MAP_FIXED`，ld.so 的段映射会失败。

---

### N4.2b2b2 验收记录：真 ld.so + 真 libc 跑通动态 glibc（2026-11-22）

已落地：

- 用户 VA 再扩到 8MB 低窗口 + 8MB 堆窗口（总 16MB），`VMM_USER_HEAP_BASE=0x40800000`，每段窗口 4 张连续 PTE 页，PD[0..3] / PD[4..7] 分别指向；
- `linux_mmap` 支持 `MAP_FIXED`：ld.so 可以把同一共享库的各个 LOAD 段固定在指定基址，不再被拆散；
- 补 `pread64`、`writev`，让 ld.so 能按显式偏移读 libc 并往 fd 2 打加载日志；
- 解析 `DT_RELR`，按 glibc 的 RELR 位图解码；真 ld.so 作为 interpreter 时，内核不再替它做 RELATIVE 重定位，避免函数指针被加两次基址；
- 文件 mmap 后按 `PT_LOAD` 的 `p_memsz > p_filesz` 清零 BSS 尾部。此前整文件映射会把 ELF 文件末尾的调试字符串带进 libc 的 `_IO_stdfile_1_lock`，导致 `puts` 误以为 stdout 锁被占用而永久 futex 等待；
- futex 地址校验覆盖低窗口和堆窗口；支持 `FUTEX_WAIT_PRIVATE` / `FUTEX_WAKE_PRIVATE` 的 private 位；补 `gettid`、`tgkill`、`rt_sigaction`、`rt_sigprocmask` 的最小实现；
- `elf so` 输出清理为验收版：只保留文件大小、entry/base 和最终 PASS，不再打印 trace / mmap log / 节点地址。

验收：`elf so` 在 QEMU 与 VirtualBox 双环境均进入 `main()`、打印动态 glibc 消息并干净退出 0；同轮 N1–N4.2b2a 全量回归无 FAIL。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.2b2b dynamic glibc: main() reached via ld.so`；`N4.2b2b2 PASS: real ld.so loaded and the dynamic program exited 0`；`calling fini` 依次走 main / libc / ld.so | `build/m25_verify/n4_probe.png` |
| VirtualBox（640×480，headless） | 同上，`N4.2b2b2 PASS` | `build/m25_verify/n4_vbox_so.png` |

ISO 备份：`build/zh_OS-1.0-n4.2b2b2-dynso.iso`，MD5 `E5297D42AE49C438AFD60CA3CBAF1218`。

N4.2b2b2 当前限制：

- 用户地址空间固定为 16MB（8MB 低窗口 + 8MB 堆），真实 Chromium 需要按 GB 计的保留区和更高地址，下一阶段必须改成动态 VMA + 多级页表按需映射；
- 只验证了单线程动态 glibc 的启动和退出；POSIX 线程、信号投递、完整 TLS/`clone3`、`rseq` 还没跑；
- 文件 mmap 的权限仍统一强制可写，`PROT_EXEC` 语义和 W^X 还没做；
- 还没有 `execve`、完整 `/proc`、`/dev`、动态链接器缓存和真实磁盘根文件系统；
- 下一 Gate N5：动态 glibc 多线程 + 信号 + `execve` 的最小闭环，为 Chromium 的多进程模型铺路。

---

### N5.1 验收记录：动态 glibc `pthread_create/pthread_join`（2026-11-22）

已落地：

- 新增 `user/pthreaddemo.c`：动态链接 glibc、`-pthread`、固定 `-Wl,-Ttext-segment=0x40000000`；主线程 `pthread_attr_setstacksize(256KB)` 后创建一个 worker，`pthread_join` 校验线程返回值 `42` 和共享变量 `41`；
- `task_create_elf_dyn()` 的 64KB 栈白名单从 `gl*` / `dy*` 扩到 `pt*`。pthreaddemo 之前只有 1 页 4KB 栈，在 ld.so/libc 启动阶段就会页 fault；
- futex 支持 `FUTEX_WAIT_BITSET`（9）/ `FUTEX_WAKE_BITSET`（10），并剥离 private 位；此前 glibc 在 `pthread_create` 中发 `FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME`（op 265），被当成未知操作返回 -1，触发 “The futex facility returned an unexpected error code”；
- 补 `clone3=435 -> -ENOSYS`（让 glibc 回退老 `clone`）、`sched_yield=24 -> 0`、`madvise=28 -> 0`；
- 修 ramfs 读权限：普通用户此前只能读 home 子树和 `/bin`，以 `zh` 登录跑 `elf so` / `elf pthread` 时，ld.so 打开 `/lib/libc.so.6` 被拒，glibc 报 `Operation not permitted`。新增 `/lib` 为公开只读目录（等价 0755），root 和普通用户都能加载系统库；
- 全量回归还抓到 N2.3 TLS 退化：`user_word_ok()` 只认 `VMM_USER_BASE` 和堆窗口，N1/N2 旧自检的 identity 2MB 物理窗口被拒绝，`arch_prctl(ARCH_GET_FS)` 返回 -1。补上当前任务 `user_base .. user_base + TASK_USER_WINDOW` 范围后，QEMU/VBox 的 N2.3 都恢复 PASS。

验收：全量脚本以 `zh` 普通用户登录，QEMU 与 VirtualBox 双环境均跑完 N1–N4.2b2b2 回归并继续执行 `elf pthread`；N4.2b2b2 与 N5.1 都 PASS。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N4.2b2b2 PASS`；`N5.1 pthread: main start` / `worker running` / `created` / `joined ret=42 g=41`；`N5.1 PASS: pthread_create/join OK`；`N5.1 PASS: dynamic glibc pthread_create/join reached clean exit 0` | `build/m25_verify/n5_qemu_pthread.png` |
| VirtualBox（640×480，headless） | 同上，`N5.1 PASS` | `build/m25_verify/n5_vbox_pthread.png` |

ISO 备份：`build/zh_OS-1.0-n5.1-pthread.iso`，MD5 `BFD2948A42CB51688EC97D2CDF8503FF`。

N5.1 当前限制：

- 线程栈固定给 256KB，默认 8MB 栈在当前 16MB 用户 VA 下没有验证；真实 Chromium 的线程栈和共享库远大于此；
- `clone3` 仍是 `ENOSYS`，只走老 `clone` 回退；`tgkill` 返回 0 但不真正投递信号；
- 只验证 `pthread_create/join`，没有 `pthread_mutex/cond` 的完整竞争、robust futex、线程取消和 `execve`；
- N5.1 时用户 VA 仍是 8MB 低窗口 + 8MB 堆；N5.2a 已先扩到 64MB + 64MB，N5.2b/c 再把页表改成惰性分配、arena 扩到 1GB，N5.2d 才做真正的动态 VMA 链表。

---

### N5.2a 验收记录：64MB + 64MB 窗口，默认 8MB 线程栈（2026-11-22）

先把“窗口太小”这块硬墙拆掉，但还没改成真正的动态 VMA：

- `VMM_USER_SPAN` 从 8MB 扩到 64MB，`VMM_USER_HEAP_BASE=0x44000000`，两段合计 128MB；每段 32 张连续 PTE 页，`VMM_ENTRIES=16384`；
- `vmm_space_create()` 用 `phys_alloc_frames(32, 12)` 一次拿 32 张连续页；PD[0..31] 指低窗口、PD[32..63] 指堆窗口；
- `vmm_space_t` 里的 `desire[]` / `heap_desire[]` 不再内嵌数组，改成 `kmalloc` 指针。否则 task_t 会变成 32KB，`task_exec_current_argv()` 一次结构体赋值就能压爆 8KB 内核栈；
- `vmm_cow_fault()` / `vmm_page_fault()` 改成使用 `vmm_current_space_ptr()`，不再在栈上复制整份 `vmm_space_t`；
- `elf.c` 的 `touched[]` 从 1 byte/页 改成 1 bit/页 位图，128MB 窗口只占 4KB 栈；
- 新增 `kernel/string.c`：补 freestanding 内核的 `memcpy` / `memset`。GCC 在结构体整体赋值和数组清零时会自己生成这两个调用，之前没有 libc 就链接失败；
- 新增 `user/pthreadbig.c`：不调 `pthread_attr_setstacksize`，让 glibc 走 x86_64 默认 8MB 线程栈；新增 `elf pthreadbig`。

验收：QEMU 与 VirtualBox 双环境均输出 `N5.2 PASS: default 8MB pthread stack OK` 和 `N5.2 PASS: default 8MB pthread stack reached clean exit 0`；同轮 N1–N4.2b2b2、N5.1 全量回归 PASS；`elf` / `elf fork` / `elf exec` 也在 QEMU/VBox 双环境回归 PASS（`build/m25_verify/regress_elf_fork.png`、`regress_elf_fork_vbox.png`、`regress_elf_exec.png`、`regress_elf_exec_vbox.png`）。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N5.2 pthread: main start`；`creating with default stack size`；`worker running on default 8MB stack`；`joined ret=42 g=41`；`N5.2 PASS` | `build/m25_verify/n5_2_qemu_pthreadbig.png` |
| VirtualBox（640×480，headless） | 同上，`N5.2 PASS` | `build/m25_verify/n5_2_vbox_pthreadbig.png` |

ISO 备份：`build/zh_OS-1.0-n5.2-pthread8mb.iso`，MD5 `6FD1C852EFBE4FB83D0BAB764F6100DA`。

N5.2a 当前限制：

- 这是**固定 128MB 窗口**，不是动态 VMA；Chromium 仍需要 GB 级保留区和按需增长，N5.2b 才做 VMA 链表/按需页表；
- 每个地址空间要 64 张 PTE 页（256KB）加 32KB 的 desire 数组，64 个 TCB 的上限会放大内存开销；
- 8MB 只是 glibc 默认线程栈能装下，不等于支持任意大栈、线程局部存储竞争或线程取消；
- 信号、`execve`、多进程/沙箱仍未做，不能直接拿来跑 Chromium 的多进程模型。

---

### N5.2b/N5.2c 验收记录：惰性 PTE + 1GB arena（2026-11-22）

N5.2b 先把“页表一次性预占”拆掉，N5.2c 再把地址窗口从 128MB 扩到 1GB：

- `VMM_PT_PAGES=512`，`vmm_space_create()` 不再 `phys_alloc_frames(32,12)`，PD 的 512 个 2MB 槽全部清零；`vmm_pte_page()` 首次映射/缺页时才分配一张 PTE 页并挂进 PD；
- `vmm_space_t` 只保留一组 `pt_pages[]`（512 项，4KB）和一组 `desire` 位图（2 bit/页，64KB）；低 64MB 与 960MB 堆共用同一个 arena，不再维护两套页表；
- `vmm_map_4k`、`vmm_probe`、`vmm_space_want`、`vmm_unmap_range`、`vmm_protect_range`、`vmm_cow_fault`、`vmm_demand_fault_here`、`vmm_space_clone`、`vmm_space_destroy`、`vmm_count_mapped` 全部改成按 2MB 槽取 PTE 页，不再假设 `pt[index]` 能跨连续页；
- 堆区从 64MB 扩到 960MB：`VMM_USER_HEAP_BASE=0x44000000`，`VMM_USER_HEAP_SPAN=0x3C000000`；`VMM_USER_SPAN` 仍是低窗口 64MB，所以 ELF 主线程栈顶仍是 `0x43fffff0`，旧测试地址不变；
- `elf.c` 的 `touched[]` 位图改回只覆盖低 64MB（16384 页 = 2048 字节）。1GB 版本一开始把它按 arena 全量算成 32KB，直接压爆内核栈，表现是静态 `elf` 进入 ring3 后挂死；这是 N5.2c 调试中最关键的一处栈溢出；
- `syscall.c`、`task.c` 的用户指针校验改用 `VMM_USER_HEAP_SPAN`；`syscall64.c` 单次 mmap 上限改为 960MB。

验收：QEMU 与 VirtualBox 双环境均通过 `elf`（静态 ELF64）、`elf so`（真 ld.so + libc.so.6）、`elf fork`、`elf exec`、`elf pthread`、`elf pthreadbig`；同轮 N1–N4.2b2b2、N5.1 全量回归 PASS。

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N5.2 PASS: default 8MB pthread stack OK`；`elf`/`elf so`/fork/exec 全部 PASS | `build/m25_verify/n5_2c_qemu_elf.png`、`n5_2c_qemu_so.png`、`n5_2c_qemu_fork.png`、`n5_2c_qemu_exec.png`、`n5_2c_qemu_pthreadbig.png` |
| VirtualBox（640×480，headless） | 同上，`N5.2 PASS` | `build/m25_verify/n5_2c_vbox_elf.png`、`n5_2c_vbox_so.png`、`regress_elf_fork_vbox.png`、`regress_elf_exec_vbox.png`、`n5_2_vbox_pthreadbig.png` |

ISO 备份：`build/zh_OS-1.0-n5.2c-arena1g.iso`，MD5 `E8CC791186BE13885A66CD38B9E8E0E5`。

N5.2c 当前限制：

- 还是**固定 1GB arena**，不是任意地址的 VMA 链表；`mmap` 仍是堆区 bump allocator，`munmap` 不回收洞，只释放页；
- 每个地址空间仍要 4KB 的 `pt_pages[]` 加 64KB 的 desire 位图；比 N5.2a 的 288KB 预占小，但 64 个 TCB 仍要算总账；
- 单次 mmap 上限 960MB，地址空间最大 1GB；Chromium 某些保留区可能仍不够，N5.2d 再上 VMA/更大保留；
- 信号、`execve`、多进程/沙箱仍未做，不能直接拿来跑 Chromium 的多进程模型。

---

### N5.2d 验收记录：16TB 高区 + VMA 链表 + 1/2GB PROT_NONE 保留（2026-11-22）

N5.2c 的 1GB arena 能跑 pthread，但接不住 Chrome/V8 在 64 位下先 `mmap` 一大片 `PROT_NONE` 的习惯。N5.2d 把地址空间拆成两段：

- 低 1GB 仍是原来的 ELF/brk/小 mmap arena，保留 2bit/页的 `desire` 位图，旧测试地址不变；
- 新增 `VMM_HIGH_BASE=0x100000000000`（16TB）到 `0x120000000000`（18TB）的 2TB 高区，覆盖 PML4[32..35]；
- `vmm_space_create()` 为每个地址空间预占 4 张 PDPT（16KB），PD/PTE 页都按 1GB/2MB 段惰性分配；不再为高区维护整段位图；
- `vmm_space_t` 增加 `high_top` 和 `struct vmm_vma *vmas`。VMA 只记 `start/end/prot`，`PROT_NONE` 的 1TB 保留区只花一个节点，不花物理页；
- `vmm_high_alloc()` 是高区 bump 分配；`vmm_high_map_fixed()` 支持在已有保留区里切子段；`vmm_high_unmap()`/`vmm_high_protect()` 同步 VMA 和已存在 PTE 的 W 位；
- `vmm_page_fault()` 在高区走 `vmm_high_fault()`：查 VMA，第一次读/写时补一帧零页；`PROT_NONE` 的页访问会失败；
- `vmm_space_clone()` 把高区页同样按 COW 共享给子进程，并深拷贝 VMA 链；`vmm_space_destroy()` 逐级归还 PTE/PD/PDPT 和用户页；
- `syscall64.c` 的匿名 `mmap` 在单次长度超过 960MB、地址提示落在高区或低堆用尽时自动走高区；`MAP_FIXED` 高地址也支持；`syscall.c`/`task.c` 的用户指针与 futex 校验接受高区地址；
- 新增 `user/mmapbig.c` 和 `elf mmapbig`：申请 1GB `PROT_NONE`，只对首尾各 4KB 做 `mprotect(RW)` 并读写，再申请/释放 2GB 保留区。`task.c` 给动态 glibc 程序的启动栈从 1 页扩到 64KB（`mmapbig` 这类程序在启动阶段就会压过 4KB 栈页）。

验收：QEMU 与 VirtualBox 双环境都输出：

```
N5.2d mmap 1GB PROT_NONE -> 0x100000000000
N5.2d mmap 2GB PROT_NONE -> 0x100040000000
N5.2d PASS: high VA reservation + lazy PT + mprotect + munmap OK
N5.2d PASS: 16TB high VA reservations + lazy PT + mprotect + munmap OK
```

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | `N5.2d PASS`，1GB/2GB 高区保留、首尾页 mprotect、munmap | `build/m25_verify/n5_2d_qemu_mmapbig.png` |
| VirtualBox（640×480，headless） | 同上，`N5.2d PASS` | `build/m25_verify/n5_2d_vbox_mmapbig.png` |

ISO 备份：`build/zh_OS-1.0-n5.2d-high2t.iso`，MD5 `099E5E10F7B788EBEB4EB3732531E1E4`，21,979,136 字节。

N5.2d 当前限制：

- 高区仍是 **bump 分配**，`munmap` 不把空洞还给分配器；Chrome 的长期运行还需要 free-list/VMA 区间树；
- `MAP_FIXED` 子段目前靠 VMA 表头覆盖实现，复杂重叠、拆分和文件映射页缓存还没做完整；
- `mprotect(PROT_NONE)` 只清 W 位，读仍可穿透；guard page 靠“从未映射”保证，不是严格的 PROT_NONE 语义；
- 文件映射仍是逐页预拷贝，GB 级 `.so`/资源包会吃光内存，N6 前要换成按需文件页；
- 信号、`execve`、多进程/沙箱仍未做。

### N5.3 验收记录：Linux `execve` + 动态 glibc `main`（2026-11-27）

`execve` 是 Chromium 多进程模型（browser/renderer/gpu/zygote）的地基：子进程不能只靠
内核造出来的映像，必须能自己 `clone/fork` 之后 exec 一个真实动态 ELF。

- 新增 `LX_SYS_EXECVE=59`；`linux_execve()` 从用户态逐段复制 path/argv/envp，
  `ramfs_read_file` 取主 ELF（`g_execve_buf`，上限 `LX_EXEC_MAX_BYTES`）。
- `task_exec_current_linux()`：`vmm_space_create` 新空间、16 页（64KB）启动栈、
  主 ELF `elf_load_into`、`PT_INTERP` 的 ld.so 装到 `VMM_USER_BASE + 0x300000`、
  入口改成 `ld.so` 的 entry、`img->main_entry` 留给 `AT_ENTRY`；`build_execve_stack()`
  铺 argc/argv/envp/17 组 auxv；切 CR3、清 `fs_base`、回收旧空间。
- 验收程序 `user/execdyn.c` 是**正常动态 glibc 程序**：父进程在 `main()` 里 `fork`，
  子进程 `execve("/bin/execdyn.elf", {"execdyn","child"}, NULL)`，子进程在 `main()` 里
  看到 `argv[1]=="child"` 后 `_exit(7)`，父进程 `wait4` 收到 status 1792 → code 7，
  父进程自身 `return 0`。

双环境结果（`elf execdyn`）：

```
N5.3 parent: in glibc main, fork+execve /bin/execdyn.elf
N5.3 child: in glibc main, argc=2 argv[0]=execdyn, exit 7
N5.3 parent: waitpid=1 status=1792 code=7
N5.3 PASS: Linux execve dynamic ELF + wait4 OK
N5.3: parent clean exit 0 (child exit 7 handled by the program)
```

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless） | 5 行全中，父进程干净退出 0 | `build/m25_verify/n5_3_qemu_execdyn.png` |
| VirtualBox（640×480，headless） | 同上 | `build/m25_verify/n5_3_vbox_execdyn.png` |

ISO 备份：`build/zh_OS-1.0-n5.3-execdyn.iso`，MD5 `CE5EF2BB7481CC43DDFE7C934B8C870B`，22,005,760 字节。

同轮回归：QEMU 全量 `syscall64`…`elf pthreadbig` 全 PASS；VBox 全量同样全 PASS；
另加 `elf fork`（COW 复制、两次 fork、子进程写自己副本不动父进程、收集 11/22）、
`elf exec`、`elf mmapbig`（含 fork）全部 PASS。

N5.3 两个决定性坑（后续改这段代码必须知道）：

1. **栈布局方向**：字符串池要放在 `rsp` **之上**（页尾方向），`rsp` 贴近页首（`0x40`）。
   曾经反过来把字符串放页首、`rsp` 放 `0xCC0`，`ld.so` 启动向下压栈把 `argv[1]`
   踩成 0，表现为 `a1str=0x0`、程序不满足 `child` 分支而反复 exec 自己。
2. **COW 之后必须重载 CR3**：`vmm_space_clone()` 把父进程 PTE 改成只读+COW，但 TLB
   里还是陈旧的可写项。不重载 CR3 时父进程写栈不触发 COW，父子共享同一帧；子进程
   fork 后一写栈就踩坏父进程的栈 canary，父进程返回时 glibc 报
   `*** stack smashing detected ***`。修复是 `task_fork_current()` 末尾
   `vmm_load_cr3(parent->cr3)`。QEMU 上几乎必现，VBox 概率性出现。

N5.3 当前限制：

- `rt_sigaction`/`rt_sigprocmask`/`tgkill` 仍是返回 0 的占位，真实信号投递没做；
- `execve` 只支持 ramfs 里的路径，没有 `PATH` 搜索、没有 shebang、没有 `CLOEXEC` 语义；
- 文件映射仍是逐页预拷贝，没有按需文件页/页缓存，Chrome 的 `.so` 和资源包会吃内存；
- 网络与 TLS 还没开始（N5.4），Chromium 的 `chrome-headless-shell` 也还没起步（N6）。

### N5.4a 验收记录：ring3 BSD socket + 真实 TCP（2026-11-27）

Chromium 的网络栈（乃至整个沙箱 IPC）都建立在 fd 语义上，所以第一步不是 TLS，
而是让 ring3 能像 Linux 程序一样拿到 socket fd。

- 新增 `LX_SYS_SOCKET(41)`、`CONNECT(42)`、`SENDTO(44)`、`RECVFROM(45)`、`SHUTDOWN(48)`、
  `GETSOCKNAME(51)`、`GETPEERNAME(52)`、`SETSOCKOPT(54)`、`GETSOCKOPT(55)`；
  `BIND/LISTEN/ACCEPT/SOCKETPAIR` 返回 `EOPNOTSUPP`，`SENDMSG/RECVMSG` 返回 `ENOSYS`。
- `fs/file.h` 的 `zfile_t` 增加 `kind`（`ZH_FD_FILE/DIR/SOCKET`）。`kernel/socket.c`
  维护 8 个 socket 槽，`node` 存 `&g_socks[i]`；`read/write/close` 在
  `kernel/syscall64.c` 里按 fd 类型分派：socket 走 TCP，其余走 ramfs。
- 底层直接复用 `drivers/http.c` 的同步 TCP（`net_tcp_open` + `http_net_send/recv`），
  所以这一版是**单链路客户端 TCP**，不是完整 BSD socket 栈。

验收程序 `user/nettest.c`（动态 glibc）：

```
N5.4a nettest: socket(AF_INET, SOCK_STREAM)
N5.4a nettest: socket -> 0
N5.4a nettest: connect 10.0.2.2:8080
N5.4a nettest: connect -> 0
N5.4a nettest: send 53 bytes
N5.4a nettest: first chunk: HTTP/1.0 200 OK
N5.4a nettest: recv total=243 bytes
N5.4a PASS: ring3 socket + TCP send/recv over e1000
```

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（800×600，headless，e1000 + slirp） | `connect -> 0`，`recv 243`，PASS | `build/m25_verify/n5_4a_qemu_nettest.png` |
| VirtualBox（640×480，headless，NAT） | `connect -> 0`，`recv 244`，PASS | `build/m25_verify/n5_4a_vbox_nettest.png` |

QEMU 侧用 `-object filter-dump,id=f0,netdev=n0,file=/tmp/n5_4a.pcap` 抓了完整会话：
SYN → SYN-ACK → ACK → 73 字节 GET → 205+78 字节 200 响应 → FIN/ACK，13 个包，
TCP 校验和全部正确（`build/pcap_tcp.py` 可复算）。

N5.4a 三个坑：

1. **QEMU 的测试服务必须起在 WSL 内**。QEMU 在 WSL 里跑，slirp 把 10.0.2.2 转发到
   *WSL 自己的* 127.0.0.1；服务起在 Windows 侧时 slirp 回 RST（`connect -> -1 (ECONNREFUSED)`）。
   VBox NAT 由 Windows 进程转发，所以同一个 Windows 侧服务在 VBox 上能通。
2. **`sys_write` 的 256 字节上限会吞掉 printf**：glibc stdio 一次 flush 4KB，
   旧代码 `len > USER_MSG_MAX` 直接拒绝，用户程序的整段输出全丢。改成按 256 字节切片。
3. **动态程序要有 64KB 启动栈**：`task_create_elf_dyn` 按程序名前缀判栈大小，
   `nettest` 不在名单里只拿 1 页，`printf` 压栈立刻 #PF 到 `0x43ffefd0`。

N5.4a 当前限制（N5.4b/N5.4c 要补的）：

- 单链路：同时只能有一个已连接的 socket，第二个 `connect` 返回 `EBUSY`；
- 只有客户端 TCP，没有 `bind/listen/accept`，没有 UDP（glibc 的 `getaddrinfo` 走不了）；
- 没有 `epoll`/`poll`，Chromium 的事件循环无法运行；
- `recv` 没有真正的阻塞/EAGAIN 唤醒机制，靠用户态重试；
- 没有 `sendmsg/recvmsg`（iovec 形式）。

ISO 备份：`build/zh_OS-1.0-n5.4a-socket.iso`，MD5 `9BB5586E9DB17643FCF6AB08808C5D7F`，22,030,336 字节。

### N5.4b 验收记录：UDP + DNS，让 glibc 的 `getaddrinfo` 真正跑起来（2026-11-27）

Chromium 只要写 `https://` 就绕不开域名解析，而 glibc 的 `getaddrinfo` 走的是
`uname` → `nsswitch` → `resolv.conf` → UDP:53 这一整条链路，缺一环都只回 `EAI_AGAIN`。

- 新增 `drivers/udp.c`：`net_udp_send`（自己查 ARP 拿下一跳、DF 置位、算 UDP 校验和、
  IP ID 从 1 起）+ `net_udp_recv`（按本地端口匹配、带超时）。
- `kernel/socket.c` 重写为 STREAM/DGRAM 双类型：`zh_sock_t` 增加 `type`、`local_port`、
  `rx_len`、`rx_sport`（必须是 `uint16_t`，写成 `int` 会读出 0）、`rx_src`、1KB 接收缓存；
  DGRAM 本地端口固定 `40000 + 槽号`；新增 `socket_bind/ready/send_dgram/recv_dgram`。
- `kernel/syscall64.c` 补齐 `socket/bind/sendto/recvfrom/poll/select/uname/getuid/getgid`，
  DGRAM 的 `recvfrom` 回填源地址、`alen_ptr = 16`。
- `fs/initrd.c` 生成 `/etc/resolv.conf`（`nameserver 10.0.2.2` + 路由器地址备用）、
  `/etc/hosts`、`/etc/nsswitch.conf`（`hosts: files dns`）。
- 验收程序 `user/dnstest.c`（动态 glibc）两次 `getaddrinfo`：

```
N5.4b dnstest: glibc getaddrinfo over UDP
N5.4b dnstest: resolving example.com ...
N5.4b dnstest: A record 93.184.216.34
N5.4b dnstest: resolving www.example.com ...
N5.4b dnstest: A record 93.184.216.34
N5.4b PASS: glibc getaddrinfo resolved 2 names over UDP
N5.4b PASS: glibc getaddrinfo over ring3 UDP + DNS
```

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（headless，e1000 + slirp，`-object filter-dump` 抓 pcap） | 两条 A 记录，PASS | `build/m25_verify/n5_4b_qemu_dnstest.png` |
| VirtualBox（headless，NAT） | 两条 A 记录，PASS | `build/m25_verify/n5_4b_vbox_dnstest.png` |

QEMU 的 `build/n5_4b.pcap` 里能看到 `10.0.2.15:40000 -> 127.0.0.1:53` 的查询
（37 字节 / 41 字节两种 QNAME）和对应的响应，UDP 校验和正确。

N5.4b 四个坑：

1. **`SOCK_CLOEXEC` 会毁掉 `socket()`**：glibc 2.34+ 传的 `type` 是
   `SOCK_DGRAM | SOCK_CLOEXEC(0x80000)`，只判 `type == 2` 会直接回 `EPROTONOSUPPORT`，
   连一个 socket 都建不出来。改成只取低 4 位。
2. **`uname(63)` 不能缺**：新版 glibc 的 `getaddrinfo` 先调 `uname` 判断平台，
   没有这个 syscall 就是 `EAI_NONAME`，跟网络一点关系都没有。
3. **`SYSCALL` 的 FMASK 清了 IF**：`FMASK = 0x44700` 清 IF/DF/TF/AC，进内核默认关中断，
   `pit_get_ticks()` 不再前进，任何"等包/等超时"的忙等都变成死循环
   （表现为 `poll` 打一行 `iter=1 ticks=...` 就永远停住）。在
   `CONNECT/SENDTO/RECVFROM/POLL/SELECT` 和 socket 的 `READ/WRITE` 前后 `sti`/`cli` 解决。
4. **DNS 服务的位置两个环境不一样**：QEMU 的 `10.0.2.2` 是 *WSL 的* 127.0.0.1，
   服务必须以 root 起在 WSL 内（绑 53 要权限）；VBox 的 `10.0.2.2` 是 *Windows 宿主* 的
   127.0.0.1，而宿主的 `0.0.0.0:53` 被 `SharedAccess`(ICS) 的 svchost 占着不响应 ——
   但 `127.0.0.1:53` 是空的，把 `dns_server.py` 绑到 `127.0.0.1:53` 后 VBox 立刻通。
   另外 VBox 测试脚本必须存成纯 ASCII：PS 5.1 按 ANSI 读 UTF-8 文件，中文注释会把后面的
   变量赋值解析坏掉（报 `Start-Process -FilePath` 为空）。

N5.4b 当前限制：

- DGRAM 只缓存**一个**报文，没有队列；连续两个响应会丢一个；
- `poll/select` 是自旋忙等，不睡眠也不让出 CPU，只满足"能等到"最低要求；
- `sendmsg/recvmsg` 仍是 `ENOSYS`，没有 `epoll`，没有 `bind` 服务端多端口监听；
- 没有 IPv6、没有 TCP 服务端、没有 `SO_REUSEADDR` 之类的选项语义。

ISO 备份：`build/zh_OS-1.0-n5.4b-dns.iso`，MD5 `AD6E31DFAF2E9C38916071F39860218B`，22,054,912 字节。

### N5.4c 验收记录：epoll + eventfd，给 Chromium 的 message loop 打地基（2026-11-27）

Chromium 的网络与 UI 全是"一个 `epoll_wait` 常驻 + `eventfd` 互相唤醒"，
所以这一步比 TLS 更卡脖子：网络栈通不通都能靠外部代理绕过，但没有 epoll，
浏览器在 `MessageLoop::Run()` 第一次等待时就停住了。

**TLS 的路线在这里改了**：Chromium 自带 BoringSSL，`https://` 的握手、证书校验
全在浏览器自己的进程里完成，zh_OS 只需要把 socket 面做对。因此不再自研 TLS 1.3
（那要手写 X25519、AES-GCM、证书链解析，成本极高且与目标无关），自研 TLS 降为可选项。

实现：

- `epoll_create1(291)`、`epoll_ctl(233)`、`epoll_wait(232)`、`epoll_pwait(281)`；
- `eventfd2(290)`：读清计数、写累加计数，`poll` 只在 `count != 0` 时可读；
- epoll fd / eventfd fd 用高位编号（`0x5e000000` / `0x5f000000`）与真实 fd 区分，
  `close` 时回收槽，避免去抢 ramfs 的 fd 表；
- 把"某个 fd 现在是不是可读/可写"抽成 `lx_fd_revents()`，`poll` / `select` / `epoll_wait`
  三处共用同一套判定；
- 等待从纯自旋改成 `sti; hlt`（`lx_idle_tick()`），一次睡到一个 tick：
  `epoll_wait` 是常驻调用，不自旋才敢开浏览器。

验收程序 `user/eventtest.c`（动态 glibc）：`epoll_create1` → `eventfd` → `write`
→ `epoll_ctl(ADD)` → `epoll_wait` 拿到 `data=0x1234` → `read` 清零 → 无事件 300ms
超时返回 0 → 再把一个 UDP socket 挂进同一个 epoll，等 DNS 回包的可读。

```
N5.4c eventtest: epoll_create1 + eventfd
N5.4c eventtest: epoll fd = 1577058304
N5.4c eventtest: eventfd = 1593835520
N5.4c eventtest: epoll_wait -> 1 ready, data=0x1234
N5.4c eventtest: eventfd read -> 1, counter cleared
N5.4c eventtest: epoll_wait timeout -> 0
N5.4c eventtest: epoll_wait socket ready, dns reply 45 bytes
N5.4c eventtest: PASS epoll + eventfd (ready, timeout, socket wakeup)
N5.4c PASS: epoll + eventfd for Chromium message loop
```

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（headless，e1000 + slirp） | 全部检查点 PASS，DNS 回 45 字节 | `build/m25_verify/n5_4c_qemu_eventtest.png` |
| VirtualBox（headless，NAT） | 全部检查点 PASS，DNS 回 61 字节 | `build/m25_verify/n5_4c_vbox_eventtest.png` |

N5.4c 四个坑：

1. **`struct epoll_event` 是 packed 的 12 字节**（4 字节 events + 8 字节 data），
   按 16 字节写会把下一个元素的 `data` 冲掉，`epoll_wait` 的返回值看着对、`data` 全错。
2. **`hlt` 必须和 `sti` 一起用**：`SYSCALL` 的 FMASK 清了 IF，单独 `hlt` 会等不到中断，
   直接把机器挂到复位。`asm("sti; hlt")` 才是"允许被 IRQ0 叫醒地睡一觉"。
3. **fd 编号不能借 fd 表**：epoll/eventfd 如果占 ramfs 的 fd 槽，会和 `open` 抢位置，
   而且 `close` 语义会串。用高位基址 + 自己的静态表最省事。
4. **毫秒要向上取整到 tick**：pit 是 100Hz（10ms/tick），`timeout=1ms` 若直接
   `ticks + 0` 就永远不超时。所有等待都用 `(ms + 9) / 10 + 1`。

N5.4c 当前限制：

- 只有水平触发（LT），没有 `EPOLLET` / `EPOLLONESHOT` / `EPOLLEXCLUSIVE`；
- `eventfd2` 忽略 `EFD_SEMAPHORE` / `EFD_NONBLOCK`，永远返回 8 字节；
- 仍是单核、无真调度：`hlt` 只睡到下一个 tick，别的 runnable 线程最多晚 10ms；
- 没有 `timerfd`、`signalfd`、`inotify`（Chromium 的部分计时器会用 timerfd，N6 再补）。

ISO 备份：`build/zh_OS-1.0-n5.4c-epoll.iso`，MD5 `E87E4C4A4E15D05133049A1F6EBB9B63`，22,077,440 字节。

### N5.4d 验收记录：timerfd + 真信号投递，Chromium 的定时器与崩溃处理（2026-11-27）

Chromium 有两件事绕不开信号：定时器（`base::Timer` 用 `timerfd` 挂进 epoll）和
崩溃处理（`SIGSEGV`/`SIGILL`/`SIGSYS` handler 必须真的能进、能返回）。
只“假接受”`rt_sigaction` 是不够的——glibc 在 x86_64 上装 handler 一定带
`SA_RESTORER`，handler 一 `ret` 就落到 `__restore_rt` 的 `mov $15,%rax; syscall`，
内核必须按 Linux 的 `rt_sigframe` 布局把 `ucontext` 摆好，再由 `rt_sigreturn`
把 22 个寄存器还回去。

实现：

- `timerfd_create(283)` / `timerfd_settime(286)` / `timerfd_gettime(287)`：
  fd 基址 `0x5d000000`，支持 `CLOCK_MONOTONIC`/`CLOCK_REALTIME`，单次与周期两种布防，
  到期累加 `expirations`，`read` 取走计数；`lx_fd_revents()` 里接入，epoll 能唤醒；
- `rt_sigaction(13)`：按内核布局读 `handler/flags/restorer/mask`（32 字节），
  存进 TCB 的 `sig_handler[] / sig_flags[] / sig_restorer[]`，有 `SA_RESTORER` 就标记
  `sig_linux_frame = 1`；
- `rt_sigprocmask(14)`：`sig_mask` 按 glibc 位图（信号 n 在 bit n-1）保存与恢复；
- `kill(62)` / `tgkill(234)`：置 pending 位，`pending` 仍用内核位图（bit = 信号号）；
- `sigaltstack(131)`：`SA_ONSTACK` 时把 sigframe 摆到备用栈；
- `rt_sigreturn(15)`：从 `rsp-8` 找回帧起点，按 `ucontext` 的 `sigcontext` 恢复全部寄存器；
  必须同步 `syscall_user_rsp`，否则 `syscall64_entry` 回程会把 `rsp` 强写回入口值；
- `syscall64_entry.asm` 在 dispatch 返回后、`iretq` 前调用 `task_check_signals(r)`：
  glibc 的 `kill`/`tgkill` 走 `syscall` 指令，不经过 int 0x80 和 IRQ，漏了这里永远送不到。

验收程序 `user/sigtest.c`（动态 glibc）：`sigaction(SIGUSR1)` → `kill(getpid(), SIGUSR1)`
→ handler 计数 → 回 main；`sigprocmask(SIG_BLOCK)` 后 kill 不投递、`SETMASK` 解除后补送；
`SA_SIGINFO | SA_ONSTACK` 三参 handler + 备用栈。

```
N5.4d sigtest: rt_sigaction + rt_sigreturn
N5.4d sigtest: kill(0, SIGUSR1) -> 0 errno=0 count=1
N5.4d sigtest: handler ran once, back in main
N5.4d sigtest: blocked -> raise -> unblock -> delivered (count=2)
N5.4d sigtest: SA_SIGINFO + SA_ONSTACK handler ok
N5.4d sigtest: PASS sigaction + sigprocmask + sigaltstack + sigreturn
N5.4d PASS: glibc signal delivery and rt_sigreturn round trip
```

timerfd 验收 `user/timerfdtest.c`：

```
N5.4d timerfdtest: timerfd = 1560281088
N5.4d timerfdtest: one-shot 100ms -> readable, expirations=1
N5.4d timerfdtest: periodic 100ms -> expirations=3 after 350ms
N5.4d timerfdtest: disarm -> epoll timeout 0
N5.4d PASS: timerfd for Chromium base::Timer
```

| 环境 | 结果 | 截图 |
|---|---|---|
| QEMU（云主机，TCG，headless） | timerfd 全 PASS，sigtest 全 PASS | `build/m25_verify/vm_n5_4d.png`、`vm_n5_4d_sigtest.png` |
| VirtualBox | 待本机补跑（云主机无嵌套虚拟化） | — |

N5.4d 踩过的五个坑：

1. **glibc 的 sigset 位图是 bit n-1**：`sigaddset(SIGUSR1=10)` 置的是 `1<<9`（512），
   内核若按 `1<<sig` 存 mask，屏蔽永远不生效，`pending` 会在每个 syscall 上重复检查。
2. **`pending` 与 `sig_mask` 可以用两套位图**：前者内核内部（bit = 信号号），
   后者要和 glibc 对齐（bit = 信号号-1）。混用表现为“信号投递了但屏蔽没生效”。
3. **sigframe 的栈对齐是 `(sp & ~0xF) - 440`**，不是 `(sp - 440) & ~0xF`。
   440 % 16 == 8，前者给出 `rsp % 16 == 8`（SysV ABI），后者给 0，handler 里 `movaps` 立刻 #GP。
4. **`syscall64_entry` 会用 `syscall_user_rsp` 强写 iret 帧的 rsp**（execve 换栈的补丁）。
   `rt_sigreturn` 恢复的 rsp 必须同步回这个全局，否则 iretq 落回 sigframe，
   main 的 canary 被踩，报 `*** stack smashing detected ***`。
5. **信号检查点必须加在 syscall 返回路径**：glibc 的 `raise()` → `tgkill` 全是 `syscall` 指令，
   只挂 int 0x80 / IRQ 的检查点永远等不到 handler。

N5.4d 当前限制：

- `sigaction` 的 `sa_mask` 字段只存不生效，handler 期间只屏蔽被送的信号本身；
- `SIGSEGV`/`SIGILL` 等同步异常走 `task_check_signals` 前已被 `fault_vector` 判死，
  真正的崩溃捕获（`SA_SIGINFO` 带 `si_addr`）要在 N6 崩溃调试时再补；
- `timerfd` 只有 100Hz 精度（10ms），`TFD_NONBLOCK` 忽略；
- sigframe 不保存 `xmm`/`fpstate`，handler 里做浮点要自己存。

ISO 备份：云主机临时构建 `zh_OS-1.0.iso`，10,344,448 字节（仅验证用，不发布）。

### N5.5 验收记录：Chromium 启动前置的小 syscall 面 + pipe2（2026-11-27 深夜）

Chromium 真正起来之前，glibc/V8/Chromium 会先用一批"小调用"决定行为：
`getrandom` 拿熵、`sysinfo` 判断内存、`sched_getaffinity` 算线程池、`prctl` 设线程名、
`faccessat` 检查资源文件、`dup3/pipe2` 搭 zygote 的 IPC 管道。任何一个返回假值，
不是崩就是永远阻塞。

实现：

- `getrandom(318)`：RDTSC 时序熵 + xorshift64*，逐字节填满用户缓冲；
- `prctl(157)`：`PR_GET_NAME` 返回 `zh_os`，其余接受；
- `sched_getaffinity(204)` / `sched_setaffinity(203)`：报 1 个 CPU；
- `sysinfo(99)`：填 `totalram`（不低于 256MB）、`freeram`、`uptime`、`procs`、`mem_unit=1`；
- `clock_getres(229)`：10ms；`nanosleep(35)` / `clock_nanosleep(230)` 按 tick 真睡；
- `faccessat(269)` / `faccessat2(439)`：ramfs 里查得到就 0，否则 -ENOENT；
- `dup3(292)`：复制 fd 表项（pipe 端也能复制，Chromium 的 dup2 重定向靠它）；
- `ppoll(271)`：timespec 转毫秒后复用 `poll`；
- `pipe2(293)`：4 个管道槽、各 4KB 环形缓冲、读写端引用计数、写满/读空时 `sti; hlt` 等；
  fd 从 3 起分配（0/1/2 是控制台隐式 fd），`lx_fd_revents()` 给出正确 `POLLIN/POLLOUT`。

验收程序 `user/minitest.c`（动态 glibc）：

```
N5.5 minitest: getrandom 16 bytes, 16 non-zero
N5.5 minitest: prctl name back as "zh_os"
N5.5 minitest: affinity cpus=1
N5.5 minitest: sysinfo totalram=256 MB uptime=51 s
N5.5 minitest: clock_getres 0.010000000 s
N5.5 minitest: nanosleep 50ms ok
N5.5 minitest: faccessat existing=0 ghost=-1
N5.5 minitest: dup3 -> fd 20, same bytes
N5.5 minitest: ppoll 50ms timeout -> 0
N5.5 minitest: pipe2 -> rfd=3 wfd=4, 10 bytes roundtrip
N5.5 minitest: epoll sees pipe readable
N5.5 PASS: startup syscalls + pipe2 + epoll pipe wakeup
```

N5.5 三个坑：

1. **不能用 `RDRAND`**：默认 `qemu64` CPU 没开这个特性，一条 `rdrand` 就让内核
   `KERNEL PANIC: Invalid Opcode`（vector 6）。改用 `RDTSC` + xorshift64*。
2. **glibc 2.35 的 `faccessat` 先试 `faccessat2(439)`**，只实现 269 会先吃一个
   `unknown syscall: 439` 再回退；两条都接才干净。
3. **`pipe2` 不能抢 0/1/2**：zh_OS 的控制台 fd 是隐式的，不在 fd 表里；
   pipe 占了 1/2 之后 `write(1)` 会突然写进管道。从 3 起分配，重定向交给 `dup3`。

N5.5 当前限制：

- 管道固定 4 个、每个 4KB，没有 `O_NONBLOCK`、没有 `splice`/`tee`；
- `sysinfo` 的 `totalram` 是按物理帧估的，`freeram` 只是"一半"的近似值；
- `ppoll` 的 `sigmask` 参数被忽略（信号屏蔽仍按任务表）；
- `clock_nanosleep` 只支持相对时间。

ISO：云主机 `zh_OS-1.0.iso`，10,385,408 字节（验证用）。

---

| 项目 | 估算 |
|---|---|
| Chromium 源码（不含历史） | 10-30 GB |
| 完整构建目录 | 80-150 GB |
| 构建内存 | 16 GB 以上更稳 |
| Chromium 运行内存 | headless 数百 MB，多进程 1-2 GB |
| 当前 zh_OS ISO | 约 18.5 MB |
| 当前 QEMU 默认内存 | 256 MB，需要提升到 2-4 GB 做 Chromium 测试 |

这也意味着开发机需要先留出磁盘和内存预算；WSL 当前 7.5 GB 内存可以构建小模块，但不适合完整 Chromium 构建。

---

## 7. 风险与处理

- **ABI 风险**：glibc 的 TLS、IFUNC、`clone3`、`rseq`、`statx` 细节多，先用 musl 静态程序验证骨架，再上 glibc。
- **图形风险**：Chromium 的 Ozone/Wayland 依赖共享内存、dmabuf、vsync；先 headless，后软件 Wayland。
- **字体风险**：没有 CJK 字体，中文网页会缺字；N7 前必须接入 FreeType/HarfBuzz/ICU 和可授权字体。
- **网络风险**：TLS 1.3、证书链、HTTP/2 是硬依赖；不要用现有窄套件 TLS 冒充。
- **安全风险**：Chromium 多进程和沙箱需要进程隔离；headless 阶段可以 `--no-sandbox`，但不能把无沙箱状态当最终交付。
- **性能风险**：QEMU TCG 下 Chromium 启动会很慢；用 KVM（若可用）或 VirtualBox 做反馈，真机作为最终验收。
- **品牌风险**：可以移植 Chromium；Edge 名称、图标、微软账号、同步、Copilot 不能打包。

---

## 8. 版本与发布

- 每个 Gate 通过后打一个独立版本/ISO 备份，旧版本一律保留，不删除历史 release。
- 远程 Edge 方案已删除，`m52e` 只作为历史记录在本文中提及，代码与截图不再保留。
- GitHub 只在你明确说“上传”时推送；不自动上传 Chromium 源码或大体积构建产物。
- 每个功能仍按既有规则做 QEMU + VirtualBox 双环境测试后再交付；测试期间不抢前台焦点。

---

## 9. 当前不做的事

- 不再维护任何远程桌面/远程浏览器方案（RFB 客户端与宿主服务已删）；
- 不把“Edge 风格外壳 + 文本 HTML”包装成 Chromium；
- 不在 N1-N4 通过前拉取完整 Chromium 源码；
- 不承诺近期能日用，只按 Gate 交付可验证的阶段结果。

---

## 10. 一句话结论

**原生 Chromium 路线从“Linux x86_64 系统调用门 + 任务/线程 + 动态 ELF + mmap”开始，不从 Chromium 源码开始。**
第一个可交付物是 N1.1 的 `syscall` 指令自检；第一个能看到 Chromium 的节点是 N6 的 headless `--dump-dom`。

## N5.5b 云构建环境上的 pthread 问题（2026-11-28 凌晨）

目标：查"N5.5 之后 `elf pthread` 崩溃"是不是回归。

结论：**不是回归**。拿 N5.4c 的源码树，只打 stat/AT_EMPTY_PATH 那个补丁，重编出基线 ISO，
`elf pthread` 在同样的地方 #PF：

```
[task] killed: pid=0 name=pthreaddemo vector=14 rip=0x44095696
               rsp=0x43fffaf0 rbp=0x4428c640 cr2=0x4428c640
```

`rip` 是 libc 里 `pthread_create` 的偏移 `0x95696`，`cr2` 落在 `mmap` 给线程栈划的区间之外一页。
`elf mmapbig` / `elf so` / `elf minitest` / `elf eventtest` / `elf timerfdtest` / `elf sigtest` 全部 PASS，
所以不是 mmap 机制整体坏了。

取证工具 `elf ptest`（N5.5b 新增）打印：

```
attr_init rc=0
attr_getstacksize rc=0 size=2097152 pagesize=4096     <- glibc 默认栈 2MB
getrlimit failed                                      <- rlimit 这条 syscall 还没接
after set 8M: size=8388608
mmap 8M returned 0x4424c000
touch both ends ok                                    <- 8MB mmap + 两端触碰都正常
```

所以 mmap 本身能给 8MB、能按需长页；崩的是 glibc 自己对"栈顶在哪"的账。
最可能是 `getrlimit` / `prlimit64` 缺失让 glibc 走了别的默认值路径（待本机复验）。

顺带修掉一个更严重的问题：`task_fault()` 打印 `[rbp]` / `ret` 时只按"地址在用户区"就解引用，
用户区并不是全映射的，于是**内核自己 #PF → KERNEL PANIC，整机 halt**。pthread 崩溃就这样把
机器打死过一次。现在解引用前先 `vmm_probe()` 查页表，崩的只是那一个任务。

下一步（本机）：`elf pthread` 复验；若本机正常，则把 `getrlimit(RLIMIT_STACK)` / `prlimit64`
补上，让云构建也一致。

### 追加（02:50）：三个已修的 syscall 归位

1. `prlimit64(302)` 被错并进 `getrandom` 的 case：`getrlimit()` 拿到的是"写了 3 字节"
   的返回值，`RLIMIT_STACK` 直接是 3。已按 Linux 语义实现（STACK=8MB、NOFILE=64）。
2. `readlinkat(267)` 同样被并进 getrandom，已拆开，单独返回 `EINVAL`。
3. `mmap` 匿名判定加了 `fd == -1` 的兜底（glibc 的 pthread 栈带 `MAP_STACK` 位，
   按 `MAP_ANONYMOUS` 单一位判断会误判成文件映射）。

pthread 仍然崩，但 `mmap` 日志（现在覆盖匿名映射和 `mprotect`）已能看到 pthread 的
栈请求是 `len=0x41000, flags=0x83, fd=-1`，之后没有任何针对这段栈的 `mprotect`
（说明 glibc 算出的 guardsize 是 0），崩点在 `pthread_create+0xB36` 的
`mem + size - 0x9c0` 计算之后。下一步拿这份日志对着本机的 libc 走一遍就行。

---

## N6 批次 2：Chromium 启动面的第二批 syscall（2026-11-28）

N6 的第一刀不是把 216MB 的 `chrome-headless-shell` 塞进来，而是先把"glibc 之外那层
C 库 / 事件库 / NSS 会调、但 zh_OS 还没有"的调用补齐。这一批共 26 个号，全部是语义层，
不碰地址空间、也不碰文件系统布局，所以能单独验收。

新增（`kernel/syscall64.c`）：

| 调用 | 号 | zh_OS 的语义 |
|---|---|---|
| `readv` | 19 | 按 iovec 逐段读，短读/文件尾即停，已读字节数优先返回 |
| `ioctl` | 16 | `TIOCGWINSZ` 回 25×80、`FIONREAD` 回 0、`TCGETS` 回零、其余 `ENOTTY` |
| `fcntl` | 72 | `F_DUPFD`/`F_DUPFD_CLOEXEC`（从 3 起）、`F_GETFD`/`F_SETFD`/`F_GETFL`/`F_SETFL`、`F_GETLK` 回 `F_UNLCK`、`F_GET/SETPIPE_SZ` 回 4096 |
| `dup` / `dup2` | 32 / 33 | 复制 fd 表项；`dup` 从 3 起找空位，不抢 0/1/2 |
| `getcwd` | 79 | 扁平 ramfs，统一回 `/`，返回值只算 `strlen` |
| `statfs` / `fstatfs` | 137 / 138 | 一份 120 字节的 ext2 幻象：`f_type=0xEF53`、bsize 4096、16MB |
| `mincore` | 27 | 按页用 `vmm_probe` 填位图，映射过就是 1 |
| `capget` / `capset` | 125 / 126 | 版本号 `0x20080522`，能力集一律空 |
| `getppid` | 110 | 读 TCB 的 `parent_pid`，内核造的任务回 0 |
| `getrlimit` / `setrlimit` | 97 / 160 | 转 `prlimit64`，`RLIMIT_STACK=8MB` |
| `sched_getparam` / `get/setscheduler` | 143 / 145 / 144 | 只有 `SCHED_OTHER`，param 回 0 |
| `personality` | 135 | 回 0 |
| `time` / `gettimeofday` | 201 / 96 | 同源 PIT 100Hz uptime |
| `membarrier` | 324 | 回 0（x86 的 `cmpxchg` 自带全屏障） |
| `msync` / `flock` | 26 / 73 | 回 0（没有回写盘的文件页、也不加锁） |
| `ftruncate` / `truncate` / `fallocate` | 77 / 76 / 285 | 回 0，ramfs 不做尺寸收缩 |
| `mremap` | 25 | **故意 `ENOSYS`**，让 glibc 的 `realloc` 走 malloc+copy 的退路 |

验收程序 `user/n6sys.c`，全部走 `syscall(NR_xxx)` 直调（避免被 glibc 在内部换成别的调用），
QEMU 与 VirtualBox 双环境同一份输出：

```
N6 n6sys: ok   getcwd                 "/" len=1
N6 n6sys: ok   getppid                pid=0
N6 n6sys: ok   time                   sec=127
N6 n6sys: ok   gettimeofday           127.170000
N6 n6sys: ok   getrlimit(stack)       cur=8388608
N6 n6sys: ok   statfs                 type=0xef53 bsize=4096 blocks=4096
N6 n6sys: ok   fstatfs                rc=0
N6 n6sys: ok   ioctl(TIOCGWINSZ)      80x25
N6 n6sys: ok   fcntl(F_DUPFD)         fd=10
N6 n6sys: ok   dup                    fd=3
N6 n6sys: ok   readv                  200 bytes, head=7f45 mid=0000
N6 n6sys: ok   mincore(mapped)=1
N6 n6sys: ok   mincore(unmapped)=0
N6 n6sys: ok   capget                 empty set
N6 n6sys: ok   mremap                 ENOSYS (realloc falls back)
N6 PASS: readv/ioctl/fcntl/getcwd/statfs/mincore/cap/rlimit/time
```

`head=7f45` 是 libc 的 ELF magic（`\x7fELF`），说明 `readv` 真的把文件数据跨段拼对了。

### N6 批次 2 的两个坑

1. **`elf n6sys` 一开始跑成了 nettest**：`cmd_elf.c` 的历史分派是按**首字母**匹配的
   （`argv[1][0]=='n'` 就是 nettest），新名字 `n6sys` 撞进了 nettest 分支。改成先匹配
   `'n'+'6'` 再落到 `'n'`，并把 `run_n6sys()` 单独写一份（照 `run_minitest()` 的模板）。
2. **4KB 栈装不下 glibc**：`task_create_elf_common()` 里"给 64KB 栈"是一张**程序名前缀白名单**，
   `n6sys` 没登记，只分到一页。第一次跑直接 `vector=14 cr2=0x43fffecf`，崩在 ld.so 里
   （`rip=0x4030a82a`，`VMM_USER_BASE+0x300000` 的 interpreter 段）。判定条件改成
   "只要带 `PT_INTERP` 就给 64KB"，静态 `glibcdemo` 仍走原来的名字分支。

### 这一批之后的缺口（N6 剩余部分，按阻塞程度排）

1. **文件页按需映射**：现在 `mmap` 文件是逐页预拷贝，216MB 的 `chrome-headless-shell`
   会一次性吃掉 216MB 物理内存 —— QEMU 256MB 必死，先要改成"缺页时从 ramfs/盘读一页"。
2. **用户虚拟地址空间 1GB**：V8 的 pointer cage / sandbox 保留区是 GB 级，
   `VMM_USER_ARENA_SPAN=1GB` 要扩到 48-bit 通用空间（4 级页表按需分配），
   现有 `VMM_ENTRIES=262144` 的静态表撑不住。
3. **可写文件系统**：Chromium 要写 profile、`/tmp`、`/dev/shm`；现在 ramfs 只在内存里，
   且没有 `/dev/shm`、`/proc` 的真实内容。
4. **fd 表 32 项**：Chromium 启动就要 100+，`ZH_MAX_FDS` 要扩。
5. **多进程 / 沙箱**：`--no-sandbox` 起步，但 zygote/fork+exec 的 fd 继承语义要再验。
6. **`/dev/urandom`、`/dev/null`、`/dev/zero`**：现在只有 getrandom 系统调用，
   没有设备节点；libevent/NSS 会尝试打开。

一句话：**这一批把"syscall 语义"这条线清干净了，剩下的是地址空间和文件系统两条大改。**

---

## N6 批次 3：fd 表扩到 128 + 伪设备（2026-11-28）

### fd 表 32 → 128

Chromium 启动要 100+ 个 fd：每个 socket、管道、eventfd、timerfd、memfd 各占一个，
32 项的表在第 30 个 open 就 EMFILE。`ZH_MAX_FDS` 改成 128（表项 16 字节，
64 个任务一共多 96KB BSS，可以接受）。`dup` / `F_DUPFD` 仍然从 3 起，不抢 0/1/2。

验收：`user/n6sys.c` 连续 open 100 个 `/lib/libc.so.6`，最后一个 fd 是 99。

### 伪设备：`/dev/null`、`/dev/zero`、`/dev/urandom`、`/dev/shm`

原来这些都只是"路径不存在"，`open` 直接 ENOENT。Chromium 启动第一件事就是开
`/dev/null` 做重定向，共享内存又放 `/dev/shm`，不补这块连 glibc 的日志都写不出去。

做法不新增文件系统节点，而是加一种 fd 类型：

- `fs/file.h` 加 `ZH_FD_DEV = 5u` 和 `ZH_DEV_NULL/ZERO/URANDOM` 三个编号，
  `node` 里存编号；
- `fs/file.c` 加 `file_alloc_dev()`，跟 socket 一样只占一个 fd 槽；
- `kernel/syscall64.c` 的 `linux_openat()` 在 ramfs 之前拦截这四条路径，
  `/dev/shm/<name>` 直接 `file_create_anon()` 拿一个匿名节点（等同 memfd，
  生命周期跟 fd 走）；
- `READ` / `WRITE` / `readv` 三条路径都按 `ZH_FD_DEV` 分流：
  null 读回 0、zero 回全零页、urandom 走 `lx_random64()`（还是 RDTSC+xorshift64*，
  不用 RDRAND，那个在 qemu64 上 #UD）。

双环境输出（QEMU / VirtualBox 一致）：

```
N6 n6sys: ok   fd table               100 fds open, last=99
N6 n6sys: ok   write(/dev/null)       rc=7
N6 n6sys: ok   read(/dev/null)        rc=0
N6 n6sys: ok   read(/dev/zero)        16 zero bytes
N6 n6sys: ok   read(/dev/urandom)     non-zero bytes
N6 n6sys: ok   /dev/shm roundtrip     write+read back
```

### 仍然缺的（和批次 2 一样，顺序没变）

1. 文件页按需映射（216MB 主体一次性预拷贝会吃光物理内存）；
2. 用户空间 1GB → 48-bit（V8 cage）；
3. 可写文件系统 / 真正的 `/proc`（现在只有 `/proc/self/maps` 一条）；
4. 多进程沙箱。

## 批次 12（2026-11-29）：VM 规格 + 一组 syscall 语义修复

- 测试环境统一到 4 核 / 4GB / 128MB 显存 / 8GB 盘（QEMU 用 -device VGA,vgamem_mb=128；VBox graphicscontroller 仍为 vboxvga）。
- ZH_MAX_FDS 128 → 256（chrome 启动要 100+ fd）。
- clock_gettime 接受 clockid 0..9，CLOCK_BOOTTIME(7) 不再返回 -1。
- 未实现 syscall（nr>=64，如 landlock 444）由 -1(EPERM) 改为 -38(ENOSYS)。
- access(21) 接到 linux_faccessat；rt_sigaction 对 33..64 实时信号直接返回成功。
- idle watchdog 30s → 90s。

结果：chrome 不再崩在 ld.so，也不会被 watchdog 杀掉；一路过 Fontconfig / dbus / NETLINK(97) / inotify(38) / VAAPI，最后 exit=-2 静默结束，仍未打印 DOM。

## 批次 13（2026-11-29）：定位 exit=-2 —— 其实是看门狗

exit=-2 不是 chrome 的退出码，是 task.c 里 12000 tick 超时看门狗打上的标记。也就是说 chrome 不会崩，是**卡住了**。

加了超时快照（task_dbg_take_snapshot / task_dbg_dump），跑完在 shell 上下文打印每个任务：pid / tgid / state / 最后 syscall / futex 地址。实测：chrome 主线程 pid1 与 10+ 个线程停在 futex（地址规律地落在各线程栈顶 +0x3d0），另有 3 个线程停在 epoll_wait(232)，主线程最后是 futex(202)。整机 4s 内零 syscall —— 是用户态自旋或纯等锁，不是内核死循环。

同时把 LX_MAX_EPOLL 8→32、EPOLL_ITEMS 32→128、EVENTFD 8→64、TIMERFD 8→32（chrome 的线程池队列数远超 8），池子耗尽会打印 "pool exhausted" —— 这轮没有打出来，说明不是 fd 池不够。

多进程路线（去掉 --single-process/--no-zygote）仍死在同一处：ld.so dl-machine.h:498 elf_machine_rela_relative 断言，exit=127。单进程路线继续。

## 批次 14（2026-11-29）：线程取证 + exit_group 语义修正

- 快照扩到 7 列：pid / tgid / state / 最后 syscall / futex 地址 / 调度次数 / 用户态 RIP（每次时钟中断写 `dbg_rip`）。中断里不打印，跑完补打。
- 加了计数器：`evfd_write` / `evfd_read` / `epoll_in` / `epoll_hit` / `epoll_timeout` / `futex_wait` / `futex_wake`。实测一轮：11 写 / 10 读 / 41 进 / 10 命中 / 26 超时 / 44 等 / 67 醒 —— **eventfd、epoll、futex 三条链路都是通的**，不是丢了唤醒。
- 调度次数（sw）证明 4 核下各线程都在被轮转（主线程 1000+ 次），不是"饿死某个线程"。
- 抓到一次真崩：`[task] killed: pid=1 vector=13 rip=0x42d48518`（文件 vaddr `0x2d48518`，`int3` + `ud2`，形似 switch/default 的 `__builtin_trap()`），栈上返回地址 `0x42d47aa2`（`0x2d47aa2`）。同一进程在另一次运行里不崩，只是 90s 零 syscall 被 TSC 空闲看门狗收尸。
- 修正 `exit_group`：原来按单线程退出处理，chrome 主线程死后 10+ 个 worker 还挂在 futex 上，`task_run_all` 永不返回。新增 `task_exit_group()`，整组标 DEAD。
- 任务超时看门狗 12000 → 60000 tick（chrome 初始化在本机要 100s+，120s 会误杀）。

## 批次 15（2026-11-29）：栈只有 64KB —— 挖到一个真凶

给崩溃现场加了 rbp 链（6 层）和"最近 12 次用户态 RIP 采样"后，抓到一次干净的 #PF：

```
[task] killed: pid=1 vector=14 rip=0x4203addf rsp=0x5ffeff90 cr2=0x5ffeff98 err=0x6
```

`err=0x6`（页不存在 + 写 + 用户态），`cr2` 比栈底（`0x5fff0000`）低 104 字节：chrome 主线程的 `operator new[]` 一路压栈，**64KB 初始栈不够用，写穿到栈外的未映射页**。之前那些"随机 int3 / 随机野指针"很可能就是栈溢出把返回地址踩了。

改动：初始栈 16 页（64KB）→ **256 页（1MB）**，其余按原布局贴着 1GB arena 顶。

改完之后行为明显变化：不再在主线程早期炸，chrome 能跑到 144s（VAAPI/dbus 阶段），只剩两条收尾问题：
1. 偶发 `cr2=0x4f00000010 err=0x4` 的读故障（落在 ld.so 映射区上方，形似坏函数指针/reloc 空洞）；
2. 90s 零 syscall 的空转（TSC 空闲看门狗收尸）。

同时把 epoll 集合内容打进统计：`[ep] idx=n fds=<fd>/<events>`，能直接看出 timerfd / eventfd 有没有挂进等待集。

## 批次 16（2026-11-29）：栈按需增长 + timerfd 根本没被用

- 主栈改成**缺页按需增长**：`task_stack_grow(cr2, err)`，只认"页不存在（err bit0=0）且 cr2 ∈ [栈顶-16MB, 当前栈底)"的 #PF，补页、清零、建映射，然后 `iretq` 回去重执那条指令。接在 `vmm_page_fault`（COW/文件页）之后、`task_fault` 之前。初始仍映射 1MB，不够就长。
- 两轮实测：没有崩溃、没有 #PF，栈增长逻辑吃掉了原来的早期 `cr2=0x5ffeff98` 那类故障。
- 给 epoll/eventfd 统计加了两个计数器：`tfd_new`（timerfd_create 次数）、`ep_add`（epoll_ctl ADD 次数）。实测 **tfd_new=0** —— chrome-headless-shell 这条路径根本不创建 timerfd，延迟任务靠 `epoll_wait` 的 timeout 走。所以"timerfd 没挂进 epoll"不是 bug，之前那条怀疑可以划掉。
- 现场 epoll 集合：4 个 epoll，每个 1–2 个 fd，全是 eventfd（`0x5F000000+i`）+ 一根 pipe（fd 14/16，events=0x40000001 = EPOLLIN|EPOLLRDHUP）。`ep_add` 只有 7 次。
- 剩下的主流死法仍是"90 秒零 syscall 被 TSC 空闲看门狗收尸"，而 chrome 最后一条日志停在 137s 的 VAAPI 阶段。

## 批次 17（2026-11-29）：64MB 栈 + IPC 计数（pipe 只写了 1 字节）

- 栈增长上限从 16MB 提到 **64MB**。原因：16MB 时 chrome 主线程把栈一路压到 `cr2=0x5efffff8`（正好在 `[0x5f000000, 0x60000000)` 这 16MB 之下），崩在 `allocator_shim::DelegatedAllocFn` 的 `mov %rsi,-0x2b8(%rbp)`，`[rips]` 里同一地址重复 12 次 = 原地死循环重试那条指令。放开到 64MB 后本轮不再崩。
- 说明一下这条的含义：**这次不是野指针，是栈真的往下走了 16MB**，而那块写法是 PartitionAlloc 的分配路径，看起来是"分配失败 → 重试/递归"把栈吃穿了，值得留意。
- 新增 IPC 计数：`[ipc] pipe w/r=1/0 bytes=1/0 sp w/r=0/0 bytes=0/0`。即：整轮启动只往 pipe 写了 **1 次、1 字节**，没人读；socketpair（zygote/IPC 主通道）**一次都没用过**。这基本坐实了"renderer/utility 那条 IPC 通道没建起来"。
- 一并确认：`tfd_new=0`（不用 timerfd）、`ep_add=7`、`epoll_in=40 hit=11 timeout=24`。

## 批次 18（2026-11-29）：两条线一起打

**线 1：那根 pipe 的 1 字节是谁写的** —— 加了 [pipe wr] 打点（pid / slot / 字节数 / 首字节），实测：

```
[pipe wr] pid=1 slot=1 n=1 b0=33
```

就是 chrome 主线程（pid1）自己往 pipe（slot 1）写了 1 个字节 `0x33`（'3'），之后再没人写、也没人读。它更像一个自唤醒字节，不是 IPC 负载。

**线 2：多进程（去 --single-process、保留 --no-zygote）** —— 这轮**没有再出现 ld.so 的 `elf_machine_rela_relative` 断言**（说明绕开 zygote、直接 exec 子进程这条路径本身是通的），确实起了子进程 `pid=16`，但它和主进程随后都死在 int3 型陷阱上：

- `pid=16 vector=13 rip=0x48703d27`，rbp 链 `0x48703d39 → 0x43061271 → 0x44b3049f → 0x424410bd …`
- `pid=1 vector=13 rip=0x42d48518`（还是那块 `int3;ud2` 填充，rbp 链 `0x42d47aa2 → 0x42d47725 → 0x42d4e984 …`）

**顺带发现一个内核侧的解释**：int3 在 ring3 本该是 vector 3（#BP），我们却看到 vector **13**（#GP）——说明 IDT 里 3 号门（#BP）的 DPL 不是 3，ring3 的 int3 直接升级成 #GP。这不影响"chrome 自己 CHECK 失败"的判断，但以后打点会一直显示 13，别被误导。

**结论**：多进程路线的 zygote 老账（ld.so 断言）绕过去了，但子进程还在更早的 CHECK 上挂；单进程路线仍是最远的一条（能到浏览器初始化 137s）。因此默认参数**回退到 `--single-process --no-zygote`**，多进程只留作实验。

## 批次 19（2026-11-29）：把"假 #GP"摘掉以后，真凶是 /dev/shm 的 inode

这一批一共四件事，都是"看起来像死锁、其实是 Chrome 在 CHECK 崩溃/共享内存建不起来"。

**(1) #BP 的 DPL 修好，vector 第一次从 13 变成 3。** `idt_init` 末尾把 3 号（#BP）和 4 号（#OF）门单独重装成 `0xEE`（P=1 + DPL=3）。修之前 ring3 的 `int3` 被 CPU 直接升级成 #GP，日志里永远是 `vector=13`，把 Chrome 自己的 `IMMEDIATE_CRASH` 伪装成"我们的段错误"，白查了好几轮。修之后崩溃现场立刻变成 `vector=3`，并且能确认两处崩溃点（单进程 `0x2d48518`、多进程子进程 `0x48703d28`）都是 **Chrome 主动触发**的，不是页错误。

**(2) `/dev/shm` 每次 open 都新建节点 → inode 不一致 → 共享内存直接放弃。** 这是本轮最关键的一条。Chrome 建共享内存的流程是：`O_CREAT|O_RDWR` 打开 `/dev/shm/.org.chromium.X`，`ftruncate`，然后再用 `O_RDONLY` 打开同一个路径，比较两个 fd 的 `st_ino`。我们以前那个分支是无条件 `file_create_anon()`，每次 open 都是新节点，而 `st_ino` 就是节点指针，必然对不上。Chrome 于是打出

```
ERROR:base/memory/platform_shared_memory_region_posix.cc:381] Writable and read-only inodes don't match; bailing
```

然后 `NOTREACHED` 掉。现在改成按名字缓存（`g_shms[48]`，同一个 `/dev/shm/<name>` 拿同一个节点），并补上 `unlink(87)/unlinkat(263)`：`unlink` 只把名字摘掉、节点跟着还开着的 fd 活，正好是 Linux `shm_unlink` 的语义。同一条报错本轮再没出现。

**(3) futex 的 timeout 以前整个被丢掉。** `task_futex_wait_current()` 以前只吃 `(uaddr, val)`，`r10` 指向的 timespec 根本没读。Chrome 里 `base::ConditionVariable` / `TimedWait` / 各种 `WaitableEvent` 的兜底全靠这个超时，被忽略就等于"所有有时限的等待都变成永久阻塞"。现在的做法：把 timespec 按 100Hz（1 tick = 10ms）折成全局 tick（`g_watch_total`），`sched_tick` 每 tick 扫一遍所有 `TASK_FUTEX` 线程，到点就以 `-110`（ETIMEDOUT）唤醒；`FUTEX_WAIT_BITSET` 的绝对时间按 CLOCK_MONOTONIC 处理，已经过点的直接返回不挂起。

**(4) FUTEX_WAIT_BITSET / WAKE_BITSET 的掩码以前是摆设。** 老实现一律"同地址就唤醒"。Chrome 的 `JobTaskSource`（ThreadPool 的 job 状态机）恰恰用不同 bit 区分"有活干"和"要退出"，多余的唤醒会把它推进非法状态——上一批那个 `int3` 就落在引用 `JobTaskSource` / `DataPipeConsumerHelper` 的那团代码里。现在每个等待者记 `futex_bits`，唤醒要求 `(等待者掩码 & 唤醒掩码) != 0`。改完这一条，**主线程不再 CHECK 崩溃**（`vector=3` 那两行消失），第一次稳定停在"等锁"上。

**顺带补的诊断能力**（不然根本看不出上面这些）：

- 超时快照多了三样：用户态 `rsp` 处的返回地址、`rbp` 链 8 层、每线程最近 8 次 syscall 的 `(nr, a, b)` 参数环（`[N6] 每个线程最近 8 次 syscall 的参数环`）。
- 于是主线程的现场第一次读得出来：`nr=202 futex`，`chain = 0x420ce2a0(pthread_mutex_lock 的调用点) → 0x42f08e2c → 0x449fd09e → 0x449fa51a → 0x4458b487 → …`，也就是**卡在 pthread_mutex_lock 上**，锁字在高区（`0x1024...`，VMM_HIGH 段）。工作线程则清一色停在 `base::ConditionVariable::Wait`（`ret=0x60be42cc`，glibc 的 `pthread_cond_wait`）。

**三个对照实验（都是否定结论，省得以后再试）**：

- `elf cb`（URL 换 `about:blank`）：一样卡到 90 秒看门狗，说明瓶颈在浏览器启动/事件循环，跟 `data:` URL 解析无关。
- `elf cm`（去掉 `--single-process`，多进程）：两边都 `vector=3` 崩，子进程 `0x48703d28`、主进程 `0x42d48518`，仍是 Chrome 自己的 CHECK。
- QEMU `-smp 1` 单核跑：结果与 4 核一致。顺便确认 `smp: 1 CPU(s) from MADT` —— **zh_OS 压根没起 AP**，所以之前怀疑的"多核丢唤醒竞态"可以划掉。

**当前卡点（下一步）**：主线程在 `pthread_mutex_lock` 上等一把位于高区的 mutex，15 个工作线程全部空闲在条件变量上。要么这把锁的持有者已经被我们弄死了/永远不跑，要么 lock 字本身被写坏（高区里那个地址正好是共享内存/栈的映射区）。下一步按锁字内容（owner TID）反查是哪个线程持有，再对那个线程的状态下判断。

## 批次 20（2026-11-29）：条件变量背后是 REQUEUE，然后 chrome 开始"等事件"

批次 19 结束时主线程稳定停在 `base::ConditionVariable::Wait`，所有工作线程也停在那里。
这一批把它拆开了，卡点往前推了两大步。

**1. futex REQUEUE / CMP_REQUEUE 以前是假动作**

glibc 的 `pthread_cond_broadcast` 在切换等待代（G1）时走的是 `FUTEX_REQUEUE` /
`FUTEX_CMP_REQUEUE`，把等待者从 `__wseq` 搬到 `__g_signals` 上继续睡，而不是直接唤醒。
我们过去对未知 futex op 一律 `return 0`，等于"报告成功但一个人都没动"，broadcast 之后
的线程就永远睡死。

现在 `task_futex_requeue()` 真做了：先唤醒最多 `nr_wake` 个，再把最多 `nr_requeue`
个挪到 `uaddr2`（只改等待地址，状态仍是 `TASK_FUTEX`），返回两者之和；
`CMP_REQUEUE` 先比对用户字，不符回 `EAGAIN`。

效果：主线程**不再自杀**，也不再卡在 condvar，而是走进浏览器消息循环的 `ppoll`。

**2. 音频这条线整条绕开**

chrome 加了 `--disable-audio-output` 和 `--disable-features=...,AudioServiceOutOfProcess`。
上一批那个 `gen/media/audio/pulse/pulse_stubs.cc` / `dlopen(` 的等待点再没出现。

**3. 把 `--disable-software-rasterizer` 去掉**

`--disable-gpu --disable-gpu-compositing --disable-software-rasterizer` 三个一起上，
软件 GL 兜底也没了，viz 永远等不到 GPU 通道。只留 `--disable-gpu` 之后，chrome 从
`viz_main_impl.cc:87` 一路走到 `configured_proxy_resolution_service.cc:834`（网络上下文
初始化），日志时间戳从 137s 推到 222s。另外补了 `--disable-background-networking`、
`--disable-component-update`、`--disable-sync`、`--disable-extensions`、`--no-first-run`
这些 headless 常规项。

**4. 看门狗从 90s 放到 360s，确认"不是死，是等"**

`LX_TSC_30S` 改成 1080e9（≈360s）。放到 456s 才收，chrome 全程有日志、有缺页，说明它
不是卡死在内核，而是停在用户态的一个等待上。

**5. 诊断能力（本批新增，后续都靠它）**

- 快照新增 `rips=`：每线程最近 12 次用户态 RIP 采样，静止线程会给出同一个地址，
  空转线程给出一小撮地址轮转。
- `poll/ppoll` 干等超过 3 秒时打 `[pwait]`：每个 fd 的 `events`/`revents` 加上归类
  （pipe 的字节数、eventfd 计数、socketpair 槽位、timerfd 过期数）。
- `[ustk]`：阻塞在 syscall 里的线程，用 live regs 的 `rsp` 扫用户栈，把落在
  chrome `.text` / libc 窗口里的值打出来，当"穷人的 backtrace"。

**6. 当前现场（本批结束）**

主线程 `pid=1` 停在 `ppoll(nfds=2, timeout=NULL)`，两个 fd 是：

- `fd=10`：pipe 读端，`n=0`、`rd=1`、`wr=1` —— 一个字节都没人写
- `fd=9`：**socketpair 的写端**，却挂着 `POLLIN`

其余 5 个线程在 `epoll_wait`，12 个在 futex，`pid=2` 在 `poll(nfds=2)`。
chrome 自己的 `--timeout=12000` 从头到尾没触发过 —— 说明**浏览器主循环还没跑起来**，
主线程是在主循环之前的某个等待里（网络上下文 / viz 通道）。

下一步两个方向：
1. `[ustk]` 已经把调用链捞出来了（`0x4203e050` 反复出现，是消息泵那一层），
   继续往上解到具体模块；
2. `fd=9` 是写端却被 `POLLIN` 盯着，怀疑 `socketpair()` 两端的 `off` 标记有问题，
   写个最小用例在 zh_OS 里验一遍 `socketpair` 的读写端语义。


---

## 批次 21（2026-11-29 下午）：整机冻结的真凶是 hlt，不是 chrome

**1. 复核上一批的结论时发现两个"记忆与现实不符"**

- `g_chrome_argv[]` 里 `--disable-gpu-compositing` / `--disable-software-rasterizer`
  其实还在（VBox 截图 `n6dev_vbox_1.png` 的 argv 列表逐条对上了），上一批以为删掉了。
  本批按原意删除，并把音频线彻底关掉：新增 `--disable-breakpad`、`--disable-crash-reporter`。
- `qemu_watch.py` 打印的 `ticks=0` 是**读数失效**（全程 0，但串口里 `[pf] tick=17242`
  明明在涨）。真正有效的观测是 `rip` 和串口。

**2. 整机冻结（本批核心修复）**

现象：`elf cr` 跑到 `[pf] pages=13248 tick=11871` 之后再无任何输出，
QEMU monitor 采到的 RIP 在 150 秒里钉死在 `0x10f77d`，`[pwait]` 也不再刷新。

定位：`lx_idle_tick()` 结尾原来是无条件 `sti; hlt`。PIT 一旦停摆，CPU 就永远停在
hlt 上，连它上面那段"100ms 没 tick 就强制 EOI + pit_init"的自愈逻辑都没机会跑第二次
（自愈逻辑在 hlt 之前，只能执行一次）。

改法：只有"上一轮确实涨过 tick"才允许 `sti; hlt`；否则改成 `sti` + 4000 次 `pause`
自旋后返回，让调用方转一圈重新进自愈分支。正常情况仍然 hlt 省 CPU。
改完 RIP 换到 `0x10f799`（自旋那段），整机不再永久停死。

**3. 当前现场（与批次 20 同构，但证据更硬）**

主线程仍是 `ppoll(nfds=2, inf)`：`fd=10` 空 pipe 读端（有写端、零字节）、
`fd=9` 是 **socketpair 写端**却挂 `POLLIN`。`[pwait]` 每 3 秒刷一次，证明它一直在
被唤醒-重试的循环里，而不是死在某个原子操作上。

代码层复核了 socketpair 语义：`lx_sp_idx` 用 `tab[fd].off` 区分端点，
`lx_sp_write` 写 `buf[ep]`、`lx_sp_read` 读 `buf[ep^1]`、`lx_sp_revents` 用 `count[ep^1]`
算 `POLLIN` —— 三者自洽，"写端挂 POLLIN"在 Linux 里也是合法请求（socketpair 双向），
所以**不是 revents 算错**，而是确实没有对方来数据。

**4. 结论与下一步**

`--timeout=12000` 全程不触发，说明卡点在浏览器主循环之前，最可能是"等某个子进程握手"：
空 pipe 有写端却永不写字节，正是"对端进程没起来/没 exec 成功"的形态。
下一步：把 `[ustk]` 栈里反复出现的 `0x4203e050` 用 rodata 引用扫描定位到具体模块，
确认它是不是 `SandboxHostLinux` 一类的握手等待；若是，则要么补上那条子进程链路，
要么绕开（headless shell 上试 `--no-zygote` 之外的组合）。

---

## 批次 22（2026-11-29 傍晚）：全线程快照证明"不是卡死，是没人叫醒它"

**1. 上一批的"整机冻结"其实是全线程都在睡**

把看门狗窗口降到 150 秒专门取一次全任务快照，`[wd]` / `[stuck]` 显示
**28 个线程没有一个处于可运行态**：

- `pid=1` `nr=271`（ppoll，就是 `SandboxIPCHandler::Run()` 那个 `poll(pfds,2,-1)`）
- `pid=2` `nr=7`（poll）
- 7 个线程 `nr=232`（epoll_wait）、18 个线程 `nr=202`（futex）

也就是说 chrome 不是死了，而是**整套事件图都停在"等"上**，没有任何事件源会再来。

**2. 计数器给出的两条硬事实**

- `[ev] ... tfd_new=0` —— chrome **一次 `timerfd_create` 都没调过**。
  说明它用的是 libevent 那套（eventfd 唤醒 + epoll_wait 的 timeout 充当定时器），
  所以我们之前对 timerfd 的所有猜测都不适用。
- `[ep]` 里四个 epoll 集合只挂了 eventfd（`0x5f000001` 这种）和个别真 fd，
  没有定时器；`epoll timeout=29` 说明超时通道是通的。
- `[ipc] pipe w/r=1/0 bytes=1/0` —— 有 1 个字节写进了某个 pipe，**从来没被读走**；
  `sp w/r=0/0` 说明 socketpair 一个字节都没走过。

**3. 顺带修掉一个真 bug：`TFD_TIMER_ABSTIME` 被当成相对时间**

`linux_timerfd_settime()` 里 `flags` 直接 `(void)` 丢掉，一律 `expire = now + value`。
按 ABSTIME 设的绝对时刻会被再加一次 `now`，到期点被推到几小时后——
正好是"所有线程都睡死、看门狗收尸"的形态。现在区分 `flags & 1`：
ABSTIME 时 `expire_tick = value`（与 `clock_gettime` 同刻度），否则维持相对语义。
（本批 chrome 没用到 timerfd，但这条迟早会咬人，libevent 分支和将来的组件都会走。）

**4. 结论**

卡点不在"某个 syscall 实现错了"，而在**一条消息/唤醒在半路丢了**：
有 1 个字节进了 pipe 却没人读，主线程在 `ppoll` 上永久等，
其余线程都在 epoll/futex。下一步要查的就是这 1 个字节的读者是谁：
在 `[pipe wr]` 里补上 fd 号、在 `[pwait]` 里补上 slot 号，两边一对就知道是
"写错了槽位"还是"读者根本没被创建"。

---

## 批次 23（2026-11-29 夜）：ppoll 不是主线程，那一字节也不在它的管子里

**1. 补上 fd/slot 后，两个猜测同时被否掉**

`[pipe wr]` 现在带 fd 号，`[pwait]` 现在带 pipe 槽位号。实测：

```
[pwait] nfds=2 inf=1 | fd=10 pipeR slot=0 n=0 rd=1 wr=1 e=1 r=0 | fd=9 spW slot=0 e=1 r=0
[pipe wr] pid=17 fd=13 slot=1 n=1 b0=33
```

- 那个 ppoll 盯的是 **slot 0** 的 pipe 和 **slot 0** 的 socketpair；
- 那 1 个字节写进的是 **slot 1**（fd 13），跟它无关。
  → “写错槽位”不成立，`lx_pipe_idx` 的映射是对的。

**2. 更重要的更正：一直被我当成“主线程”的那个 ppoll，本来就是永久等待**

`fd=9` 是 socketpair 的**写端**、`fd=10` 是 pipe 读端、两个都挂 `POLLIN`、`timeout=-1`，
这正是 `content/browser/sandbox_ipc_linux.cc` 的 `SandboxIPCHandler::Run()`：
它天生就是“永远等渲染进程来消息”的线程。zh_OS 里所有线程共享同一个 tgid，
`[wd]` 打的 `pid=1` 是**进程号**不是线程号，所以我之前“主线程卡在 ppoll”的判断是错的。

**3. 于是“谁卡住了”要重新回答**

`[stuck]` 的 28 行里没有一个可运行态：`pid=2` 在 `poll(nfds=2)`，7 个在 `epoll_wait`，
18 个在 `futex`。也就是说 chrome 完成了能做的初始化，然后**整个事件图静止**：
没有待处理任务、没有挂起的定时器（`tfd_new=0`，`epoll timeout` 也停在 29 不再涨）。

这就是“在等一个永远不会来的 IPC 回复”的形态，而不是某个 syscall 实现错误。

**4. 本批还附带确认：早期闪崩是间歇性的**

同一个 ISO 连跑两次，第一次 `elf cr` 在加载完 `libatk-bridge` 后
`vector=14 #PF cr2=0x0 rip=0x600a2fd0`（libc 里空指针），`t_run_end=5115` 就结束了；
重跑则正常走到上面的静止态。这类“run-to-run 行为漂移”后面必须在结论里留出余量，
不能把单次崩点当唯一现场。

---

## 批次 24（2026-11-29 深夜）：Mojo 报错点在报文校验，socketpair 丢了消息边界

**1. 抓到一条决定性的 chrome 自己的日志**

把串口里 chrome 的 stderr 单独筛出来，卡死前的最后一行是：

```
[0101/000237.740000:ERROR:mojo/public/cpp/bindings/lib/validation_errors.cc:136]
Invalid message: VALIDATION_ERROR_UNEXPECTED_STRUCT_HEADER
```

这不是"等不到事件"，而是**收到的报文被 Mojo 判为非法**：结构头对不上，
说明字节流里消息的边界被打乱了。

**2. 根因：socketpair 是纯字节流，Chrome 用的是 SOCK_SEQPACKET**

`linux_socketpair()` 认了 `SOCK_SEQPACKET(5)`，但 `lx_sp_t` 只有一个字节环，
`read()` 永远"有多少给多少"。SEQPACKET 的语义是**一次读写正好一条消息**：
- 两条小消息会被合并成一次 read → 结构头对不上；
- 一条大消息被切开 → 尾巴被当成新消息头。

于是 Mojo 直接把整条通道判死，浏览器主循环再也收不到启动阶段的回执。

**3. 修法**

`lx_sp_t` 增加每个方向的消息长度队列（`mlen[2][16]`、`mhead/mcount`）和 `seqpacket` 标记：

- 写：一条 `sendmsg` / 一次 `write` 就是一条消息，记长度；放不下就等（不切开），
  超过 4KB 返回 `EMSGSIZE(-90)`。
- 读：只返回队首那一条；调用方缓冲比消息小就截断并**把这条剩下的字节整条丢弃**
  （Linux 的 `MSG_TRUNC` 语义），绝不留到下一次 read。

**4. 效果**

改完后连跑两轮：`VALIDATION_ERROR` 计数 **0**，chrome 的时钟稳定推进到 232s，
不再在 237s 那里被 Mojo 掐断。

新的停点在 **bluetooth/dbus 之后**（`bluez_dbus_manager` 报完 "Floss manager
service not available" 就静止），下一批从这里接着查；顺带把 `WebBluetooth,Bluetooth`
加进 `--disable-features` 做对照。

---

## 批次 25（2026-11-29 收尾）：停点稳定在 237s，epoll 兜底无效但暴露了顺序

**1. 停点复现性很好**

bluetooth 关掉（`--disable-features=...,WebBluetooth,Bluetooth`）后连跑多轮，
chrome 自身的时钟每次都停在 **233～237 秒**之间，最后一到两条日志固定是：

```
dbus/bus.cc:405 Failed to connect to the bus: Could not parse server address
device/bluetooth/dbus/bluez_dbus_manager.cc:209 Floss manager service not available
dbus/object_proxy.cc:572 Failed to call method: ...NameHasOwner...
```

之后整机进入"全线程静止"。`VALIDATION_ERROR` 保持 0 —— 上一批的 SEQPACKET 修复是稳的。

**2. 试过但无效的一招：给 epoll_wait(-1) 加 2 秒兜底**

理由：卡死现场 7 个线程都钉在 `epoll_wait(-1)`，如果 MessagePump 漏了延迟任务，
让它定期返回 0 可以重新武装定时器。实测**停点一动不动**（还是 237s），
说明主循环不是"漏了定时器"，而是真的在等一条不会来的消息。

（这个兜底保留了：`epoll_wait(-1)` 返回 0 在 Linux 语义里完全合法，
将来修好唤醒源也不会被它影响。）

**3. 下一步的明确目标**

`dbus/bus.cc:405` 那句 `Could not parse server address: Unknown address type`
是 libdbus 的**地址解析**失败，不是 connect 失败 —— 说明 chrome 拿到的 bus
地址字符串本身就是空的/非法的。两条路：
- 给 `DBUS_SESSION_BUS_ADDRESS` / `DBUS_SYSTEM_BUS_ADDRESS` 一个合法但连不通的值，
  让它走"连接被拒绝"的快速失败分支（而不是解析失败这条不确定路径）；
- 或者直接合成一个最小的 `/run/dbus/system_bus_socket`，让连接立刻 ECONNREFUSED。
先把这句日志消掉，再看停点会不会后移。

## 批次 26：致命异常改成"整进程收尸"，ANGLE 绕开 Vulkan

### 26.1 现象：不是"静止"，是我们的内核把死锁伪装成了静止

批次 25 停在 chrome 自身时钟 233～247 秒，最后是 dbus 地址解析失败，然后 28 条线程全灭活性。
串口里唯一能解释"机器还活着但什么都不动"的线索是 `chrome watch: rip=0x10fb2a` 反复打印 ——
反汇编 `0x10fb2a` 落在 `lx_idle_tick+0x2e0` 的 `pause` 自旋段（批次 21 加的那个 4000 次兜底）。
也就是说 CPU 一直在"某个无限 syscall（`ppoll` / `epoll_wait(-1)`）→ `lx_idle_tick` 自旋 → 回来 → 再进"
这个环里空转，其余线程全睡死。**它不是崩了，是我们把一个合法的阻塞当成了活着。**

同一份日志里还捞到一个此前被漏掉的事实：

```
[task] killed: pid=26 name=/chrome/chrome-headless-shell vector=3 rip=0x00000000453f3d6a ...
```

`0x453f3d6a`（文件偏移 `0x53f3d6a`）是 `ud2`，紧挨着前一条 `0x53f3d69` 的 `int3` —— 这正是
Chromium `IMMEDIATE_CRASH()` 的机器码形状（`int3` 打点、`ud2` 兜底），也就是某个 `CHECK()` 断言
失败。它前面一条指令是 `syscall(202, ...)` = `FUTEX_WAIT`。

**这里暴露的是内核的一个语义错误**：致命异常（`#BP` / `#UD` / `#GP` / 页错误）在 Linux 上是
"发信号给**整个线程组**"，默认动作直接终止**进程**。我们以前只把出错的那一条线程标 `TASK_DEAD`，
"the machine keeps running"。于是那条线程攥着的锁、条件变量、引用计数全部悬空，剩下 27 条线程
永远等不到 wake —— 真正的死锁是我们自己造出来的，而且它还伪装成"整机静止"，每轮实验白等十分钟。

修法（`kernel/task.c` 的 `task_fault()`，打印完诊断之后）：

- 按 `cr3` 找出同一线程组的所有任务（`cr3 != 0` 才是用户进程，内核/Shell 路径不动）；
- 除当前这条外的 `TASK_FREE` / 已 `TASK_DEAD` 之外全部标 `TASK_DEAD`，`exit_code = -1`，
  `term_sig` 按异常分（vector 3 记 SIGTRAP(5)，其余记 SIGSEGV(11)）；
- 打印 `[group] also_killed=N`，末尾那行改成 `(fatal: whole thread group torn down)`。

**实测**（QEMU，`elf cr`，tag `gr1`）：早期那个间歇性 libc 空指针
（`vector=14 cr2=0x0 err=0x5 rip=0x60b80436`，`err=0x5` = 页存在但被特权挡住，说明我们有
"页 0 映射成 supervisor"这种和 Linux 不一致的边角）一发生，`[group] also_killed=9`，
`cr: task_run_all returned`，`t_run_end 10852`，Shell 提示符立刻回来。
**同一份 ISO 在改之前是永久卡死**，改之后 20 秒内出结论。

### 26.2 复跑对照：停点不是崩溃，是真死锁

`gr2`（同一 ISO，400s 窗口）走到了 chrome `000247.78`，最后两条是
`ui/gl/angle_platform_impl.cc:39 vulkan_icd.cpp:391 ChoosePhysicalDevice: Preferred device ICD not found`
和 `media/gpu/vaapi/vaapi_wrapper.cc:1652 drmGetDevices2() has not found any devices`，
然后又是 `chrome watch: rip=0x10fb2a` 空转，没有 `[task] killed`、没有 `[group]`、没有回 Shell。
→ **说明 233～247 秒处的停点不是异常，是"全员合法阻塞 + 没有任何事件源"**，和 int3 是两件独立的事。

顺带确认：`--disable-features=Vulkan,...` 并不阻止 ANGLE 自己去挑 Vulkan physical device，
所以坐标轴上多了一个嫌疑点 —— ANGLE 建 `VkDevice` 时没有任何 ICD JSON，可能钉死在那里。

### 26.3 试改：强制 ANGLE 走 SwiftShader（未验证出效果）

`shell/cmd_elf.c` 的 `g_chrome_argv[]` 在 `--disable-gpu` 之后插入
`--use-angle=swiftshader --use-gl=angle --disable-vulkan-surface`，让 ANGLE 完全不碰 Vulkan。

`ss1` 复跑没走到 247 秒就在 `vector=13`（#GP）死在 `0x42ba6848`（文件 `0x2ba6848`，
`mov 0x98(%rcx),%rdi`，`rcx` 非规范地址 → #GP 而非 #PF），`t_run_end 9917`，
`[group] also_killed=10`，Shell 正常回来。**这一刀的效果无法归因**：三次同 ISO 复跑分别死在
libc 空指针（tick 10852）、247 秒死锁、V8 inspector 非法指针（tick 9917），位置和时刻全不重合 ——
这是"跑一次一个样"的内存/时序问题，不是某个 flag 能解释的。flag 先留着（无害），但结论只认下一批。

### 26.4 本批结论与下一步

1. **内核语义修正（已生效）**：致命异常整组收尸。这是本批唯一确定的改进，且它把"十分钟白等"
   变成了"二十秒出结论"，后面每一轮实验的迭代速度直接提上来了。
2. **N6 仍未达成**：`--dump-dom` 依旧没有输出过 DOM。
3. 下一步优先级：(a) 查"页 0 在用户地址空间里是 supervisor 映射"这个不一致（`err=0x5` vs Linux
   的 `err=0x4`）；(b) 给 233～247 秒的死锁找事件源 —— 现在有了 `[group]` 这条快速反馈通道，
   可以放心大胆地加探针而不用担心又白等十分钟；(c) 那个"一次一个样"的随机崩溃需要先定性：
   把同一 ISO 连跑五次、记录每次死点，看它到底是随机还是有个共同的触发条件。

## 批次 27：把"全任务定格"从杀任务分支里搬出来（4 秒一行），以及早期随机崩溃定性

### 27.1 为什么要把探针搬到常态路径

批次 25 那个"每人停在哪"的 `[wd]` 清单藏在 540 秒的杀任务分支里。实验窗口只有 400 秒，
**这个分支永远走不到** —— 也就是说，批次 22 那次"28 条线程没有一个可运行"的结论，
是靠一次 620 秒的运气窗口碰出来的，之后再也复现不了。这是探针位置错了，不是现象变了。

改动（`kernel/syscall64.c`）：

- 新增 `lx_wd_tasks()`，每 4 秒的空闲心跳就把当前所有任务打一行：
  `pid / st / last_nr / urip / futex=`。
- `urip` 取 `syscall_rip`（进入系统调用那一刻的用户 RIP），退化时才用 `dbg_rip`；
  `futex=` 只在 `st=6` 时打。有了这两列，"野指针崩在哪里"和"在等一个永远不会来的消息"
  就能分开看。
- 每 4 秒的 `syscall64_trace_dump()` 只留前三次，避免串口被刷爆；任务定格每轮都打。
- 顺手补了 `lx_wd_hex()`：`show_hex64` 是 `task.c` 里的 `static`，`syscall64.c` 用不了，
  第一次重编就是 `implicit declaration of function 'show_hex64'`。

### 27.2 定性结论：早期随机崩溃已经是当前主要矛盾，不是 247 秒死锁

同一份 ISO 连跑四次（`gr1` / `gr2` / `ss1` / `wd1`），死点完全不重合：

| 跑次 | 结束方式 | 死在 chrome 时钟 | tick |
|---|---|---|---|
| `gr1` | `vector=14 cr2=0x0 err=0x5`，libc `0x60b80436` | ~127s | 10852 |
| `gr2` | **没崩**，247 秒处全员阻塞 | 247s | ~15800+ |
| `ss1` | `vector=13` 非规范地址 `0x42ba6848` | ~124s | 9917 |
| `wd1` | `vector=14 cr2=0x16558 err=0x5`，`0x43c46ebd` | 126s | 9171 |

四次里三次在 90～130 秒崩，一次走到 247 秒。**所以"247 秒死锁"是被三次早死掩盖住的**，
批次 25/26 花在那上面的推理，样本其实只有一次。

`wd1` 那次的信息量最大：

- 出错线程是 **ThreadPool worker**：返回地址链 `base/task/thread_pool/worker_thread.cc`
  的 `TimedWait`、`ThreadPool_RunTask`，任务体在 `SiteProcessCountTrackerKey` 附近。
- `cr2=0x16558`、`err=0x5` —— **低地址、页存在、被特权挡住**。Linux 上读一个没映射的
  低地址给的是 `err=0x4`（页不存在）。`err=0x5` 说明命中的是**我们内核那套 0～1GB
  supervisor 恒等映射**，也就是"用户态拿了个野指针，恰好落在内核映射区"。
- `[stk]` 里躺着 `0x0000000003938700`（十进制 60000000）和 `0x0000102400264480` ——
  **本该是返回地址的槽位里坐着数字**，这是栈被写穿的形状，不是"指针算错"。

### 27.3 下一步（写死在这里，免得又飘）

1. `err=0x5` 这个不一致要先消掉：用户地址空间里 0～1GB 的 supervisor 恒等映射要么改成
   "页不存在"，要么干脆不挂。这样任何野指针都会退回 `err=0x4`，和 Linux 一致，
   而且**不会再出现"野指针读到内核内存却不报错"**这种更坏的情况。
2. 栈被写穿要有硬证据：给每个线程的内核栈和用户栈两头放魔数，`sched_tick` 里比对，
   溢出就打 `[kstk over] pid=...`。这比继续猜 flag 有用。
3. 247 秒那条线在早期崩溃压下去之前不要再看 —— 样本只有一次，统计上没意义。

## 批次 28：内核栈 8K → 32K，加栈底魔数；以及"8K 溢出说"被否掉

### 28.1 动机：一个 4KB 缓冲住在 8KB 的栈上

`kernel/task.h` 里 `TASK_KSTACK_BYTES` 原来是 **8192**，而 `linux_write()` 一个函数就在栈上开
`uint8_t buf[4096]`。中断帧、`struct regs`（22 个 qword）、以及中断里 `sched_tick` 还要再压一层，
全部共用这一块 8K。溢出后的走向很难看：`phys_alloc_frames(2, 16)` 拿到的是两块相邻页，
**溢出会直接盖住下一块内核栈**，表现就是"随机线程随机时刻寄存器变成野指针"。

顺带一个更根本的点：`struct regs \*r` 本身就住在这块内核栈上。栈被写穿 → `iretq` 之前的
寄存器现场是垃圾 → 回到用户态立刻用一个垃圾值当指针 → 崩在一个和出事点毫无关系的地方。
这条因果链正好能解释批次 27 那四张表里"四次四个地方"。

改动：
- `TASK_KSTACK_BYTES` 8192 → **32768**（64 个槽位满打满算 2MB，机器 4096MB，无压力）；
- 新增 `kstack_seal()` / `kstack_check()`：每块栈底写 `KSTACK_MAGIC`（`0x4B535441434B4D47`），
  `sched_tick` 每 64 tick 扫一遍，被改就打 `[kstk over] pid= st= nr=`；
- 六个分配点（4 处任务创建 + 2 处 clone）全部封底。

### 28.2 结果：这一刀没治好，但把方向排除了一条

`ks1`（`elf cr`，410s 窗口）：`t_run_end 7645`，**比之前任何一次都早**。
`vector=14 cr2=0x8 err=0x5`，`[group] also_killed=2` —— 全进程只有 3 条线程时就死了，
串口里**一条 `dbus` 都没有**，说明连 chrome 的早期初始化都没走完。
`[kstk over]` 计数 **0** —— 32KB 下栈底魔数一动没动。

所以：
1. "8K 内核栈被 `linux_write` 的 4KB 缓冲吃穿" **不是**随机崩溃的主因（至少不是这几轮的主因）。
   32KB 这个改动本身留着（余量本来就该有），但不能算修复。
2. 崩溃形状开始收敛成一个特征：**读 0x0 / 0x8 / 0x16558 这种个位数/几万的低地址，
   且 `err` 恒为 `0x5`**。`err=0x5` = 页存在 + 被特权挡住，即命中的是内核那套 0～1GB
   supervisor 恒等映射。也就是说这些不是"访问未映射内存"，而是**空指针类解引用**，
   只是 Linux 会给 `err=0x4`、我们会给 `err=0x5`。
   `cr2=0x8` 尤其典型：`NULL->field` 的第二/三个成员。

### 28.3 结论

随机崩溃不是栈溢出，也不是野指针乱飞，而是**代码在拿空指针/半初始化结构解引用**。
这解释了两件事：为什么崩点总在 `base::` 的线程池/任务派发这类"对象可能还没建好"的地方，
以及为什么重跑会变（哪条线程先走到那一步取决于调度次序和帧分配顺序）。

下一步不再加容量，改去查"谁在拿空对象"：既然 `err=0x5` 和 `err=0x4` 的区别会误导所有
后续判断（比如把空指针误读成"读内核内存"），先把用户地址空间 0～1GB 这段和 Linux 对齐
（指向不存在的页），任何空指针都会变成干净的 `err=0x4` 且 `cr2` 精确可读。

## 批次 29：V8 cage 排除，"单进程"这条路被 CHECK 判死，多进程复活

### 29.1 先排掉内存：cage 全都拿到了

上一批把崩溃归成"空指针解引用"。最像的嫌疑是 V8 的 cage 保留区没拿到（x64 上按 4GB 量级
一次性 mmap），于是 V8 在一个半初始化的堆上跑，后面到处空指针。加了 `[cage]` 打点
（只盯 >=1GB 的匿名 mmap，打 want/got 两列）：

```
[cage] prot=0 want=0x1000f0000  got=0x100000000000      ← 4GB+
[cage] prot=0  want=0x800000000 got=0x1001000f0000      ← 32GB
[cage] prot=0  want=0x800000000 got=0x1009000f0000      ← 32GB
[cage] prot=0  want=0x800000000 got=0x10011000f0000     ← 32GB
[cage] prot=0  want=0xffffff000 got=0x10019000f0000     ← ~4GB
[cage] prot=0  want=0x400000000 got=0x10029000ef000     ← 16GB
```

六次全部拿到，地址落在 16TB 那段 2TB 懒映射区里，连续、不重叠。
**"cage 拿不到"这条排除。** 这个打点留在代码里（8 行上限，对串口无害）。

### 29.2 同一份 ISO 不再崩随机点了：直接停在 int3 上

`cg1`（340s 窗口）：没有早期随机崩溃，一路走到 `t_run_end 14777`，
`vector=3 rip=0x453f3d6a`，`[group] also_killed=27`（整组 28 条线程）。

`0x453f3d6a`（文件 `0x53f3d6a`）是 `ud2`，前面 `0x53f3d69` 是 `int3` —— **这根本不是断言现场，
而是 Chromium 公共的 `IMMEDIATE_CRASH()` 蹦床**。所有 `CHECK` 失败最后都跳到这一小块。
真正的调用者要看栈：

```
stk: 0x453c9d84 0x453f3f18 0x6faa8305 2
fp0=0x453f3f18 fp1=0x453f3a78 fp2=0x453f3a1a fp3=0x433eff08
fp4=0x440699ca  ← content/renderer/render_thread_impl.cc  InitializeCompositorThread
fp5=0x4a1eb8ca  ← RenderThreadImpl::Create
```

`0x453c9d84` 用 refscan 查出来自 `content/browser/screenlock_monitor/screenlock_monitor.cc`，
旁边就挂着字符串 `!g_screenlock_monitor`。

结论很直接：**这个 CHECK 是在单进程模式下"浏览器进程里再创建一份 renderer"时触发的**。
浏览器和 renderer 挤在一个进程里，`ScreenlockMonitor` 这类单例被构造两次，`CHECK(!g_...)` 直接炸。
这不是我们内核的 bug，是 Chromium 对 `--single-process` 自己就不支持，
我们只是第一次把"炸"这件事看清了（以前它表现为"整机静止 10 分钟"）。

### 29.3 顺手把多进程路线重新试了一次：它活了

`elf cm`（不带 `--single-process`/`--no-zygote`）：串口里出现**多个独立 cr3**，
`clone: pid 7 -> tid 15`、`pid 13 -> tid 16`…… 说明 zygote fork 出来的子进程真的拿到了自己的地址空间，
chrome 时钟一路走到 `000216.87`，**没有 int3、没有 `[task] killed`、没有 `[group]`**，
最后是被我的 340 秒窗口掐掉的，不是自己死的。

这条路线在早期批次里被判过死刑（"两边都 CHECK"，死在 ld.so reloc 断言）。
现在能跑过 216 秒，说明批次 19 之后那些修复（execve 节点懒映射、ld.so blob 预重定位、
按需栈、SEQPACKET 消息边界）把它的地基补上了。

### 29.4 下一步

单进程路线到此为止 —— 它是被 Chromium 自己判死的，再优化内核也过不去。
**主战场切到 `elf cm`**：给它 600 秒窗口跑满，看多进程能不能越过 240 秒那个坎；
如果能，`--dump-dom` 就有了真正的希望。同时把 `g_chrome_argv_mp[]` 补齐
（`--disable-breakpad`/`--use-angle=swiftshader` 等，和单进程那份对齐），
免得两条路线参数不一致导致结论互相污染。

## 批次 30：多进程跑满 624 秒，FATAL 文本捞出来了 —— 缺的是 SCM_RIGHTS

### 30.1 参数对齐 + 640 秒窗口

`g_chrome_argv_mp[]` 补齐成和单进程那份一致（`--use-angle=swiftshader`、`--disable-breakpad`、
`--disable-audio-output`、`--disable-features=...Bluetooth` 等），只是不带
`--single-process`/`--no-zygote`，`--timeout` 抬到 20000。

### 30.2 结果：`t_run_end 62442`

`elf cm` 跑了 **624 秒**才结束（窗口 640 秒）。对比：
单进程那条线在 `t_run_end 14777` 就被 Chromium 自己的 CHECK 判死了。

崩溃现场 `vector=3`，pid=12，而 `[stk]` 那六个 qword 是 ASCII 文本：

```
0x65626d65206e6120  = " an embe"
0x00000a2e72656464  = "dder.\n"
0x30302f313031305b  = "[0101/00"
0x3033392e34323130  = "0124.930"
0x415441463a303030  = "000:FATA"
0x702f6f6a6f6d3a4c  = "L:mojo/p"
```

拼起来就是 Chrome 正在往栈上缓冲区拼的一行 FATAL 日志。按这个线索回串口里 grep，原文拿到了：

```
[0101/000124.930000:FATAL:mojo/public/c/system/thunks.cc:40]
Mojo has not been initialized in this process.
You must call mojo::core::Init() as an embedder.
```

注意时间轴：chrome 自己的时钟才 124.93 秒，实际墙钟已经 624 秒 —— **多进程比单进程慢约 5 倍**
（28 条线程变成了几个真进程 + 各自的线程组，还只有一个核在跑）。所以"跑了 624 秒"不是突破，
是同一个失败点被拖慢了；但它把 FATAL 的原文逼出来了，这比单纯跑得久值钱得多。

### 30.3 根因：子进程拿不到 Mojo 通道 fd，因为 SCM_RIGHTS 没实现

`mojo::core::Init() as an embedder` 在 Linux 上要做的事是：从父进程手里接过一个已经存在的
Unix socket fd，然后用它建 `Channel`。Chrome 的 zygote 就是靠 **`sendmsg` 的 `SCM_RIGHTS`**
把 fd 传给子进程的。

我们内核里明明白白写着：

```
kernel/syscall64.c:2504  SCM_RIGHTS（fd 传递）暂不处理 —— 启动阶段的 getSandboxStatus 用不到。
kernel/syscall64.c:2632  mh.msg_controllen = 0u;   /* 没有 SCM_RIGHTS：告诉对端"无 fd" */
```

启动阶段确实用不到，**但多进程的 renderer 一定用得到**。子进程收不到 fd → 它手里没有
Mojo channel → 任何 Mojo 调用都撞上 `thunks.cc:40` 的 FATAL。

旁证：收尾计数 `[ipc] sp w/r=2/0 bytes=16/0` —— socketpair 上写了 2 次、**读了 0 次**，
16 字节一直躺在那儿没人取。父进程把东西推出去了，子进程根本不知道该怎么接。

### 30.4 下一步（很明确，就一件事）

在 `sendmsg`/`recvmsg` 上实现 `SCM_RIGHTS`：

1. `sendmsg`：解析 `msg_control` 里的 `cmsghdr`（`SOL_SOCKET(1)` / `SCM_RIGHTS(1)`），
   把里面每个 fd 号取出，转成"发送方那一侧的 file 节点指针"，跟着数据一起投到 socketpair；
2. `recvmsg`：按 Linux 语义**按需分配接收方的 fd 号**（写入 `msg_control`，同时更新
   `msg_controllen`），并把节点挂进接收方 fd 表；
3. 结构按 x86_64 布局：`cmsghdr {size_t cmsg_len; int cmsg_level; int cmsg_type;}` =
   8+4+4 共 16 字节，fd 数组紧跟其后，每个 4 字节。

这一条补上，`Mojo has not been initialized` 才有解，多进程才有资格谈 `--dump-dom`。
在此之前多进程跑多久都没意义 —— 它一定死在同一个 FATAL 上。

## 批次 31：两个内核 bug 打穿沙箱线程启动，然后卡在 XDG portal

### 31.1 SCM_RIGHTS 补上了，Mojo FATAL 消失

`lx_sp_t` 加了每消息 fd 队列（`nfd[2][16]` + `fdq[2][16][4]`，跟 `mlen` 同一套下标），
`lx_sp_read`/`lx_sp_write` 拆出 `_ex` 版本，`sendmsg` 按 x86_64 布局解析
`cmsghdr`（8 字节 len + 4 字节 level + 4 字节 type = 16，fd 数组每项 4 字节，段间 8 对齐），
`recvmsg` 在接收方表里重新分配 fd 号并回填 `cmsg`（放不下置 `MSG_CTRUNC`）。
`ZH_FD_SP` 接收时要 `lx_sp_retain_fd` 把端点引用数 +1，否则接收方一关就把整对 socketpair 拆了。

效果：`FATAL:mojo/public/c/system/thunks.cc:40 Mojo has not been initialized`
**再没出现过**。多进程路子上的第一个致命点被拔掉。

### 31.2 AF_UNIX 命名套接字：必须让 socket() 成功，把失败推到 connect()

`linux_socket` 原来 `domain != 2` 一律 `EAFNOSUPPORT(-97)`。真 Linux 上没有
dbus-daemon 时 `socket(AF_UNIX)` 是成功的、`connect()` 才回 `ECONNREFUSED`，
Chrome 在容器里天天这么跑没事。我们让 `socket()` 直接失败，等于把 Chrome 推进
一条它从没在真机上走过的分支。

新增 `ZH_FD_UNIX`：`socket(AF_UNIX, STREAM|DGRAM)` 分配 fd；`bind` 认下来；
`connect` 一律回 `ECONNREFUSED(-111)`（**故意不假装连上**——假装连上会让
ProcessSingleton 以为有第二个实例在跑，直接卡死）；`getsockname` 回 family=1
的 110 字节 `sockaddr_un`；`fstat` 把 `ZH_FD_UNIX`/`ZH_FD_SP` 一起按 socket 报
（以前 `ZH_FD_SP` 的 node 是槽号小整数，会被当 `ramfs_node_t*` 解引用）。
`[ipc]` 行加了 `scm=` / `ux=` 两列计数。

### 31.3 真凶：FUTEX_WAIT 的"比对-入队"不是原子的（丢唤醒）

加上 AF_UNIX 之后整机反而更早就死了：615 秒里**只创建了 1 个线程**，
chrome 一行日志都没打，`[ipc] pipe w/r=0/0`、`epoll_in=0`。

全任务定格里 pid=1 停在 `futex_wait 0x102400022f48`，pid=2 还在 poll。抓 `rbp` 链：

```
0x4558ae6b  content/browser/sandbox_host_linux.cc   SandboxHostLinux 的 Start()
0x43afc9b9  sandbox_ipc_thread                      '!initialized_'
0x43afcce6  base/threading/simple_thread.cc         Start()
0x420cce26  base/synchronization/waitable_event_posix.cc
0x420cd84b  ScopedBlockingCallWithBaseSyncPrimitives
```

也就是说主线程在 `SimpleThread::Start()` 里等 `start_event_`，而 `sandbox_ipc_thread`
**已经跑进 Run() 并在 poll 了**——它早就 signal 过一次，主线程却永远没醒。

根因在我们的 futex：先比对用户字，再 `cur->state = TASK_FUTEX`。
Linux 把"比对用户字"和"挂进桶队列"放在同一把桶锁里，我们没有这层保护。
唤醒方如果正好落在两步之间完成 `store(新值) + wake`，唤醒循环扫不到任何人
（我们还没挂上），之后用户字虽然变了，但再也没有人会来叫 —— 永久睡死。

修法：**入队之后再比一次**。唤醒方的顺序一定是"先写用户字，再 wake"，于是
写值在入队前 → 复查看得见，回 EAGAIN 让用户态重判；写值在入队后 → 随后的
wake 一定扫得到我们。另外如果复查时发现 `futex_waiting` 已经被别人清零
（说明 waker 已经把 rax 设成 0），直接返回 0 不再睡。

效果立刻可见：`clone:` 从 1 条变成 7 条、`[ipc] pipe w/r=1/0 bytes=1/0`
（沙箱生命线管道的那个字节终于写进去了）、chrome 越过
`SandboxHostLinux::Init()` 一路走到 `ContentMainRunnerImpl::RunBrowser`。

### 31.4 新的停点：headless_shell 起来查 XDG portal

`vector=14`（页错误），`cr2 == rip == 0x413bfdb4`，`err=0x7`（P|W|U）。
`rbp` 链：

```
0x45e1ab07  headless/app/headless_shell.cc            OnBrowserStart
0x4458b247  content/app/content_main_runner_impl.cc   RunBrowser
0x44e4fc4b  'D-Bus thread'
0x455890f9  'org.freedesktop.portal.PowerProfileMonitor'
```

`OnBrowserStart` 里去问 XDG portal 拿电源配置文件（省电/平衡/性能），
`ux=0` 说明 `connect()` 根本没被调到——崩在更早的 bus 建立阶段。
`0x13bfdb4` 落在 ELF 第一段 `R`（只读 rodata，0x0–0x202ae60）里；
`fp3=0x49fb6c4` 旁边挂着 `std::get: wrong alternative for variant`、
`variant is valueless`、`bad_variant_access` 这几条串。

下一步：把 `0x13bfdb4` 附近和 `browser_task_executor` 那一层反汇编出来，
确认是"野指针写进 rodata"（栈/堆被踩坏的老问题换了个落点），还是
`std::variant` 取错分支在 no-exceptions 模式下把返回地址带飞了。
### 31.5 复跑（b31q）：越过 rodata 那次，这次崩在 zygote 回 ping

重新编译后 `elf cm` 复跑：线程数从 fx1 的 7 条涨到 **22 条**，
dbus system bus 按预期回 `Connection refused`，Chrome 走到
`StoragePartition.Initialize` / `reconnectable_url_loader_factory.cc Initialize`。

这次是 `vector=6`（SIGABRT/CHECK），不再是 rodata 页错误：

```
0x43995bc  InlinedVector::emplace_back failed length check
0x538cf76  reconnectable_url_loader_factory.cc  Initialize
0x538e3ec  StoragePartition.InitializeDuration 链
```

串口里另一条独立问题：

```
[zygote_communication_linux.cc:174] NOTREACHED hit.
Did not receive ping from zygote child
```

两条待办：
1. zygote 子进程 fork 出来后没在 zygote socketpair 上回 ping —— 查
   fork/clone 是否把 socketpair fd 表完整复制进子进程、子进程的消息循环
   是否真的跑起来（SCM_RIGHTS 之外，普通消息收发也要在子进程里通）。
2. `InlinedVector::emplace_back failed length check`：容量/长度被读成
   异常值，先看是哪一路内核返回的列表计数（NETLINK/udev 之类）被当成
   容器长度喂进去，还是子进程内存没复制干净导致的垃圾长度。

## 批次 32：rt_sigaction 的 EINVAL 边界修好，zygote 子进程终于 execve 了

### 32.1 症状：zygote 子进程在 rt_sigaction 里死循环

上一批停止在 `zygote_communication_linux.cc:174 NOTREACHED hit. Did not receive
ping from zygote child`。给每个任务加 `nrs=`（累计系统调用数）和 `sw=`（被调度次数）
之后一眼就看出来了：

```
[wd] pid=3 st=1 last_nr=13 nrs=7829548  sw=460
[wd] pid=4 st=1 last_nr=13 nrs=18223458 sw=474
[wd] pid=4 st=1 last_nr=13 nrs=66495696 sw=850
```

主进程只有 271 次系统调用，这两个 fork 出来的 zygote 子进程刷了 **6600 万次**，
`last_nr` 恒为 13（rt_sigaction），`sw` 还在涨 —— 不是卡死，是死循环。

再打 `[sa]` 实参，循环体露出来了：

```
[sa] pid=3 n=7   sig=1  act=0        old=1610608208
[sa] pid=3 n=8   sig=1  act=1610608208 old=0
[sa] pid=3 n=123 sig=60 act=0        old=1610608208
...
[sa] pid=3 n=133 sig=65 act=0        old=1610608208
```

每个信号做一对"读旧处置 / 写回默认处置"，信号号 1、2、3… 一路涨过 64、过 73，
没有尽头。这是 Chromium `LaunchProcess` 子进程里复位信号处置的那段遍历，
**它的终止条件就是拿到 EINVAL**。

### 32.2 根因：我们把"非法信号号"也说成了成功

`linux_rt_sigaction` 里有一段历史补丁：

```c
if (s >= ZH_SIG_MAX) {      /* ZH_SIG_MAX = 32 */
    return 0u;              /* 本意：33/34 是实时信号，别回 EINVAL */
}
```

本意是让 Chrome 别以为 RT 信号不可用，但写成了"32 以上一律成功"。
真 Linux 的 `_NSIG` 是 65，合法信号号 1..64，`rt_sigaction(65)` 必须回 EINVAL。
我们等于告诉 Chromium"信号号没有上限"，那段遍历于是永远走不完，
子进程一辈子到不了 execve，宿主那边就只能报没收到 ping。

修法只改一个边界：

```c
if (s >= ZH_SIG_MAX) {
    return (s <= 64u) ? 0u : (uint64_t)-22;   /* 33..64 收下，65 以上 EINVAL */
}
```

效果立竿见影，同一次运行里紧接着就是：

```
[sa] pid=4 n=133 sig=65 ...
[lx fail] pid=4 nr=13 ret=4294967274 a=65        <- -22 EINVAL，循环收尾
[kernel] execve path=/chrome/chrome-headless-shell size=216759632 argc=6
[kernel] execve: pid 4 entry=0x000000004e0232c0
```

**zygote 子进程第一次真正 execve 成功。**

### 32.3 新停点：zygote 刚进 ld.so 就 #GP，把字符串当指针

下一轮 `vector=13`（#GP），死的是 pid=4（刚 exec 的 zygote）：

```
rip=0x4e014d24  (ld.so，基址 0x4E000000)
[r] rax=0x10 rbx=0x60e729e0 rcx=0x600064c0 rdx=0x60c46ff0
    rsi=0x6e696c657362696c  rdi=0x5ffef1e0 r15=0x150
fp0=0x4e0151fe fp1=0x4e00455b fp2=0x4e0261cf fp3=0x4e022d46
fp4=0x4e024461 fp5=0x4e0232c8   <- 0x4e0232c0 就是 ld.so 入口 +8
```

`rsi` 拆成小端正好是 `"libselin"` —— ld.so 在处理 `libselinux.so` 的名字匹配时，
把**字符串内容本身**当成了指针去解引用。

这形态指向 `_dl_name_match_p` / `l_libname` 那条链：`libname_list` 节点的
`name` 字段本应指向字符串，实际却等于字符串的头 8 个字节。要么是 ld.so 自己的
堆（brk/mmapped）和字符串缓冲重叠，要么是 exec 之后新地址空间里某一页没被
真正重建。注意 pid=1（开机那次 exec）走到同一段是好的，pid=4 是
"fork 出 COW 空间 → execve 换新空间"这条路径，差别只在后者。

### 32.4 顺带加的两处取证

- `task_fault` 现在打印 15 个通用寄存器，以及疑似容器对象的
  `+0x88/+0x90/+0xa0/+0xa8` 四个字段。`ud2` 型 CHECK 崩溃（如
  `InlinedVector::emplace_back failed length check`）从此能直接读出越界下标。
- `[stk]` 从 6 个 qword 放宽到 20 个：`bad_array_new_length` 这类
  "libc++abi 把异常文本写在自己栈帧里"的崩溃，真正的调用者往往在
  100~200 字节之外，6 个根本捞不到。
- 看门狗行加 `nrs=` / `sw=`，这是本轮判定"死循环 vs 卡住"的关键。

## 批次 33：mmap 的 bump 指针必须只增不减（brk 回缩会让同一段地址发两次）

### 33.1 现象：字符串被当成 link_map 指针

修好 rt_sigaction 之后，zygote 子进程能 execve 了，但紧接着在 ld.so 里 #GP：

```
vector=13  rip=0x4e014d24  (ld.so + 0x14d24)
rsi=0x6e696c657362696c
```

反汇编 `build/ldso.elf` 0x14d24：

```
14cf5: orb   $0x2,0x355(%rsi)     ; map->l_reserved
14cee: mov   0x400(%rsi),%rdx     ; rdx = map->l_initfini（以 NULL 结尾的 link_map* 数组）
14d01: mov   (%rdx),%rsi          ; rdx[0]
14d17: mov   (%rdx,%rax,1),%rsi   ; rdx[i]
14d24: testb $0x43,0x355(%rsi)    ; <-- 崩在这，rsi 是 "libselin"
```

`l_initfini` 前几项是正常的 link_map 指针，中间某一项变成了 DT_NEEDED 的**字符串内容**。
也就是说，一块仍然被当作"指针数组"使用的内存，被后一次字符串分配覆盖了。

另外 `_dl_check_map_versions: Assertion 'needed != NULL' failed` 也跟着出现 ——
同一个根因：依赖表里的指针被字符串踩掉。

### 33.2 根因：brk 回缩之后，mmap 从退回去的位置重新发地址

`vmm_heap_alloc`（mmap 的 bump 分配）和 `vmm_heap_brk`（brk）原来共用同一个
`s->heap_top`：

```c
/* 旧代码 */
va = VMM_USER_HEAP_BASE + s->heap_top;   /* mmap 取地址 */
s->heap_top += need;                     /* 推进 */
...
s->heap_top = new_va - VMM_USER_HEAP_BASE;   /* brk：直接覆盖，可正可负 */
```

glibc 的 malloc 会 `sbrk(-x)` 把堆顶还回去（systrim）。`heap_top` 一退，
下一次 `mmap` 就从**退回去的位置**开始 bump —— 而那段地址 glibc 仍然当作
自己的堆在用（页还映射着、数据还在）。于是同一段虚拟地址被发给两个主人：
一个是指针数组，一个是字符串，谁后写谁赢。

### 33.3 修法：分配水位与逻辑 break 分开

`vmm_space_t` 新增 `heap_used`，语义是"已经发出去的水位，只增不减"：

- `vmm_heap_alloc` 从 `heap_used` 起分配并推进它（不再看 `heap_top`）。
- `vmm_heap_brk` 只改 `heap_top`（`brk(0)` 仍返回真实的逻辑 break），
  并把 `heap_used` 抬到不低于 `heap_top`。
- `vmm_space_create` / `vmm_space_clone` / `vmm_space_destroy` 同步初始化、
  继承、清零。fork 出来的子进程必须继承水位，否则它从 0 重新 bump，
  会把父进程已在用的堆区再发一遍。

### 33.4 效果

- `execve path=/chrome/chrome-headless-shell` 从 **1 次变成 2 次**
  （argc=7 和 argc=6，两个 zygote 子进程都起来了）。
- 但是主进程仍然在别处崩同一类错误：

```
vector=13  rip=0x449fb977
rax=0x747573736e62696c        -> "libnssut"（libnssutil3.so）
fp1=0x449fad37  browser_task_executor.cc
fp2=0x45e1ab07  headless/app/headless_shell.cc OnBrowserStart
```

同一个形态：字符串覆盖了指针数组。说明还存在**第二个会重复发址的地方**，
下一步要在 `vmm_heap_alloc` / `vmm_high_alloc` / `vmm_space_want` 三处加
"最近发出去的 (va,len) 环形记录 + 重叠即报"，直接把重复的那一对地址抓出来，
不再靠崩溃现场反推。

## 批次 34：重复发址检测器（结论：bump 分配器是干净的）

### 34.1 为什么要做检测器

前两批都在靠崩溃现场反推"谁把字符串写进了指针数组"，一次只能推一个落点。
这里换成正面取证：在 `vmm_heap_alloc` / `vmm_high_alloc` 出口处记住
(空间指针, va, len, 来源)，新发一段就和最近 192 条比对，**重叠当场打印**。

按空间指针区分，否则 fork 出来的子进程和父进程天然用同一批虚拟地址，
会全是误报。

```
[dup] new kind=0 va=0x... end=0x... old kind=1 va=0x... end=0x...
```

### 34.2 结果：两轮完整运行，0 条

`elf cm` 跑满 210s / 230s 各一次，`[dup]` 计数都是 **0**。

结论：**mmap 的 bump（低堆）和 16TB 高区 bump 都没有重复发址**。
b33 修的 `heap_used` 水位是必要的正确性修复（brk 回缩确实会把地址重发），
但它不是当前这个"字符串覆盖指针"的元凶。

### 34.3 崩溃现场换了形态，但指向同一件事

run b34b（两个 zygote 子进程仍然正常 execve，argc=7 / argc=6）：

```
vector=13  rip=0x0000000060b6c96e      <-- 在堆里执行
rsp=0x000000005ffff050
[rsp] = 0x617272615f646162             <-- ASCII "bad_arra"
[rbp+8] = 0x0000000045e0980d           <-- 真正的返回地址（chrome 代码段）
[fp0..fp5] = 0x45e0980d 0x45e1d2e2 0x42a0387f 0x42a0888d 0x42a081be 0x4424b9c0
[rips 历史] 0x4c7d1940 0x60c436c4 0x60bea16c 0x60bea0f6 ... 一串 0x60xxxxxx
```

两件事：

1. **`"bad_arra"` 就是 `"bad_array_new_length"` 的前 8 个字节**，和前面
   `"libselin"`（libselinux.so）、`"libnssut"`（libnssutil3.so）是同一个形态：
   一段字符串数据盖在了本该放指针/返回地址的槽位上。所以这既不是
   "某一次偶发的坏指针"，也不是"地址发重了"，而是**有代码在把字符串写到
   不属于它的内存**。三个落点分别在 ld.so 的依赖表、主进程的库加载路径、
   以及一处 `new T[n]`（n 为负 → 抛 bad_array_new_length）。
2. **`rip` 和 rips 历史全在 0x60xxxxxx（堆区）**，说明 CPU 已经在执行堆里的
   数据。原因是用户页的 PTE 没设 NX —— 长模式下只要 NX 位不置，所有页都可执行，
   所以一次坏跳转不会当场 #PF，而是跑进数据里跑一段再撞 #GP。这让崩溃点永远
   比真凶晚好几步。

### 34.4 下一步

- 给用户页 PTE 加 NX（代码段单独放开），把"跳进堆"变成精确的 #PF，
  坏指针当场就暴露在跳转指令上。
- 同时查这几处字符串写入的源头：`new T[n]` 拿到负长度说明前面的 sizeof
  或数组长度字段也是坏的，和"字符串盖指针"很可能同源。

### 34.5 附带发现（未验证结论）

b34a 那次崩在 ld.so `cr2=0x8 / err=0x5`，**err 的 P 位 = 1**，说明地址 0 那一页
在这个地址空间里是 present 且 user 可读。这意味着用户态解引用 NULL 不会立刻
#PF，而是读到一堆零再去 +8 才崩。低端恒等映射带 U 位这件事本身要查。

## 批次 35：物理帧别名排除；用户页 NX；#GP 的真身是非规范地址

### 35.1 帧别名检测器：也是 0

b34 把"虚拟地址发重"排除了。那"两个对象互相覆盖"剩下唯一的可能就是
**同一个物理帧被两个虚拟页同时指着**。所以在按需缺页的 PTE 装填处加了记录
（空间 + 帧 + va，最近 4096 条）：

```
[alias] pa=0x... va1=0x... va2=0x...
```

`elf cm` 跑满 230s：**0 命中**。

所以低堆（0x60000000 起的按需页）里没有帧别名。这条也排除。

### 35.2 用户页 NX：打开了，而且立刻给出结论

`kernel/paging.h` 加 `PAGE_NX (1ull << 63)`，`syscall64_init` 里把
`EFER.NXE`（bit 11）打开，按需缺页的匿名页统一标 NX。

如果 b34 的判断对（坏跳转转进了堆），这一改应该让崩溃从 `vector=13` 变成
`vector=14`，并且 CR2 = 那个坏地址。实测：

```
vector=13  rip=0x0000000060b6c96e      <-- 一点没变，和 b34b 完全同一个地址
```

**这一页没有 NX，说明它根本不是匿名按需页。** 也就是 b34 里"CPU 在堆里执行"
这个结论是错的 —— `0x60b6c96e` 落在**文件映射**里，是 `libnssutil3.so`
（或同类 .so）被 ld.so 用 MAP_FIXED 摆到了 0x60xxxxxx，被 `vmm_heap_alloc`
的文件 VMA 重叠检查跳过去了。那一段是**合法的库代码**，不是数据。

### 35.3 #GP 的真身：非规范地址

既然 rip 是合法代码，`vector=13` 从哪来？x86-64 的规矩：

> 解引用一个**非规范（non-canonical）地址**，报的是 **#GP（13），而且不写 CR2**。

对照之前几次现场：

| 批次 | 现场值 | 性质 |
|---|---|---|
| b33 | `rax=0x747573736e62696c` = `"libnssut"` | ASCII，非规范 → #GP |
| b33 | `rsi=0x6e696c657362696c` = `"libselin"` | ASCII，非规范 → #GP |
| b35 | `rip=0x60b6c96e` 在 .so 代码里，`rax=0` | 代码里拿到坏指针再解引用 → #GP |

三次都是**同一个机制**：某个结构体的指针字段里装的是字符串内容或 0，
代码拿它去解引用，因为值不是规范地址，直接 #GP，连 CR2 都没有。
这也解释了为什么前几批一直以为"崩在堆里执行"—— 没有 CR2 就只剩 rip，
而 rip 恰好落在被 MAP_FIXED 摆到 0x60xxxxxx 的库代码上。

### 35.4 结论与下一步

- 排除：虚拟地址发重（b34）、低堆物理帧别名（b35）。
- 已定位：**坏值是一个结构体的指针字段，内容是一段 ASCII 字符串**（`"libnssut"` /
  `"libselin"`）。能往结构体指针字段里写字符串的，最可能是
  **`{char *data; size_t size;}` 这种 pair 被整体按错误偏移读写** ——
  即某个结构体的字段布局在两边不一致（我们沙箱里合成的 `/proc`、`/sys`、
  或者 ABI 上 `struct stat`/`struct dirent` 的宽度不同）。
- 下一步：把 `0x60b6c96e` 反查到具体 .so 和函数，看它读的是哪个结构体、
  偏移多少，再对比内核往那个结构体里写的是什么。这比继续在内存管理上找更快。

### 35.5 顺带修掉的两处打印问题

- `elf ch` 的 `interp: base=` / `entry=` / `phdr=` 用十进制打印却带 `0x` 前缀，
  看着像天文数字（`phdr=0x1073741888` 实际是 `0x40000040`）。只是观感问题。

## 批次 36：给崩溃加 PTE 快照；主进程崩点在库代码里，zygote 子进程死于 sandbox CHECK

### 36.1 为什么要看 PTE

b35 把用户页打开了 NX，本以为能让坏跳转当场 #PF，结果 `vector=13` 一点没变。
但 `vector=13` 是"解引用非规范地址"，**INT 不写 CR2**，光有 rip 没有任何别的线索。
所以直接读崩点那一页的 PTE：

```
[task] killed: pid=1 ... rip=0x... ripte=0x... p=1 nx=0 cw=0
```

新增 `vmm_pte_query(va)`（只读、不建表）+ `task_fault` 里打三态：
`p`（存在）、`nx`（第 63 位）、`cw`（COW 位）。

### 36.2 顺带发现一个坑：`[fm]` 只打前 40 条

chrome 要加载 44 个 .so，每个 4 段就是 176 条映射，而 `[fm]` 只打印前 40 条
（当时为了不刷屏）。所以拿 `[fm]` 去反查某个地址属于哪个库，**经常查不到**，
很容易误判成"这个地址不在文件映射里"。b35 我就这么误判过一次。

### 36.3 本轮实测（两个进程各死一次）

| pid | vector | rip | ripte | p | nx | cw | 性质 |
|---|---|---|---|---|---|---|---|
| 1（主进程） | 13 | 0x60b6c96e | 0x038ca225 | 1 | 0 | 0 | 库代码里解引用非规范地址 |
| 4（zygote 子进程） | 3 | 0x486aeddf | 0x0b0be025 | 1 | 0 | 0 | Chromium `IMMEDIATE_CRASH` |

pid=4 的栈上直接躺着那条 FATAL 消息（小端逐 8 字节读出来）：

```
[0100/0000.950:FATAL:sandbox/linux/services/thread_helpers.cc(...)] Check failed: ...
```

也就是说 **zygote 子进程已经跑到 Chromium 的 sandbox 层**，被
`thread_helpers.cc` 里的 `CHECK` 主动崩掉的。这是性质完全不同的失败：
不是内核把内存搞坏了，而是 Chromium 自己判定"这个环境不满足单线程/沙箱前提"，
于是 `IMMEDIATE_CRASH()`。这类是可对齐的（补系统调用 / 给 fake 结果），
跟前面那种"指针里装着字符串"的内存损坏不是一回事。

### 36.4 结论

- `0x60b6c96e` 的 `p=1 nx=0 cw=0`：**是映射好的可执行页**，不是堆、不是 COW。
  配上 b35 的 `[fm]` 反查为空，可以确认它是**第 40 条以后的某个 .so**
  （日志截断导致的假象），是合法库代码。主进程的问题仍然是
  "结构体指针字段里装着 ASCII 字符串"。
- zygote 子进程的问题已经从"内存损坏"变成"sandbox CHECK 主动崩"，
  可以单独对齐。

### 36.5 下一步

1. `[fm]` 限制从 40 提到 200，并且在 `[task] killed` 那一行直接反查
   rip 属于哪个 .so（把 va 区间匹配搬进内核），省掉事后凑日志这一步。
2. 主进程：定位 `libnssutil3.so` 里那个读字符串当指针的结构体，
   对照内核合成的 `/proc`、`/sys` 内容，查字段宽度不一致。
3. zygote：把 `thread_helpers.cc` 那个 CHECK 要的前提（`/proc/self/task` 目录
   能否解析出线程数）补齐。

## 批次 37：崩溃行直接给出「模块 + 文件偏移」，主进程崩点定位到 glibc abort 的末路

### 37.1 之前为什么查不到

`[fm]` 只打印前 40 条（当年为了不刷屏），可 chrome 要加载 44 个 .so、每张 4 段，
一共 176 条映射。拿地址去 grep `[fm]` 经常是空的，于是把"库代码"误判成
"堆里执行"，b34/b35 两批都栽在这上面。

这轮把映射表搬进内核：`lx_mod_record()` 记下每个映射的 (名字, va, len, 文件偏移)，
上限 200 条；`lx_mod_lookup(va)` 给任意运行时地址反查模块名和文件内偏移。
`task_fault` 的崩溃行末尾直接多一段：

```
mod=libc.so.6+0x0x000000000002896e
```

（`0x0x` 是 `show_hex64` 自带前缀又拼了一次，纯观感，回头修。）

### 37.2 主进程崩点：glibc `abort()` 里的 `hlt`

`rip=0x60b6c96e` → `libc.so.6` 文件偏移 `0x2896e`。从 `abort` 符号起点
（0x288c5）对齐反汇编：

```
28948: lea -0xb8(%rbp),%rsi
2894f: mov $0x8,%r10d
28955: movq $0x20,-0xb8(%rbp)
28960: xor %edx,%edx
28962: mov $0x1,%edi          ; SIG_BLOCK
28967: mov $0xe,%eax          ; rt_sigprocmask
2896c: syscall
2896e: hlt                    <<< 死在这
2896f: mov $0x7f,%edi
28974: call _exit(127)
```

`hlt` 在 CPL=3 是 **#GP**，所以 `vector=13` 名副其实，和"非规范地址"无关
（前两批把 13 一律当成非规范解引用，这里得纠正）。

这一段是 glibc `abort()` 的最后兜底路径：先 `raise(SIGABRT)`，如果进程还活着，
再 `_exit(127)`。**能执行到 `hlt`，说明 `raise(SIGABRT)` 之后进程没有被杀掉**
—— 我们的信号投递没有实现"默认动作 = 终止进程"。所以这不是崩因，是崩因的下游。

### 37.3 崩因链重新梳理

1. 某处 `new T[n]` 拿到负长度 →
2. libc++ `__throw_bad_array_new_length`（`-fno-exceptions` 模式）→ 打
   `"bad_array_new_length was thrown in -fno-exceptions mode"` →
3. `abort()` →
4. `raise(SIGABRT)` 没能终止进程（我们的信号默认动作是空的）→
5. 走到兜底 `hlt` → #GP → 内核收尸。

b34 看到栈上那串 `"bad_arra"` 是第 2 步写进去的，完全正常。真正的坏东西
是第 1 步的 n。

### 37.4 另外：`cw=1` 说明 COW 会把 NX 抹掉

这页 `cw=1`（COW 位）、`nx=0`。`vmm_map_4k_cow()` 以及 `vmm_space_clone()`
里那两处 `src_pt[i] = ... | PAGE_PRESENT | PAGE_USER | PAGE_COW` 都是
**从零重建 flags**，原 PTE 的 NX 位就丢了。要修就得把旧 PTE 的 NX 带过去。

### 37.5 下一步（优先级）

1. **实现信号默认动作 = 终止进程**（SIGABRT/SIGSEGV/SIGBUS 等）。
   这样 abort 会在第 4 步干净退出，`[task] killed` 里就能看到真正的调用栈，
   而不是绕到 `hlt`。
2. 顺着 `fp0/fp1`（0x45e0980d / 0x45e1d2e2 都是 chrome 代码）往上层找到
   那个 `new T[n]`，看 n 从哪个字段来 —— 现在有模块反查，能精确定位到函数。
3. 修 COW 丢 NX。

## 批次 38：信号的默认动作必须真的终止进程

### 38.1 根因

`signal.c` 的投递循环里原来只有三个号会终止进程：

```c
if (sig != ZH_SIGKILL && sig != ZH_SIGINT && sig != ZH_SIGTERM) {
    cur->sig_pending &= ~bit;   /* 其他号本版没有默认动作，丢掉 */
    continue;
}
```

也就是说 **SIGABRT 被直接丢掉了**。glibc 的 `abort()` 流程是：

```
raise(SIGABRT)  ->  期望进程在这里就死掉
（活着才继续）  ->  _exit(127)
（还活着才继续）->  hlt   <- CPL=3 下是 #GP
```

因为我们把 SIGABRT 丢了，`raise` 正常返回、进程还活着，于是一路走到最后的 `hlt`，
`[task] killed` 里就只剩 `vector=13 rip=libc.so.6+0x2896e`，真正的原因
（`bad_array_new_length`）被彻底埋掉。b34–b37 都在追这个假现场。

### 38.2 修法

按 Linux 的默认动作表补一个判定函数 `sig_default_terminates()`：

- 终止：SIGHUP/INT/QUIT/ILL/TRAP/ABRT/BUS/FPE/KILL/USR1/SEGV/USR2/PIPE/ALRM/TERM/
  XCPU/XFSZ/VTALRM/PROF/IO/PWR/SYS
- 其余（SIGCHLD/SIGURG/SIGWINCH 这些默认忽略的，以及本版不做的 TSTP/TTIN/TTOU）落回原路

### 38.3 本轮实测：没能验证到

b38a 跑满 230s，`terminated by` 一条都没有 —— 这次主进程根本没走到 abort，
而是回到了更早的崩点：

```
pid=1 vector=13 rip=0x449fb977 ripte=0x579b225 p=1 nx=0 cw=1 mod=?
```

`mod=?` 是预期的：chrome 自己是通过 `execve` 由 ELF 装载器铺段的，
不走 `mmap` 的文件分支，所以不在模块表里。

也就是说这次仍然是**运行间波动**（b33 就在这个地址崩过）。信号这条修好了，
但"让 abort 干净退出、拿到真实调用栈"这个效果，本轮没测到，需要下一批再跑一次确认。

### 38.4 附带确认

`cw=1` 又出现一次：COW 页。`vmm_map_4k_cow()` 和 `vmm_space_clone()` 里重建 flags
时丢 NX 的事还没修，这会让"坏跳转当场 #PF"这个诊断手段一直失效。

## 批次 39：COW 保留 NX——崩溃形态由 #GP 变成 #PF，第一次拿到 CR2

### 39.1 修的是什么

`vmm_map_4k_cow()` 和 `vmm_space_clone()` 里四处重建 PTE 时都是**从零拼 flags**：

```c
pt[index] = (pa & PHYS_MASK) | PAGE_PRESENT | PAGE_USER | PAGE_COW;
```

原 PTE 的 NX 位就这么丢了。后果是 fork 之后所有页都变成可执行：
一次坏跳转不会当场 #PF，而是跑进数据里跑一段再撞 #GP，而 **#GP 不写 CR2**，
只剩下一个 rip。b34/b35/b37 三批都在这种"没有 CR2"的现场上猜，猜了两轮还猜反。

修法：给 `vmm_map_4k_cow()` 加第 4 个参数 `keep`，把源 PTE 的 `PAGE_NX` 带过去；
`vmm_space_clone()` 里改写源 PT 的两处也同样 `| (pte & PAGE_NX)`。

### 39.2 效果：vector 从 13 变 14

b38a（修 NX 前）：

```
pid=1 vector=13 rip=0x449fb977 ripte=... p=1 nx=0 cw=1 mod=?
```

b39a（修 NX 后）：

```
pid=1 vector=14 rip=0x438d75ef ripte=0x0746a225 p=1 nx=0 cw=1 mod=?
cr2=0xfffffffffffffdff  err=0x0000000000000004
```

**`err=0x4`** = 页不存在 + 用户态 + 读。**`cr2` 终于有值了。**

### 39.3 这个 CR2 是第一个真正可追的坏值

`0xfffffffffffffdff` = `-0x201`，是一个**符号扩展过的负偏移被当成指针用**。
它不是非规范地址（非规范会走 #GP），而是一个合法但属于内核高半区的地址，
所以用户态一读就 #PF。

这和之前那些 `"libnssut"` / `"libselin"`（ASCII、非规范）不是同一批值，
说明现在抓到的可能是**更早、更原始**的那个错误：某个长度/偏移算成了负数，
再拿去当指针或数组下标。

### 39.4 下一步

在 `vmm_page_fault()` 里对 `cr2 >= VMM_HIGH_BASE` 的用户态缺页打一行
`[ubad] cr2=... rip=... mod=...`，把"谁拿这个负值去解引用"直接钉到函数上。
现在 `mod` 反查已经能用（对 chrome 自己要靠 ELF 装载表，还没接），
所以下一步顺便把 execve 装载的段也登记进模块表。

## 批次 40：模块反查覆盖 chrome 自身；主进程真正的死因是栈打到了 64MB 下限

### 40.1 chrome 的段现在也能反查

之前 `mod=?`：chrome 是通过 `execve` 由 `elf_load_node` 铺段的，不走 `mmap`
的文件分支，模块表里没有它。现在两条路都登记：

- `elf_load_at()`：按 PT_LOAD 逐个 `lx_mod_add(g_elf_cur_name, bias+p_vaddr, p_memsz, p_offset)`
- `elf_load_node()`：同样在 PT_LOAD 循环里 `lx_mod_add(node->name, va, len, file_off)`

`lx_mod_add()` 是 `lx_mod_record()` 的公开包装，`syscall64.h` 里声明。

效果：

```
pid=1 vector=14 rip=0x4203addf ripte=0x054b8225 p=1 nx=0 cw=1
      mod=chrome-headless-shell+0x0x0000000002039ddf
cr2=0x000000005bfffeb8
```

### 40.2 这个 CR2 把死因说清楚了

- `err=0x6` = **写** + 用户态 + 页不存在
- `cr2=0x5bfffeb8`
- `0x5bfffeb8 + 0x148 = 0x5C000000`
- `0x5C000000 = 0x60000000 - 64MB` ← **正是用户栈的下限**

用户栈从 `0x60000000` 往下长，上限 64MB。崩点那条指令附近是

```
2039dd0: push %rax
2039dd1: push %r10
2039dd3: call 203c390   ; allocator_shim::DelegatedAllocFn
2039dd8: add  $0x10,%rsp
2039ddc: test %rax,%rax
2039ddf: je   203a4c6
```

`push` 写到了下限之外 → #PF（写、用户、不存在的页）。

**所以主进程不是被内存损坏打死的，是栈用光了。** 前几批看到的
`"libnssut"`/`"libselin"`/`bad_array_new_length` 是栈快耗尽时函数帧被压到
不属于它的页上造成的连带症状 —— 栈一越界，相邻内存里的对象就互相踩。

### 40.3 下一步（已明确）

1. 把用户栈上限从 64MB 抬到 512MB，同时把 `VMM_USER_HEAP_BASE` 往上挪
   （0x60000000 → 0xA0000000），让栈和堆之间留出真正的余量；
   否则栈涨到 512MB 会直接撞进堆区。
2. 或者按 Chrome 的做法：线程栈显式 `mmap` 固定大小，主线程栈给足。
3. 抬完再跑，看是不是能越过 `OnBrowserStart` 继续往下。

## 批次 41：栈上限 64MB → 192MB

### 41.1 改了什么

`task_stack_grow()` 里栈窗口的上限：

```c
limit = g_stack_top_va - (192ull << 20);   /* 原来是 64 */
```

栈顶是 `0x60000000`，减 192MB 得 `0x54000000`。没有一口气放到 512MB，
因为 512MB 的下限正好是 `0x40000000`（VMM_USER_BASE），会直接长进 chrome
自己的镜像（铺到 `0x4D112DC8`）。192MB 的下限离镜像顶还有 115MB 余量。

### 41.2 实测：两次运行结果不一致

| 运行 | execve 次数 | 结果 |
|---|---|---|
| b41a | 0 | 早停：pid=1 卡在 futex（nrs=610 sw=7），pid=2 在 poll，没走到 fork/exec |
| b41b | 2（argc=7 / argc=6） | 两个 zygote 都起来了，收尸 2 次，仍无 DOM |

`--dump-dom` 依然没有输出（`<h1>zh_OS` 命中 0 次）。

b41a 那种早停（只有 610 次系统调用就停在 futex）不是栈上限造成的，
更像之前记录过的**运行间波动**；b41b 正常跑到了 zygote exec 阶段。
两次差异太大，还不能判定这次改动是净收益。

### 41.3 结论

- 栈上限抬到 192MB 本身是对的：b40 已经证明 64MB 会被打穿。
- 但抬完之后没有看到可测量的前进（DOM 仍未打印），且出现了一次早停，
  需要再跑几轮确认早停是波动还是这次引入的。
- 下一批先做 `--single-process` 之外的最小复现：把 `elf cm` 连跑 3 次，
  统计"早停 / 崩 / 跑完"的比例，有基线之后再谈优化。

## 批次 42：跑三次基线——结论是"追的不是一个 bug，是一个竞态"

### 42.1 基线数据

同一份 ISO、同一个命令 `elf cm`、各跑满 230 秒，连跑三次：

| 运行 | execve 次数 | killed | pid=1 停在哪 | 崩点（模块+偏移） |
|---|---|---|---|---|
| 1 | 2 | 1 | st=3 nrs=643 last_nr=14 (rt_sigprocmask) | `ld.so+0x14d24` ← 就是 b33 那个 `l_initfini` 循环 |
| 2 | 0 | 1 | — | `chrome-headless-shell+0x3c0b140` |
| 3 | 2 | 1 | st=1 nrs=1264 last_nr=228 (clock_gettime) | `chrome-headless-shell+0x20cb6c6` |

三次三个不同的崩点，而且 execve 次数 2 / 0 / 2 也不稳定。

### 42.2 这说明什么

**不是一个确定性的 bug，是一个竞态（或与时间相关的内存损坏）。**

这条结论能解释前面十几批里反复出现的一个怪现象：
每次修掉一个崩点，下次就跑到了另一个地方。b32 修 sigaction → 崩到 ld.so；
b33 修堆水位 → 崩到 libnssutil3；b39 修 NX → 崩点又换。每一批的"修复"可能都真的修了
一个 bug，但都不是那个让进程死掉的 bug —— 因为真正的那个是按概率触发的。

三次的 pid=1 系统调用数只有 643 / 1264，比 b33 时期"跑到 browser_task_executor"
少了一个数量级。也就是说**现在主进程死得更早了**，b41 的栈上限改动不是净收益，
至少无法证明是。

### 42.3 下一步该换方向

继续"看崩在哪、修哪里"是低效的，因为崩点是随机的。应该做的是：

1. **简化并发**：把 `-smp` 降到 1 跑一次。如果崩点稳定了或者消失了，说明是
   多核下的页表/帧分配竞态（`phys_alloc_frames` 的位图扫描没有锁、
   `vmm_space_want` 的 desire 位图没有原子操作，这两处都是明显的候选）。
2. **给关键路径加锁或关中断**：`phys_alloc_frame`、`vmm_page_fault` 里的
   "查位图 → 置位 → 清零帧" 三步目前不是原子的。两个 CPU 同时缺页，
   完全可能拿到同一帧。
3. **确定性复现**：把 `-smp 1` 作为基线环境，先让 chrome 在一个确定性的
   内核上跑通，再开多核。

### 42.4 这批没有代码改动

只写了基线数据和方向判断。ISO 与 b41 完全相同（22,278,144 字节），
所以 release 资产和 VBox 回归都不需要重跑。

### 42.5 追加：第四次运行验证了 b38 的信号修复

基线跑完之后又跑了一次（同 ISO、同命令、4 核），这次 **killed=0**。看门狗数据：

```
[wd] pid=1 st=3 last_nr=14  nrs=645  sw=403  dead=134
[wd] pid=3 st=3 last_nr=231 nrs=435  dead=127
[wd] pid=4 st=3 last_nr=231 nrs=460  dead=127
```

- `dead=134 = 128 + 6`，**6 是 SIGABRT** → pid=1 是被 SIGABRT 正常终止的，不是异常崩溃
- `last_nr=14` 是 `rt_sigprocmask` —— 正是 glibc `abort()` 在 `raise(SIGABRT)` 前那一句
- pid=3/4 的 `dead=127` 是 `_exit(127)`

**所以 b38 那个"信号默认动作 = 终止"是真的生效了**：abort 现在不会再走到 `hlt`
（ring3 下 #GP），而是干净地死在 SIGABRT 上。这解释了为什么这次 `[task] killed`
是 0 —— 它不是没崩，是**换成走信号这条路死掉了**。

代价是：`[task] killed` 那行详尽的取证（PTE/模块/CR2）不会再出现，因为走的是
`task_terminate_by_signal()` 而不是 `task_fault()`。

### 42.6 由此确定的两件事

1. **主进程死在 nrs=645 次系统调用处**，比 b33 时期"跑到 browser_task_executor"
   早了一个数量级。abort 的原因仍然没抓到，因为 Chrome 的 FATAL 消息是写到
   **fd 2** 的，而我们没有把 `write(2, ...)` 接到串口上 —— 所以日志一条都看不到。
   **下一步最该做的就是接通 fd 2**：一条 `write(fd==2) -> sh_print` 就能把
   Chrome 全部的 `[FATAL:...]` 打出来，这比任何内存取证都直接。
2. 崩点随机（ld.so / 三处 chrome 偏移）说明多核下还有竞态，
   `phys_alloc_frames` 的"查位图→置位→清零"不是原子的，
   `vmm_space_want` 的 desire 位图也没有原子操作，这两个都是明确候选。

## 批次 43：接通 fd 1/2 到串口；顺带确认了只有两种结局

### 43.1 改动

`linux_write()` 原来对任何 fd 都走 `file_append()` 往 ramfs 文件里写，
fd 1 / fd 2 也一样 —— 等于 Chrome 的 `--enable-logging=stderr` 输出全被扔掉。
这就是为什么十几批里一条 `[FATAL:...]` 都没看见，只能从栈上捡 `"bad_arra"` 这种碎片。

现在 fd 1 / fd 2 直接打到串口，按 64 字节分块 `sh_print`，累计限 256KB
（防止刷屏把 VGA 顶掉）。

### 43.2 本轮实测：又落进"早停"那一支

```
execve=0  killed=0
[wd] pid=1 st=6 last_nr=202 nrs=611 sw=6 futex=0x0000102400022f48
[wd] pid=2 st=2 last_nr=7   nrs=24  sw=6
```

串口里 `[0` 开头的行只有 3 条，全是 `elf ch` 自己的装载打印，**没有一条 Chrome 日志**
—— 因为这次它压根没走到写 stderr 的地方，在 611 次系统调用时就卡住了。

### 43.3 重要发现：目前只有两种结局，而且"早停"是主导

把 b41a、b42 的三次、b43a 放在一起看：

| 模式 | 特征 | 出现次数 |
|---|---|---|
| **A 早停（futex 死等）** | `pid=1 st=6 last_nr=202 nrs≈610~645 sw=6`，futex 在 `0x102400022f48`（高区），`pid=2` 在 poll。没有 killed，没有 execve | 3（b41a、b43a、b42-run?） |
| **B 崩溃** | 有 `[task] killed`，崩点随机（ld.so+0x14d24 / chrome+0x3c0b140 / chrome+0x20cb6c6） | 3 |

模式 A 的关键数字是 `sw=6`：**pid=1 只被调度了 6 次就不再被唤醒**。
它阻塞在一个高区地址的 futex 上，而本该唤醒它的线程从没发过 wake。
这不是内存损坏，是一个**确定的 futex 死锁**，而且它比崩溃更常出现。

### 43.4 下一步

模式 A 比模式 B 更值得先修，因为它稳定可复现（3 次里 2 次以上）：

1. 在 `linux_futex` 里给 `FUTEX_WAIT` 加记录：等待地址、等待者 pid，
   并且对每个地址记"有没有人来 WAKE 过"。卡住时打一行
   `[ftx] wait pid=1 uaddr=... -> no waker`。
2. 同时打印"谁持有那把 futex 背后的锁"：`FUTEX_WAIT` 卡住的线程通常不是持有者，
   真正的问题常常是**持有者线程自己先死了**（比如被 `task_fault` 收尸），
   锁就永远悬空。b31 里改过一次"按 cr3 整组收尸"，这里要复核：
   一个线程死了以后，它持有的 futex 有没有被释放/唤醒。

## 批次 44：futex 流水 + 抓到 Chrome 自己的死因原文

### 44.1 改动

`LX_SYS_FUTEX` 加了事件流水（前 48 次）：`[fx] W/K/Q/C pid= a=0x... v=`
—— W=WAIT、K=WAKE、Q=REQUEUE、C=CMP_REQUEUE。目的：早停模式里
"谁该唤醒 pid=1"完全不可见，只有这种逐条流水能回答。

### 44.2 实测：这一轮没进早停，走的是"确定崩溃"那一支

```
execve=2  killed=0
[fx] K pid=1 a=0x0000000060162f18 v=2147483647
[fx] K pid=1 a=0x0000000060162f18 v=2147483647
[fx] K pid=1 a=0x000000004d0e1438 v=2147483647
[fx] W pid=1 a=0x000000005ffff220 v=0
[fx] K pid=2 a=0x000000005ffff220 v=2147483647
[fx] K pid=1 a=0x000000005ffff1d8 v=1
[fx] K pid=1 a=0x000000004cf243b8 v=2147483647
```

全程只有 **1 次 WAIT**，而且后面的 `K pid=2 a=0x5ffff220` 把它正常唤醒了
（`v=INT_MAX` 就是 glibc 的 `wake all`）。所以这一轮 **不存在 futex 死锁**，
早停模式是偶发的，不是必然。

### 44.3 关键突破：fd 2 接通生效，抓到 Chrome 的死因原文

上一批接的 fd 2 只跑了一轮早停（没走到写日志的地方），这一批终于跑到：

```
n=0 rd=1 wr=1 e=1 r=0 bad_array_new_length was thrown in -fno-exceptions mode
[kernel] SIG? -> entering the user handler (saved frame in the TCB)
[kernel] pid 1 terminated by SIG? (6), exit code 134
```

这是**十几批以来第一次直接看到 Chrome 自己写出来的错误文本**。
它一次性确认了三件事：

1. **b37 从栈上捡碎片反推出的结论是对的** —— 真的是
   `new T[n]` 带负长度 → libc++ `__throw_bad_array_new_length`。
2. **不是内存损坏导致的乱跳**，是 Chrome 主动判断数组长度非法后自杀。
3. `dead=134`（128+6=SIGABRT）说明 b38 的"信号默认动作=终止"确实生效，
   不再是卡在 glibc `abort()` 的兜底 `hlt` 上。

崩溃点也变确定了：`pid=1 st=3 last_nr=14 nrs=645 urip=0x60b6c904 dead=134`，
和 b42 第四次运行的数字**完全一致**（nrs=645 / dead=134 / last_nr=14）。
所以 B 模式里至少这一支是**可复现**的，不是随机的。

`0x60b6c904` 比 libc `abort()` 的兜底 `hlt`（`0x60b6c96e`）早 0x6a 字节，
正好落在 abort 里 `raise` 之前 —— 和"消息写完立刻自杀"的时序对得上。

### 44.4 下一步（已经很清楚）

死因文本出现的这一刻，**用户栈还是完好的**（还没 unwind）。
所以在 `linux_write()` 的 fd==2 分支里加一条：buffer 里出现
`"bad_array_new_length"` 时，沿 `r->rsp` 扫 64 个 qword、把落在
chrome 映射区间（`0x40000000`–`0x4D200000`）里的值全部用 `lx_mod_lookup`
反查成 `模块+偏移` 打出来 —— 就能直接拿到**是谁调用了那个负长度的 `new[]`**，
不用再猜。

## 批次 45：两个栈回溯钩子 + 一个反直觉发现

### 45.1 改动

想拿到"谁调用了那个负长度的 `new[]`"，在 `linux_write()` 的 fd==2 分支里挂了个钩子：
buffer 里出现 `"bad_array_new_length"` 就把 `rsp` 起 96 个 qword 扫一遍，
落在已登记模块里的值用 `lx_mod_lookup` 反查成 `模块+偏移`。

### 45.2 反直觉发现：那条 abort 文本根本不走 linux_write

b45a 实测：

```
execve=2  killed=0
串口里有：bad_array_new_length was thrown in -fno-exceptions mode
串口里没有：任何 "[bt]" 行     ← 钩子一次都没触发
```

**文字确实打到了串口，但钩子没响。** 也就是说这条消息不是经 `linux_write(fd=2)`
出去的。之前 b43/b44 之所以能看到它，也不是因为 fd 1/2 那个分支 —— 那批改动
只是碰巧把别的输出打开了，这条 abort 文本走的是另一条路（`writev`？stdio 走
别的 fd？别的任务？），**目前未知**。

这个结论很重要：上一批"fd 2 接通生效，抓到 Chrome 死因原文"的归因**是错的**。
文本能看到是真的，但原因不是 fd 2。b44 文档里那一条需要在下一轮更正。

### 45.3 换挂点：信号送达处

`signal.c` 里 SIGABRT 送达用户 handler 的那一刻，栈一定还是完整的，
比挂在 write 上靠谱得多。新增 `lx_bt_dump()`：只在 `sig == 6` 且只做一次，
打 `[bt] rsp= rip=` 再逐 qword 反查。

### 45.4 b45b 实测：这轮没走到 SIGABRT，走的是另一支

```
[task] killed: pid=1 vector=13 rip=0x449fb977
  ripte=p=1 nx=0 cw=1  mod=chrome-headless-shell+0x49fa977
  rax=0x347270736e62696c   ← ASCII "libnspr4"
  [fp0]=0x449fb4bd [fp1]=0x449fad37 [fp2]=0x45e1ab07 [fp3]=0x45e1bbd2
  [fp4]=0x60b6e601 [fp5]=0x60b6e718
[group] also_killed=1
```

`rax` 里是 `libnspr4` 这 8 个字符 —— 典型的 `strncmp`/`memcmp` 把字符串头
8 字节读进寄存器的结果，属于**正常行为**，不是指针。而 `vector=13`（#GP）
不写 CR2，`ripte` 又显示 `nx=0`（可执行），所以不是"在数据页上执行"。

`mod=` 那行还暴露一个格式化 bug：`chrome-headless-shell+0x0x00000000049fa977`，
`lx_wd_hex` 自带 `0x` 前缀，外面又拼了一个。

### 45.5 下一步

1. 先定位那条 abort 文本到底从哪个 syscall 出来 —— 在 `writev`(20)、`pwrite64`(18)、
   `sendmsg` 三个入口各加一个"buffer 命中关键字就报 `[wt] nr=`"的探针，
   一轮就能确定，别再猜。
2. 修 `mod=...+0x0x` 的重复前缀。
3. SIGABRT 钩子留着，等下一次真走到 abort 就会打出调用栈。

## 批次 46：定位到 writev —— 拿到 abort 的完整调用栈

### 46.1 上一批的谜底

b46a 先用探针确认了一件事：**`linux_write(fd=1/2)` 一次都没被调用过**
（`[w2]` 计数 = 0）。也就是说 Chrome 的 stderr 输出**根本不走 `write`**。

查 `LX_SYS_WRITEV` 的处理就明白了：

```c
case LX_SYS_WRITEV:
    for (i = 0; i < cnt; ++i) {
        base/blen = iovec[i];
        r->rdi = base; r->rsi = blen; r->rax = ZH_SYS_WRITE;
        syscall_dispatch(r);          /* ← 转交给 ZH 老路径 */
    }
```

它把每个 iovec 拆成一次 **`ZH_SYS_WRITE`** 丢给 `syscall_dispatch`，
那条路直接往 shell 控制台打，压根不经过 `linux_write`。所以：
**文字能看见，是 writev 转 ZH 路径打印的；钩子不响，是因为挂错了地方。**
b43/b44 两批关于"fd 2 接通"的叙述全部作废。

### 46.2 改动

1. `signal.c` 里的 `lx_bt_dump` 改名导出为 `task_abort_backtrace(struct regs *)`，
   声明进 `task.h`。
2. `syscall64.c` 新增 `lx_wv_probe()`，在 writev 转交之前扫缓冲区，
   命中 `"bad_array_new_length"` 就抓栈。关键字可能跨 iovec，用 19 字节尾巴带过去。
3. 顺手修了 `mod=...+0x0x...` 的重复前缀（`show_hex64` 自带 `0x`）。

### 46.3 实测：栈出来了

```
execve=2  killed=0
... fd=8 spW sbad_array_new_length was thrown in -fno-exceptions mode
[bt] rsp=0x000000005fffefe0 rip=0x0000000060bea16c
[bt] 1  libc.so.6+0x706e2
[bt] 2  chrome-headless-shell+0xcf1c480
[bt] 4  libc.so.6+0x636d0
[bt] 9  libc.so.6+0x45b7e
[bt] 13 libc.so.6+0x288ec          ← 落在 abort() 内（abort 起点 0x288c5）
[bt] 39 chrome-headless-shell+0x5e0880d
[bt] 49 chrome-headless-shell+0x203d050    ← partition_alloc 分配器垫片
[bt] 55 chrome-headless-shell+0x20d68be
[bt] 69 chrome-headless-shell+0x2a0287f
[bt] 77 chrome-headless-shell+0x2a0788d
[bt] 102 chrome-headless-shell+0xf3a32b
[bt] 121 chrome-headless-shell+0x2a07c9c
[bt] 126 chrome-headless-shell+0x1006b06
```

几点判读：

- `13 = libc+0x288ec` 正好在 `abort` 里，说明这条链**穿过了 abort 本身**，
  不是"打印后立刻崩"的两段，而是 abort 内部又做了一次输出。
- `0xcf1c480` 反复出现在 2/22/26/60/112 号槽，而它已经超出 chrome 的
  `.text` 末地址 `0xc7d5f60` —— 这是 **`.data` 里的重复指针，不是返回地址**，
  栈上还夹着大量这种值，所以帧序号不连续（跳 1→2→4→9→13）。
- `0x203d050` / `0x20d68be` 属于 partition_alloc 的分配器垫片；
  `0x2a0287f / 0x2a0788d / 0x2a07c9c / 0x2a071be` 聚在一起，是同一个模块，
  很可能就是 `vector`/`basic_string` 的 `__vallocate` 一类调用点。

### 46.4 下一步

1. 把 `0x2a0287f`、`0x2a0788d`、`0x2a07c9c`、`0x2a071be` 四个偏移反汇编，
   看它们是不是同一个函数的相邻位置，以及各自调的是哪个 PLT 项
   （重点看有没有调到 `__throw_bad_array_new_length` / `operator new[]`）。
2. 帧里 0xcf1c480 这类 `.data` 假帧要过滤掉：只保留落在 `.text`
   （`0x202c000–0xc7d5f60`）和 `.plt` 段内的值，栈会干净很多。
3. 真正确定"谁传了负长度"之后，才是改 Chrome 侧数据的那一步。

## 批次 47：抓到真正的调用点 —— chrome+0x39bdb75

### 47.1 方法：用"noreturn 函数的返回地址"做精确判据

`__throw_bad_array_new_length` 是 noreturn，所以**调用者的返回地址一定留在栈上**，
而且那条 `ra-5` 处的指令必须正好是 `e8 rel32`、目标等于该函数。这个判据比
"值落在模块区间里"强得多，能把 `0xcf1c480` 那类 `.data` 假帧全部筛掉。

先离线在 `build/n6/find_throw.py` 里定位这个函数：

```
string file_off=0xf7ff20 vaddr=0xf7ff20 len=55
lea refs to string: ['0x5e1d2d4']
func starts: ['0x5e1d2d0']
call sites: 5510 处（说明它是被内联进各种分配点的通用函数）
```

⇒ `__throw_bad_array_new_length` 入口是 **chrome vaddr 0x5e1d2d0**
（运行时 `0x45e1d2d0`）。

然后把这个判据写进内核 `task_abort_backtrace()`：扫栈时对每个 qword 读
`q-5` 处的 5 个字节，是 `e8` 且 `q + rel32 == 0x45e1d2d0` 就报 `[bt!]`。

### 47.2 实测：一击命中

```
[bt!] caller ret=0x00000000439bdb7a k=69
```

反汇编核实：

```
39bdb70: e9 1b ff ff ff   jmp  39bda90
39bdb75: e8 56 f7 45 02   call 5e1d2d0        ← 就是它
39bdb7a: 67 0f b9 40 01   ud1  0x1(%eax),%eax  ← __builtin_unreachable 标记
39bdb87: cc ... cc                              ← 函数到此结束（填充）
```

函数范围：**chrome+0x39bda60 – 0x39bdb86**，约 0x126 字节。
里面有 `movabs $0xfffffffc00000000,%rax` 这类掩码运算，
形态上就是 `operator new[] / __libcpp_allocate` 那条通用分配垫片
—— 它负责在长度越界时抛 `bad_array_new_length`。

### 47.3 这个分配函数的调用者只有 4 处

`build/n6/find_caller.py` 扫全 `.text` 的 `e8`：

```
callers of 0x39bda60: 4
  0x20cdd59    ← partition_alloc 区域
  0x39bd97c    ← 同一个编译单元内部
  0x39be09e    ← 同一个编译单元内部
  0x499ff0b
```

而 b47a 的普通栈里还留着一个 `chrome+0x39bf405`，和 `0x39be09e` 同一片区域
——**它就是这条链的上一层**：某处代码 → `0x39bf405` 附近的函数 → `new[]`
→ 长度检查失败 → `__throw_bad_array_new_length`。

### 47.4 下一步

1. 反汇编 `0x39bf3xx – 0x39bf4xx`，确认它和 `0x39be09e` 那个调用点的关系，
   并把 `0x39bda60` 的 4 个调用点各自的上下文（传进 `rdi` 的长度从哪来）摊开。
2. 把同样的"noreturn 返回地址"判据再往上用一层：找到调用 `0x39bf405`
   所在函数的那条 `call`，一路走到能把名字对上的地方
   （`ProfileImpl` / `StoragePartitionImpl` 那一层）。
3. 到这里已经能确定：**不是内核把长度算错，是 Chrome 自己在构造一个
   超大 `new[]`**；接下来是查那个长度是从哪个配置/路径算出来的。

## 批次 48：那个 `new[]` 到底在检查什么 —— 长度 ≥ 2^61

### 48.1 反汇编 0x39bda60，语义完全对上

```
39bda67: mov    %rsi,%rbx          ; rbx = count
39bda6a: mov    %rdi,%r14          ; r14 = out_ptr（容器对象）
39bda6d: test   %rsi,%rsi
39bda70: je     39bdb6e            ; count == 0 → 走空指针分支
39bda76: mov    %rbx,%rax
39bda79: shr    $0x3d,%rax         ; count >> 61
39bda7d: jne    39bdb75            ; ← 非零就 throw bad_array_new_length
39bda83: lea    0x0(,%rbx,8),%rdi  ; bytes = count * 8
39bda8b: call   3d54570 <_Znam@@Base>       ; operator new[](bytes)
39bda90: mov    (%r14),%rdi
39bda93: mov    %rax,(%r14)                 ; 存新指针
39bdaa3: call   3046230 <_ZdaPvm@@Base>     ; 释放旧数组
39bdaa8: mov    %rbx,0x8(%r14)              ; 存新长度
```

所以这个函数是 "**给 8 字节元素的数组换一块 count 那么大的存储**"，
签名是 `(容器对象, count)`。它的越界判据不是 `count*8` 溢出，
而是 **`count >> 61 != 0`，也就是 count ≥ 2^61**。

这一点把范围一下缩死了：**普通的大数（比如 0xFFFFFFFF）不会触发它** ——
4G × 8 = 32GB，那会走 `operator new[]` 抛 `bad_alloc`。
能落到这里的 count 只有两类：**`(size_t)-1`（即 0xFFFF...FFFF）**，
或者一个被当成整数的**指针值**。

`-1` 是最像的：`read()` / `getdents` / `readlink` / `stat` / `sysconf`
之类返回 -1 时，如果调用方没查错就把它当成长度丢进 `resize()`，就是这副样子。

### 48.2 上一层：一个带溢出检查的 resize

```
39be08a: cmp    %r14,%r12
39be091: jbe    39be207          ; r12 <= r14 就不用动
39be097: mov    -0x40(%rbp),%rdi ; 容器
39be09b: mov    %r12,%rsi        ; count = r12
39be09e: call   39bda60          ; ← 就是这里
```

而同一片代码里还有：

```
39bf403: mov    %rsi,%rax
39bf406: add    %r12,%rax
39bf409: jb     39bfbc7          ; 加法溢出了就跳
```

说明这个编译单元本身在做长度算术、还带溢出保护 —— 也就是说
**Chrome 自己的代码是谨慎的**，是喂进来的那个 `r12` 一开始就是垃圾值。

### 48.3 结论与下一步

现在的判断已经能写成一句话：
**某个 `read`/`getdents`/`stat` 类的系统调用返回了 -1（或别处的指针值），
被容器当成长度去 resize，于是 `count ≥ 2^61`，`operator new[]` 前置检查
直接抛 `bad_array_new_length`。**

下一步要抓的是"这个 count 从哪进来"：

1. 在 `task_abort_backtrace` 里把 `[bt!]` 那一帧的 `k=69` 附近再往外扩，
   同时把该函数入口参数（`rdi`/`rsi` 在 call 前的值）打出来 ——
   只要看到 `rsi = 0xFFFFFFFFFFFFFFFF`，就能确定是 -1 那条路。
2. 更省事的办法：给"返回 -1 的系统调用"加一张计数表，
   在 abort 时把这 8 个 pid 各自的 `-1` 次数打出来，看哪个号最可疑。
   候选优先级：`getdents64`(217)、`readlinkat`(267)、`newfstatat`(262)、
   `read`(0)、`lseek`(8) —— 这几个都是"返回长度/偏移"的。

## 批次 49：加"返回 -1"计数表；这一轮却看到分配器自己崩了

### 49.1 改动

`syscall64_dispatch()` 在 linux 分支返回后统计负返回值：按 `(pid, nr)`
累计到 24 个槽位（`g_neg[]`），`lx_neg_note()` 记、`lx_neg_dump()` 打。
`task_abort_backtrace()` 一进来就先 dump 这张表 ——
目的很直接：**看哪个"返回长度/偏移"的系统调用在反复返回 -1**。

### 49.2 实测：这轮没走到 abort，走的是分配器里的 #GP

```
execve=2
[task] killed: pid=1 vector=13 rip=0x42045318
  mod=chrome-headless-shell+0x2044318
  rsp=0x5ffff2f0  rbp=0x5ffff330
  [rbp+8]=0x439bdaa8            ← 正好是 0x39bda60+0x48（operator new[] 调用点之后）
  [stk] ... 0x439be0a3 ...      ← 0x39be09e 那条 call 的返回地址
  [rips] 0x43d545a5             ← _Znam 内部（基址 0x3d54570 + 0x35）
  rax=0xff00000000000000  rbx=0xff000000000000ff
  rdi=0x4ce22000  rcx=0x0000102000000000
[group] also_killed=1
```

这条链非常干净，从下往上：

1. `0x39be09e` 那次 resize 调用（count 通过检查，没触发 bad_array_new_length）
2. `0x39bda60` 里算出 `bytes = count * 8`，`call _Znam`
3. `_Znam`（`0x3d54570`）进去 0x35 字节，在 **`0x2044318`** 处 #GP

也就是说：**这一次长度是合法的**，真正崩的是分区分配器内部。
`rax=0xff00000000000000` / `rbx=0xff000000000000ff` 这种"高位全 ff、低位全 00/ff"
的形态很有特征，不是随机垃圾。

### 49.3 这意味着什么

前面几批一直在追 `bad_array_new_length`，但它可能只是**同一个根因的第二种表现**：
真正的问题在 `0x203xxxx–0x20xxxxx` 这片（partition_alloc / 分配器垫片），
长度合法时它会在 `0x2044318` #GP，长度非法时它在 `0x39bdb75` 抛异常。

两处都指向"**分配器读到了不该读的东西**"，而不是上层传参错了。

### 49.4 下一步

1. 反汇编 `0x2044318` 前后，看它读的是哪个结构体字段、基址从哪来
   （`rdi=0x4ce22000` 很像是某个全局对象，`rcx=0x102000000000` 像是分区起始）。
2. `[neg]` 表这次没机会打印，因为它挂在 abort 路径上；改成**看门狗每轮也打一次**，
   这样不管走哪条分支都能拿到数据。
3. 把 `0x2044318` 和 `0x39bdb75` 两条路的公共上游找出来 —— 如果它们都经过
   同一处"读分区元数据"，那就锁定一个点了。

## 批次 50：[neg] 表终于拿到数据 —— readlink 是最大嫌疑

### 50.1 改动

`[neg]` 表原来只在 abort 路径上打印，遇到"没走到 abort"的轮次就永远看不到。
改成**看门狗第 3 次巡检时无条件打一次**，不管最后死在哪一支都能拿到数据。

### 50.2 实测

```
[neg] pid=1 nr=21  n=2     21  = access
[neg] pid=1 nr=334 n=1     334 = rseq（本来就该 ENOSYS）
[neg] pid=1 nr=137 n=2     137 = statfs
[neg] pid=1 nr=257 n=5     257 = openat
[neg] pid=1 nr=72  n=1     72  = fcntl
[neg] pid=1 nr=89  n=2     89  = readlink      ← 只有它"返回长度"
[neg] pid=2 nr=4   n=2     4   = stat
[neg] pid=3 nr=13  n=1     13  = rt_sigaction
[neg] pid=3 nr=21  n=1
[neg] pid=4 nr=13  n=1
[neg] pid=4 nr=21  n=1
```

同一轮 `[bt!] caller ret=0x439bdb7a` 又出现了 —— 也就是
`bad_array_new_length` 那条路确实还会走，和分配器 #GP 交替出现。

### 50.3 为什么单单怀疑 readlink

在这张表里，**只有 `readlink(89)` 的返回值天然是"长度"**。
`access`/`statfs`/`fcntl`/`openat`/`stat`/`rt_sigaction` 的返回值都是状态码，
-1 只会让分支走错，不会被当成长度。

而 `readlink` 返回 -1、调用方没查错直接 `resize(ret)`，
`ret` 就会被当成 `size_t` = `0xFFFFFFFFFFFFFFFF` ——
**正好满足 b48 反汇编出来的判据 `count >> 61 != 0`**，
`operator new[]` 立刻抛 `bad_array_new_length`。这条链能一路对上：

```
readlink() = -1
   → vector<char>::resize((size_t)-1)
      → count >> 61 = 0x7  （非零）
         → 0x39bdb75 call __throw_bad_array_new_length
            → abort() → SIGABRT → dead=134
```

### 50.4 为什么 readlink 会失败

Chrome 启动早期一定会 `readlink("/proc/self/exe")`、`readlink("/proc/self/cwd")`。
我们的合成 `/proc` 里，`/proc/self/exe` 很可能**没有实现**，
或者返回的是 EINVAL（不是符号链接）而不是写回路径，
于是 Chrome 拿到 -1。

### 50.5 下一步

1. 把 `readlink` 失败时的**路径**打出来（复用 `[lx fail]` 里已有的 path 打印，
   把 nr=89 加进那个白名单）。一轮就能确认是不是 `/proc/self/exe`。
2. 给 `readlink` 补上 `/proc/self/exe` → 写回 `/chrome/chrome-headless-shell`，
   `/proc/self/cwd` → `/`，其余返回 EINVAL 但**长度写 0**（而不是 -1）。
3. 顺带把 `access` 的 2 次失败也记下来 —— sandbox 用的 `access(F_OK)` 失败会让
   Chrome 走降级路径，虽然不致命但会改变行为。

## 批次 51：发布前清理（诊断探针下线、构建指纹、配置外置）

### 51.1 更正说明（针对本文件前面的批次 43 / 44）

批次 43、44 写的 **"fd 2 接通生效，抓到了 Chrome 死因原文"** 这个归因是**错的**。
批次 45 的实测已经推翻：`linux_write(fd=1/2)` 一次都没被调用过（`[w2]` 计数 = 0），
那段 abort 文本实际是 `writev` 把每个 iovec 拆成 `ZH_SYS_WRITE` 交给
`syscall_dispatch` 之后、由 ZH 老路径直接打到控制台的。
读到这里请以批次 45 之后的结论为准。

### 51.2 诊断探针改为编译期开关

`--enable-logging=stderr` 那条链上原本每个 `writev` 都要把用户缓冲再拷一遍
做子串扫描（`lx_wv_probe`），而且 `static carry[19]` 是多线程共享的，
并发 writev 时可能拼出假匹配、误触发一次 128 qword 的栈转储。

现在：

```c
#ifndef ZH_DIAG
#define ZH_DIAG 0
#endif
```

- `lx_wv_probe`、`[fx]` futex 流水、`[w2]` fd 探针都只在 `ZH_DIAG=1` 时编入；
- 默认构建里这些字符串在 ELF 里已经查不到（`strings | grep '\[fx\]'` = 0）；
- 需要继续查崩溃时：`ZH_DIAG=1 ./build.sh`。
- `[bt]` / `[bt!]` / `[neg]` 保留 —— 它们只在 abort 路径上触发。

### 51.3 构建指纹

版本号一直是 1.0，但 ISO 每次构建都不一样，下载的人没法区分。现在
`build.sh` 把所有 `.c/.h` 排序后取 sha256 前 8 位，编成 `ZH_OS_SRC_HASH`：

```
zh_OS 1.0 (x86_64) build ab9f5130 (gcc 15.2.0) #1 Dec 11 2026 20:41:55
```

`uname` 也会打印同一串。别人贴一张截图就能对上具体是哪次构建。

### 51.4 配置外置 + 仓库卫生

- `upload_to_nas.py` 里的 `192.168.2.28` / 账号 / 私钥路径移出源码，
  改为 **环境变量 > `nas.conf` > 报错**；`nas.conf` 进 `.gitignore`，
  仓库里只留 `nas.conf.example`。
- `.gitignore` 不再整目录忽略 `iso/`：那里有 308 个 GRUB 运行时文件是有意入库的，
  整目录忽略会让以后新加的文件静默丢失。
- `drivers/acpi.c` 的 `-Wint-to-pointer-cast` 改成显式 `(uintptr_t)`：
  复核后确认那条路径本来就是 32 位恒等映射，不是 bug，只是把意图写清楚。

### 51.5 发布前自查结果（供发布说明引用）

- 127 个 `.c` 用 build.sh 同款 CFLAGS 全量编译，0 error。
- 仓库内无 token / 私钥（扫 `ghp_` / `github_pat_` / `OPENSSH PRIVATE KEY`，0 命中）。
- 三个 `.sh` 是 LF + 755，Linux 上 clone 即可执行。
- 已知未修：`elf_load_node` 对 ET_EXEC 的 `AT_PHDR` 仍错（chrome 是 ET_DYN 不受影响）。

## 批次 52：源码构建的 UEFI 缺口（发布前体检发现）

`iso/`、`build/` 的入库策略改完之后，用**全新 clone + 干净 Ubuntu 22.04** 复现了一遍
"用户拿到源码之后会怎样"，结果两步都不对：

1. `build.sh` 直接失败：
   `xorriso ... Cannot find in ISO image: bin_path='/boot/grub/i386-pc/eltorito.img'`。
   `eltorito.img` 本来是 `grub-mkrescue` 临时生成的，Ubuntu 22.04 的 `grub-pc-bin`
   包里根本没有，只有作者本机（以前跑过 mkrescue）才有。
   现在 `build.sh` 检查 `/usr/lib/grub/i386-pc/eltorito.img`，没有就用
   `grub-mkimage -O i386-pc-eltorito` 现造一个。
2. 就算能构建，ISO 也**只有 BIOS**：UEFI 需要 `x86_64-efi` 模块，而它在 `build/` 里，
   仓库不带，准备脚本也从没发布过（`build/` 整目录被忽略）。
   现在仓库里有 `tools/get_grub_efi.sh`（`apt-get download grub-efi-amd64-bin` +
   `dpkg-deb -x`，不需要 root），`build.sh` 认 `tools/grub-efi`。
   构建摘要会如实打印 `启动支持 : BIOS + UEFI` 或 `仅 BIOS（UEFI 需要先跑 ...）`。

云主机上验证：clone → `bash build.sh`（仅 BIOS，10,512,384 字节）→
`bash tools/get_grub_efi.sh` → 再构建（22,046,720 字节，双启动）→
QEMU 起盘打印 `zh_OS 1.0 (x86_64) build ab9f5130` 到登录页。

## 批次 53：readlink("/proc/self/cwd") 与 "/proc/self/root"

批次 50 留下的怀疑是 `readlink` 返回 -1 被当成长度。这轮把失败路径本身打出来
（`[rl] EINVAL <path> size=N`，最多 16 条），并补上：

- `/proc/self/cwd` → `/`
- `/proc/self/root` → `/`

内核里所有路径本来都是绝对的，工作目录就是根，这个返回值不是编的。
补完之后 `[rl]` 一条都没有了 —— readlink 这条线到此为止，它不再是嫌疑。

## 批次 54：LD_DEBUG 打开了一扇窗，也暴露了栈布局的一个 bug

为了知道 ld.so 到底走到哪一步，给初始栈的 envp 临时加了一条 `LD_DEBUG=reloc`。
第一次跑直接崩在 `ld.so+0x175c6: movzbl (%rdi),%esi`，`rdi=0x60000000`
（正好是栈顶上面一页）。

原因是只加了字符串、忘了把它算进 `strings_bytes`：`blob_off` 少了 16 字节，
最后一串 env 写到页外去了。补上 `strings_bytes += sizeof(env_dbg)` 之后正常。

**这是自己造的 bug，不是内核缺陷**，但它顺便证明了：
`LD_DEBUG` 的输出能出现在本机控制台上，也就是说 Chrome/ld.so 往 fd 2 写的东西是能看到的。

`LD_DEBUG=reloc` 的结果很有价值：`calling init:` 一路列到
`libnss3 / libnssutil3 / libatk-bridge / libudev / libasound ...`，
说明**ld.so 把整棵依赖树都重定位完了**。这比批次 46 时的进度远了整整一个阶段。

## 批次 55：把失败系统调用连同路径一起打出来

`[lx fail]` 原来只对 open/stat/openat/newfstatat 打路径，这轮加上
`access(21) / statfs(137) / readlink(89) / readlinkat(267)`。这批失败全是"正常失败"：
`/etc/ld.so.preload`、`/etc/selinux/config`、`/sys/fs/selinux`、`/selinux`、
`/proc/filesystems`、`/proc/mounts`、`/etc/localtime`、`/usr/share/zoneinfo/`、
`/proc/self/mem`（EPERM）。真 Linux 上这些也都会失败，Chrome 有兜底。

## 批次 56：抓到了 Chrome 自己的 FATAL 原文

崩溃线程的栈里有明文：

```
[1101/000000.760000:FATAL:sandbox/linux/services/thread_helpers.cc:41] \
Check failed: . : Operation not permitted (1)
```

把栈上那 16 个 qword 按小端拼起来就是上面这句。对应的调用是
`ThreadHelpers::IsSingleThreaded()`：它 `open("/proc/self/task")` 再 `getdents64`，
数目录里是不是只有自己一个 tid。我们没有这条路径，open 直接失败，PCHECK 把 zygote 打死。

## 批次 57：实现 /proc/self/task

新增伪设备 `ZH_DEV_PROCTASK`：

- `open("/proc/self/task")`（以及 `self/task`）成功；
- `getdents64` 只回 `.`、`..` 和当前 tid 三项，`IsSingleThreaded()` 数到 1 就放行。

改完这一条，`thread_helpers.cc:41` 的 FATAL 消失，Chrome 继续往下走：
**fork 出 zygote 子进程（pid 3/4）、execve 重新进来、mmap `headless_lib_strings.pak`
（5,047,246 字节）和 `headless_lib_data.pak` 都发生了**。
这是本项目第一次让 Chrome 走到"多进程 + 资源包"这一层。

## 批次 58：栈上 ASCII 扫描器 + 仍然存在的 bad_array_new_length

`CHECK`/`int3` 那条路的报错文本是先拼在自己栈缓冲里、再往 fd 2 写的，
本机只要丢一次字就什么也看不到。加了个只在"任务被信号打死"时跑的扫描器：
按页 `vmm_probe` 跳过未映射页，在 `rsp-1KB .. rsp+8KB` 里找长度 ≥16 的连续可打印串，
最多贴 6 条。批次 56 那句 FATAL 就是这种文本。

当前状态（诚实记录）：

- 依赖树全部重定位完成，残留的 `localtime64` / `localtime64_r` 符号缺失只是
  ld.so 的 `symbol lookup error` 警告，Chrome 用的是自有时间实现，不影响；
- 仍然有两类收尾崩溃，且**同一份 ISO 连跑两次结果不同**：
  1. 多数轮次：`bad_array_new_length was thrown in -fno-exceptions mode`，
     仍然是 `chrome+0x39bdb75`（`count >> 61 != 0` 的 resize）；
  2. 少数轮次：`int3`（vector=3）停在 `chrome+0x2b6f2d8`，`[asc]` 没扫到文本。
- `child exit=127`、`/proc/self/mem` EPERM 都没排除，但都不足以单独解释这两条。

下一步方向（按优先级）：

1. 在 chrome 的 `0x5e1d2d0`（`__throw_bad_array_new_length`）入口临时种一个 `int3`，
   让内核在抛异常那一刻把 `rsi`（count）和真实调用链打出来 —— 这是唯一能直接
   看到"谁传了个 -1 当长度"的办法；
2. 补 `/proc/self/mem`（读路径即可），排除 `fcntl(3)` 的 -22 分支；
3. 把 `[fx]` 只对 pid=1 打开，确认 int3 那轮的 futex 等待是不是丢了唤醒。

## 批次 59：在抛异常入口种 int3（第一步没打中，但换来一个新现场）

计划是：把 chrome 的 `__throw_bad_array_new_length` 入口临时改成 `0xCC`，
崩溃线程在"抛异常那一瞬"停下，内核照例打印 `rsi`（count）和栈上一排返回地址。
按老规矩做成编译期开关：`ZH_N6_BP=1 bash build.sh` 才编，发布版一行都不带。

实现方式是改**文件缺页装帧**那一刻：`vmm_file_fault()` 把页内容填进物理帧、
挂 PTE 之前，如果这一页正是目标页，就把页内 `0xD0` 处写成 `0xCC`。
这样改的是将来真正执行的那份内容，不用给用户代码开可写窗口。

两次运行的现场：

1. `elf cm`（多进程）：**没有崩**。Chrome fork 出 zygote（pid 3/4）、两次 execve 重进、
   mmap 两个 `.pak`，然后父进程自己报
   `ERROR:content/common/zygote/zygote_communication_linux.cc:174 NOTREACHED hit.
   Did not receive ping from zygote child` —— 子进程 `last_nr=231`（exit_group）先退了，
   父进程在后面等不到 ping。**卡点从"抛异常"前移到了 zygote 握手**。
2. `elf cr`（单进程）：死在 `vector=3`、`rip=0x453f3d6a`、`mod=chrome-headless-shell+0x53f2d6a`，
   现场是一串 `rsi=6 rdi=0 rdx=0`、`[stk]` 里第一层返回地址 0x453c9d84。
   我们的 `[n6] armed` 一次都没打出来 —— 也就是说这两次都没走到那个 throw 入口。

顺手发现一个**坐标系问题**（下一批必须先校准）：

`readelf -lW` 显示 chrome 各段 `p_offset` 与 `p_vaddr` 差 0x1000
（文本段 `off=0x202b000 / vaddr=0x202c000`），所以"运行时地址 - 0x40000000"
不等于文件偏移，要看段落在哪一段。用文件偏移直接 `dd` 到的 0x53f2d6a 是 `0f 0b`（ud2
填充），跟"这条指令真的被执行"这件事对不上，说明现在 `mod=...+0x53f2d6a` 这个
偏移的基准点（0x40000000 还是 0x40001000）需要先用一条已知指令验证。
`__throw_bad_array_new_length` 那页也同理：`0x5e1d2d0` 处的文件字节是 `40 02 cc cc`，
不像函数入口，得先把 bias 校准，再决定 int3 种在哪个偏移。

结论（诚实）：b59 没有拿到 count，但把多进程路线的卡点从"崩溃"推进到
"zygote 子进程退出、父进程等 ping 超时"，这是一条全新的、可继续查的线索。
下一步两条并行：

1. 校准 chrome 的 bias（用一条已知指令/已知字符串地址反推），把 `0x39bdb75`、`0x53f2d6a`、
   `0x5e1d2d0` 这几个偏移全部重新对一遍；
2. 查 zygote 子进程为什么 exit：在 `exit_group` 分支里把 pid、退出码和 argv[0]
   打到串口（现在的 `child exit=127` 看不出是谁）。

## 批次 60：校准坐标 —— `chrome+0x...` 之前一直少了 0x1000

b59 里"文件字节和现场对不上"的谜底找到了，不是内核装载错，是**模块表报错了坐标系**。

`readelf -lW` 显示 chrome 的文本段 `p_offset=0x202b000`、`p_vaddr=0x202c000`，
两者差 0x1000。而 `lx_mod_lookup()` 返回的是
`file_off + (rip - 段起始虚拟地址)` —— **文件偏移**，不是链接时的 vaddr。
于是崩溃行写着 `chrome+0x53f2d6a`，拿这个数去 `objdump -d --start-address=` 看到的
是"文件偏移 0x53f2d6a 那一带的字节"，差整整一页，反汇编出来的指令自然是错的。

修法：`lx_mod_add()` 多收一个 `delta = p_vaddr - p_offset`，`lx_mod_lookup()` 返回
`delta + file_off + (rip - start)`，也就是链接时的 vaddr。两个装载路径（`elf_load_at`
的逐页拷贝、`elf_load_node` 的按需文件映射）都传这个 delta；`mmap` 文件分支没有
ELF 段的概念，传 0。

同时在 `elf_load_node()` 里加一行坐标打印：

```
[n6] node bias=0x40000000 entry=0x4597d990
```

实测确认 **bias 就是 0x40000000**，`entry = 0x4597d990`（= bias + e_entry 0x597d990）。
所以 b59 把 int3 种在 `0x45e1d2d0` 那页没有打中，原因不是 bias 偏了，而是
`0x5e1d2d0` 这个"入口"本身还需要再核实（那页文件字节是 `40 02 cc cc`，不像函数开头）。

校准之后的崩溃行（`elf cr`，单进程）：

```
vector=3 rip=0x453f3d6a ... mod=chrome-headless-shell+0x53f3d6a
rsi=6 rdi=0 rdx=0 rax=0 rbx=0x6f2a82d0
[stk] ... 0x453c9d84 ... 0x453f3f18 ... 0x453f3a78 ... 0x453f3a1a ...
```

`0x53f3d6a` 附近在文件里是 `0f 0b`（ud2）+ 一串 `cc`，`0x53f3d69` 才是那个 `cc`：
也就是说 rip 已经被 int3 推进了一条，落点正好在 Chrome 的
`IMMEDIATE_CRASH`（`int3`）代码块里 —— **这是一次 CHECK 失败**，只是这次的
CHECK 文本没有留在栈上，`[asc]` 也就没扫到。

## 批次 60 附带：`exit_group` 带 pid / 退出码 / 程序名

b59 的多进程现场里，zygote 子进程"悄悄退了"，父进程只报
`Did not receive ping from zygote child`，看不出是谁退的、退成什么码。
现在 `exit_group` 会打一行：

```
[lx] exit_group pid=N code=C name=/chrome/chrome-headless-shell
```

下一轮跑 `elf cm` 就能直接看到 zygote 子进程的退出码。

## 当前状态

- 依赖树、zygote fork、资源包 mmap 都通了；两条路线的卡点已经分开：
  - 单进程（`elf cr`）：Chrome 自己的 CHECK 失败，落在 `chrome+0x53f3d6a` 的 int3 块，
    现场缺 CHECK 文本；
  - 多进程（`elf cm`）：zygote 子进程先退出，父进程等 ping 20s 后 NOTREACHED。
- 下一步：用新加的 `exit_group` 行确认 zygote 的退出码；同时把 `0x53f3d6a`
  的调用者 `0x53c9d84` 反汇编出来，判断是哪一类 CHECK（mojo/文件描述符/线程）。

## 批次 61：zygote 子进程的退出码是 127

新加的 `exit_group` 一行立刻给了答案（`elf cm`，多进程路线）：

```
[lx] exit_group pid=3 code=127 name=/chrome/chrome-headless-shell
[lx] exit_group pid=4 code=127 name=/chrome/chrome-headless-shell
```

两个 zygote 子进程都是 **127**，而且是在 execve 成功之后自己走的。
127 在 Chromium 里不是"随便一个数"：`base::LaunchProcess` 之类拿它表示
"exec 失败 / 找不到东西"，glibc 的 ld.so 也用它表示"共享库加载失败"。
换句话说，父进程等 ping 超时只是果，因在**子进程那边的动态链接或启动路径**。

这一轮同时把单进程那条 CHECK 的现场看清楚了（`chrome+0x53f3d69` 附近）：

```
53f3d4a: mov $0xca,%edi          ; 202 = SYS_futex
53f3d5b: call syscall@plt
53f3d60: mov -0x8(%rbp),%rdi
53f3d64: jmp  53f3cc1
53f3d69: int3                    ; 崩溃落在这一条（rip 已经推进到 53f3d6a 的 ud2）
53f3d6c: ud1 ...
```

也就是说崩溃点是 Chrome 自己的 **futex 包装函数尾部**：它直接用
`syscall(202, ...)`，失败/异常时落到紧跟其后的 trap 块。这跟 `[wd]` 里
"十几条线程 `last_nr=202`、停在 futex 上"是同一片区域。

## 下一步（已收窄到两个具体动作）

1. 给 chrome 的子进程 exec 加 `LD_DEBUG=libs`（只在 `argc <= 8`、也就是 zygote
   子进程那一支），看 ld.so 到底是在找哪个库时放弃的 —— 127 的标准含义就是它；
2. 把 `0x53f3d40` 这块 futex 包装的调用者找出来（`jmp 53f3cc1` 是它的正常出口），
   确认 CHECK 是"futex 返回值不对"还是"等超时"。

## 批次 62：LD_DEBUG 又踩了同一个坑（这次是自己的布局顺序）

给 zygote 子进程注入 `LD_DEBUG=libs` 的第一版，两个子进程直接死在
`vector=14 cr2=0x6 rip=0x4e0175c6`（ld.so+0x175c6 的 `movzbl (%rdi),%esi`，rdi=6）。

原因和 b54 一模一样，只是这次在 `build_execve_stack()` 里：
`envp_off` / `aux_off` 都按 `envc` 算，而我是在**写完 env 字符串之后**才 `envc += 1`，
于是多出来的那个 envp 指针正好落在 auxv 区，把 auxv[0] 覆盖成一个栈指针。
ld.so 解析 auxv 时把这个指针当成字符串地址，`movzbl (%rdi)` 直接 #PF。

修法：把"要不要注入"的决定提到算布局之前 —— `inject_dbg` / `envc_src` 先定，
`envc` 先加，后面写指针时用 `env_va[envc_src]`。改完 cr2=0x6 消失。

顺带定了一条规矩：**这段注入只在 `ZH_DIAG=1` 的诊断构建里编**
（`#if ZH_DIAG`），发布版不给任何用户程序改环境。

## 仍然没有 LD_DEBUG 输出

修好布局后，两个 zygote 子进程依旧：

```
[lx] exit_group pid=3 code=127 name=/chrome/chrome-headless-shell
[lx] exit_group pid=4 code=127 name=/chrome/chrome-headless-shell
```

而且 **ld.so 一条 `LD_DEBUG` 输出都没有**。这有两种解释，得靠下一批分开：

1. 子进程的 fd 2 在 exec 之后不是控制台（写失败，静默），
   glibc 的 `_dl_signal_error` 打印失败后仍走 `_exit(127)`；
2. 子进程根本没走到"解析 LD_DEBUG"这一步 —— 它在 ld.so 更早的阶段就决定退出 127。

验证办法（下一批）：在 exec 完成、跳到用户态之前，把 fd 0/1/2 是否打开、
以及 `AT_EXECFN` / `AT_PHDR` / `AT_ENTRY` 三项打到串口；再把
`AT_PHDR`（已知对 ET_EXEC 仍是错的）在 chrome 子进程这一支单独核对。

## 批次 63：子进程的 fd 2 是好的，问题在 ld.so 更前面

诊断构建（`ZH_DIAG=1`）里，exec 跳到用户态之前打了一行：

```
[n6] child exec fd0/1/2 = 1/5 1/5 1/5  AT_PHDR=0x40000040
     AT_ENTRY=0x4e0232c0  interp=0x4e000000
```

- 三个 fd 都是 `used=1 / kind=5`（`ZH_FD_DEV` 控制台）——**fd 2 是开着的**，
  "ld.so 报错写不出去所以静默"这条假设可以划掉了（至少不是 fd 被关）。
- `AT_PHDR=0x40000040` 与 bias 0x40000000 自洽；`AT_ENTRY` 指向 ld.so 入口
  （解释器入口，符合 `has_interp` 分支的处理）；`interp=0x4e000000` 也对。

所以 127 是 ld.so（或 chrome 自己在 ld.so 之后）**主动**退的，而且没留任何 stderr 文本。
这一轮里 pid=4 还换了一种死法：

```
vector=6 rip=0x486e423f  mod=chrome-headless-shell+0x86e423f
rcx=rdx=0x2020202020202020   ; 一整串空格
r15=0xe                      ; 14
```

`vector=6` 是 `ud2`（Chrome 的 `__builtin_trap`），寄存器里是一整片空格——
很像在格式化/拼接字符串（`base::StringPrintf` 那类）。pid=3 依旧是 `exit_group(127)`。
主进程最后也倒了：`vector=13 rip=0x4479001`（空指针解引用），
说明子进程死掉之后主进程的后续流程也没撑住。

## 现状与下一步

- 已知：fd 通道正常、auxv 三项自洽、zygote 子进程在 ld.so 早期主动 `exit(127)`，
  且 stderr 没有任何输出。
- 下一步最直接的一招：**在 `lx_mod` 表里给 ld.so 也登记段**（现在 `mod=?+0x175c6`
  就是没登记的表现），然后在 `exit_group` 时把"最后一个用户态 rip"打出来 ——
  这样即使子进程静默退出，也能知道它最后一条指令落在 ld.so 的哪个函数里。
  这批先落这个改动，下一轮直接看数据。

## 批次 64：静默退出也能留下证据 —— 最后一次用户态 rip

两件事：

1. **把 ld.so 也登记进 `lx_mod` 表**：以前崩在解释器里只能看到 `mod=?+0x175c6`，
   既不知道是谁，也没法直接反汇编。现在 exec 装完解释器就按"load_base + 文件大小"
   登记一段（ld.so 只有 ~250KB）。
2. **`exit_group` 打出最后三条用户态 rip**（带模块名+偏移）。
   这样像 zygote 子进程那样"一句话不说就 exit(127)"的，也能知道它最后在干什么。

第一次跑出来的样子：

```
[lx] exit_group pid=4 code=127 name=/chrome/chrome-headless-shell
     r0=0x4e00f964(?+0xf964) r1=0x4e00f964 r2=0x4e029738(?+0x29738)
```

对照宿主机的 glibc 一看就明白这两条是什么：

- `0x29730`: `endbr64; xor %eax,%eax; syscall`，`0x29738` 是**系统调用返回之后**
  那条 `cmp $0xfffffffffffff000,%rax`。`eax=0` 说明这次是 `read`。
- `0xf964` 是一个函数尾声（`add $0x938,%rsp; pop rbx..rbp; ret`）。

也就是说：子进程在退出前做的最后一件事是**读某个 fd**，然后从某个函数返回就走了。
同一次运行里还能看到 `[lx fail] pid=4 nr=0 ret=-1 a=14` —— `read(fd=14)` 直接失败
（返回 -1，不是 -EBADF），这条现在是最可疑的线索。

顺带：这一轮 `mod=?` 还在，说明解释器的登记**没生效**（`lx_mod` 表可能已经满了，
或者登记走的是没覆盖到的那条装载分支）——下一批先确认表里到底有几项。

## 当前状态

- 子进程 fd 0/1/2 正常、auxv 三项自洽、退出码 127 是 ld.so 主动给的；
- 最后一条用户态 rip 落在 ld.so 的 `read` 包装之后；
- `read(fd=14)` 返回 -1，下一步查这个 fd 是谁、为什么读失败。

## 批次 65：模块表满了（197/200），读失败探针上线

诊断行里多打了一个 `mods=`：

```
[n6] child exec ... interp=0x4e000000 mods=197
[n6] child exec ... interp=0x4e000000 mods=214
```

模块表上限原来是 **200 项、全局共享**，父进程把 chrome 的 4 个段和几十个 .so
都登记进去之后已经 197 项，轮到解释器登记时就静默丢弃 —— 所以崩在 ld.so 里
一直显示 `mod=?`。现在把表放大到 **512 项**（`LX_MOD_MAX`），并加了
`lx_mod_count_get()` 供诊断打印。

`read` 失败也接了一条探针（`ZH_DIAG` 构建才有，最多 24 行）：

```
[rd!] t=<tick> fd=<n> kind=<zfile kind> len=<请求长度> ret=<返回值> [path=...]
```

这次重跑没有复现 `read(fd=14) ret=-1`（同一份 ISO 不同轮次的现象本来就有波动），
所以那条线索还挂着。已经确认的是：两个子进程最后三条用户态 rip 全在 ld.so 的
`0x4e00f964`（函数尾声）和 `0x4e0297xx`/`0x4e017edb` 一带 —— 都在"读文件/读库"
这条路上，跟 127（加载失败）是一致的。

## 下一步

1. 确认解释器登记现在真的生效（`mods` 从 197 涨到 214，且 `mod=?` 应当变成
   `ld-linux-x86-64.so.2+...`）；
2. 复现 `read(fd=14)` 失败：跑 2~3 次 `elf cm`，抓到 `[rd!]` 那一行就能知道
   fd 14 的 kind 和 path。

## 批次 66：抓到 ld.so 的完整遗言 —— `_dl_check_map_versions` 断言

b65 只是"扩表 + 加探针"，这一批把 zygote 子进程临死前写到 fd 2 的东西**整段**捞了出来。

做法：内核在 `LX_SYS_WRITE` / `LX_SYS_WRITEV` 命中 fd 2 时，把字节按 pid 累积到
4KB 缓冲里，`exit_group(code != 0)` 时一次性倒到串口（`[err] pid=N bytes=... >>> ...`）。
中间踩到一个真 bug：`writev` 的循环里 `r->rdi` 会被改写成 iovec 的 base 当写缓冲，
所以"这是不是 fd 2"必须在进循环前存下来（`wv_fd`）—— 之前只捞到第一段，
后面的正文全被当成"不是 stderr"丢掉，这也是为什么错误信息老是被截成半句。

拿到的原文：

```
[err] pid=3 >>> find library=libblkid.so.1 [0]; searching
                search path=/chrome (LD_LIBRARY_PATH)
                 trying file=/chrome/libblkid.so.1
              find library=libselinux.so.1 [0]; searching
                 trying file=/chrome/libselinux.so.1
              find library=libsystemd.so.0 [0]; searching
                 trying file=/chrome/libsystemd.so.0
              Inconsistency detected by ld.so: dl-version.c: 204:
              _dl_check_map_versions: Assertion `needed != NULL' failed!
```

结论变了：**不是"库找不到"就完了，而是 ld.so 在检查版本需求（DT_VERNEED）时
断言炸了**。这段 LD_DEBUG 是 `libmount.so.1` 的依赖列表（libblkid + libselinux +
libc），也就是说它正在给 libmount 做版本核对，`DT_VERNEED` 的指针读出来是 NULL。

磁盘上这几个文件是齐的（`libblkid.so.1` / `libmount.so.1` 都在
`build/n6/chrome-headless-shell-linux64/` 里，宿主机 `readelf -dW libmount.so.1`
显示 `VERNEED 0x68b0 / VERNEEDNUM 3`，正常）。所以问题不在文件本身，而在
**内核把库映射进用户空间后，ld.so 从 `l_info` 里取到的地址不对**：
要么文件页偏移差了一页（老问题 0x1000），要么 `mmap` 文件分支给回的基址和
ld.so 记账的基址不一致。

## 下一步

1. 在 `mmap` 文件分支打一行 `[mm] file=<name> off=<off> va=<va> len=<len>`，
   和 ld.so 的 `trying file=` 对齐，确认 libblkid/libmount 的映射地址；
2. 用 `readelf -lW libmount.so.1` 看它的 `p_offset` 与 `p_vaddr` 是否有 0x1000 差，
   再看内核 `vmm_file_fault` 填页时用的是 `va - 段起点 + p_offset` 还是 `p_offset + (va & 0xfff)`；
3. 如果确认是 off-by-one-page，那 b65/b66 之前的 `mod=?`、`read(fd=14)` 失败、
   以及这次的 VERNEED=NULL 很可能是同一个根因。

## 批次 67：ld.so 其实读不到库文件（ATAPI 偶发 + open 返回 EPERM）

这批的起点是 b66 的 `_dl_check_map_versions` 断言，最后落到了更底一层。

**一、ATAPI 单次失败会毁掉整个启动**
`fs/pakfs.c` 的 `pak_read()` 以前是"一次 `ata_read_sector_slave` 失败就返回 -1"，
于是 `read()` 回 -1 → ld.so 看到 `cannot read file data: Operation not permitted`
→ 立刻 127 退出。跑 `elf cm` 时抓到过这条：

```
/chrome/chrome-headless-shell: error while loading shared libraries:
  /chrome/libnss3.so: cannot read file data: Operation not permitted
```

216MB 的 chrome 目录是一页页从 PIO 盘读的，偶发一次状态位没跟上就全盘皆输。
现在 `pak_read()` 每个扇区最多重试 3 次（重试前先读一次 0 号扇区清错误状态），
真到第三次还失败才认输并打 `[pak] read fail lba=... off=...`。

**二、更常见的死法：open 直接 EPERM**
带上 `LD_DEBUG=libs` 重跑，zygote 子进程最后一行是：

```
find library=libgobject-2.0.so.0 [0]; searching
 search path=/chrome (LD_LIBRARY_PATH)
  trying file=/chrome/
     (no such file)
 ...
/chrome/chrome-headless-shell: error while loading shared libraries:
  libgobject-2.0.so.0: cannot open shared object file: Operation not permitted
```

文件是在的（`build/n6/chrome-headless-shell-linux64/libgobject-2.0.so.0`，
整个目录 61 个文件）。注意 `trying file=/chrome/` 后面**名字没了**，
说明 ld.so 拼路径用的那个字符串在我们这边读回来是断的 —— 要么 `openat`
拿到的是半截路径（内核 copy_path_from_user 的边界），要么 ramfs 的 `/chrome`
节点里这个名字被截断。EPERM 是内核 `openat` 的 -1，不是 ENOENT(-2)。

**三、顺带加的取证**
`mmap` 文件分支现在每个库打一行 `[mm] <name> va=.. off=.. len=..`
（最多 160 行），用来对 ld.so 的 `trying file=` 和内核实际映射地址。

## 下一步

1. `LX_SYS_OPENAT` 里对 `/chrome/` 前缀的打开逐条打 `[op] path flags rc`，
   确认 libgobject 那条的 path 是不是断的、是不是 fd 表满；
2. 查 `copy_path_from_user` 的 buffer 长度和 `ramfs` 名字字段长度
   （`libgobject-2.0.so.0` 22 字节，理论不该断，怀疑是路径缓冲被前一次调用写脏）；
3. 如果 open 能通，再回来看 `_dl_check_map_versions` 那条断言。

## 批次 68：把 ATAPI 重试补到运行期读路径上

b67 的重试只加在 `fs/pakfs.c` 的 `pak_read()`（挂载时读目录条目用），
真正给 ld.so 读 .so 的是 `fs/ramfs.c` 的 `ramfs_node_read_at()` —— 那条路上
**一次 `ata_read_sector_slave` 失败就直接 `RAMFS_ERR_INVAL`**，上层 `read()`
变 -1，ld.so 只会说 `cannot read file data: Operation not permitted`。
这一批抓到的现场是 `/chrome/libasound.so.2` 和 `/chrome/libnss3.so`。

改动：
- 新增 `zh_pak_ata_read()`：单扇区和多扇区读都走它，最多重试 3 次，
  每次重试前读一次 0 号扇区清错误状态；彻底失败打 `[ram] read fail lba=.. nsec=..`；
- 批量读从 **128 扇区**（64KB）缩到 **32 扇区**（16KB）：PIO 下一次要 128 扇区
  的命令更容易超时；
- `openat` 失败的取证原来走 `err()`，只上 VGA、串口里看不见，现在改走串口，
  并且带上 `flags` 和 `usedfds`（fd 表占用）——`file_open` 失败也返回 -1，
  光看 ld.so 那句 "Operation not permitted" 分不清是找不到文件还是 fd 满了。

## 关于 `_dl_check_map_versions` 那条断言

查了 glibc 源码，`assert (needed != NULL)` 的上下文是：

> `struct link_map *needed = find_needed (strtab + ent->vn_file, map);`
> /* If NEEDED is NULL this means a dependency was not found and no stub
>    entry was created. This should never happen. */

也就是说：某个 .so 的版本需求表里写了一个 soname，但 ld.so 的 link_map 链里
**根本没有这个名字的对象**，而且连"缺失占位"都没建。要么是这个库确实没加载成功，
要么是读进来的 `vn_file` 字符串本身就是错的（数据被读坏）。

## 下一步

1. 用 `LD_DEBUG=libs,versions` 再跑几次，抓断言前最后一条
   `checking for version ... in file ...`，就能点名是哪个对象；
2. 若指向某个具体 .so，就把它从 pak 读出的字节和磁盘上的原文件做逐字节比对
   （`[ram]`/`[mm]` 两条路都验），确认是不是多扇区批量读把数据读错。

## 批次 69：三类"数据被顶成 0"的总根因与修法

这一批把 b65 以来"随机踩内存"的怪病逐层剥掉了。回顾症状：`_dl_check_map_versions` 断言、
ld.so TLS 布局 `div #DE`（l_tls_align 读成 0）、`dl-setup_hash` 断言（DT_GNU_HASH 读成 0）、
glibc `stack smashing detected`（TLS 金丝雀比对失败）——共同点都是**某块数据被顶成了 0 或别的内容**。

### 1. mmap/brk 共用 bump 游标（verneed 断言的真根因）
`linux_mmap` 的非 MAP_FIXED 映射与 `brk` 共用低堆 bump 游标，而 ld.so 用 MAP_FIXED 拼库段
不推进游标，于是 bump 发址落进已装好的库段换 PTE、或 brk 增长盖进已发段。
修法：非 FIXED 一律走 `vmm_high_alloc`（2TB 高区独立游标），低 1GB 堆区归 brk 独占。

### 2. 高区 bump 跳过已占用区间
分带后仍有踩踏：ld.so 段 span 远大于第一次 mmap(NULL) 的 len，后续 bump 落进已装好的库段。
修法：`vmm_high_busy_end()`（VMA 相交 + 已存在 PTE 双查 + **file_vmas 双查**），
发址前跳到占用末端，`high_top` 只增不减。

### 3. 读盘丢数据（read fail → 页填 0）
ATA 等待超时太短（2000 次约 4ms），QEMU 宿主 IO 一抖动就 EIO，页被填 0。
修法：`ata_wait_drq` 5 万次 / `ata_wait_ready` 2 万次；ramfs 读 4 次重试 + tick 退避；
整块命令反复失败就拆半递归重读。

### 4. SIGABRT 回溯 + TLS 金丝雀取证
`task_abort_backtrace` 补到信号默认终止分支；`[bt]` 输出补 `fs / fs28 / rbp20 / canary_copies`。
实测：`fs28=0x0000000000000000`——glibc 金丝雀来自 AT_RANDOM（内核给的是 0xA5^i*17 非零图案），
中途归零只能是**TCB 页被顶掉**。实锤了"数据被踩"而不是"F 真写爆了栈"。

### 5. vmm_high_protect 的 2MB 槽不对齐（金丝雀归零的通道之一）
原实现从 `va`（未必 2MB 对齐）起步、拿 `pt[i]` 当 `va+i*4k` 用，但 PTE 页第 i 项对应
**槽基址+i*4k**——不对齐时整页扫偏，把 [va,end) 之外的页也改了 W 位。
mprotect(PROT_READ) 一来，TLS/金丝雀页就被清 W，后续写一撞就出事。
修法：按槽对齐遍历，只动 [va,end) 范围内的页。

### 6. 预拷贝防踩 + 换页取证
`vmm_map_4k` 换掉已存在 PTE 时打 `[repl]`（限量 8 条）；预拷贝目标页已存在就跳过
（先到先得）并打 `[ovl]` 现场。libdl/libpthread 的 [ovl] 确认是 ld.so 同库重复映射（内容一致，无害）。

### 效果
stack smashing 稳定复现 3/3 → 0/1。chrome 第一次跑到**文件 I/O 阶段**
（openat/read/fstat 真实走通），随后死在新拦路虎：**ld.so 内 NULL 解引用**
（`cr2=0x8 err=0x5`，rip=ld.so+0x17e6d，由 chrome+0x2139027 调入）。

## 下一步
- 定位 ld.so+0x17e6d 的 NULL 解引用（大概率 _dl_fixup / dlsym 对象为 NULL）。
- 之后是渲染管线：N6 gate（`--dump-dom` 吐 DOM）仍未达成。

## 批次 71：字段归零的总根因——2MB 槽不对齐的 munmap，与 MAP_FIXED 覆盖语义

### [lk] 现场实锤
task_fault 补了 r10–r15 和 link_map 现场读取。ld.so+0x17e6d 的 NULL 解引用现场：
`[lk] laddr=0x100000000000 name=/chrome/libdl.so.2 strtab=0x0 symtab=0x0`
——libdl.so.2 的 l_info[DT_STRTAB]=l_info[DT_SYMTAB]=0，即 elf_get_dynamic_info
读到的 .dynamic 全是 0。

### 根因一：高区 munmap/protect 的 2MB 槽不对齐
`vmm_high_unmap_pages` / `vmm_high_protect` 原来从 `va`（未必 2MB 对齐）起步遍历，
拿 `pt[i]` 当 `va+i*4k`，但 PTE 页第 i 项对应**槽基址+i*4k**。
后果：`munmap(x, 4096)` 实际拆掉的是**2MB 槽的首页**——别人的 TLS 金丝雀页、
link_map、堆页；被拆的页下次访问被补成**零页**。
金丝雀归零（stack smashing）、l_tls_align=0（div #DE）、DT_GNU_HASH=0（dl-setup_hash
断言）、l_info=0（本次 crash）全是这一条链——且全程无 [repl]（拆页+零页回填不走换 PTE）。
修法：两处遍历都改成按槽对齐、只动 [va,end) 内的页。

### 根因二：预拷贝"跳过已存在页"破坏 MAP_FIXED 语义
b69x 加的 [ovl] keep 把 libdl/libpthread 的**段映射**跳过了，留下的是**整文件视图**
（文件字节 F 放在 VA base+F）的旧内容；而段视图要求 VA base+p_vaddr+(F-p_offset)。
p_offset != p_vaddr 的段整体错位，.dynamic 自然解析出 0。
MAP_FIXED 的 POSIX 语义就是覆盖，防踩靠分配器跳占（b69u/b69x），不能靠跳过。
修法：撤掉 skip，恢复覆盖；换页现场继续由 [repl] 取证。

### 效果
chrome 首次深入 **sandbox/多进程初始化**阶段，崩溃类别从"内存被踩"变成"系统调用缺失"：
- `sandbox/linux/services/thread_helpers.cc:41 Check failed: Operation not permitted (1)`（某 syscall 返 EPERM）
- 子进程 exit_group(127)（helper exec 失败）
- V8 浮点搬运现场的 #GP（疑 unaligned movaps / xsave）

## 下一步
- 点名 thread_helpers.cc:41 对应的 syscall（sched_setaffinity/setpriority/prctl 族），
  给出符合预期的 stub/实现，消掉 EPERM。
- 处理 helper 进程 127 与 #GP；之后是渲染管线与 N6 gate（--dump-dom）。


## 批次 72（b72）：thread_helpers EPERM 一击消掉，浏览器进程首次长时间存活

### 根因：newfstatat 的"目录 fd + 相对路径"直接回 -1（=EPERM）

Chromium 的 `sandbox/linux/services/thread_helpers.cc:41`：

```c
int fstat_ret = fstatat(proc_fd, "self/task/", &task_stat, 0);
PCHECK(0 == fstat_ret);          // ← 这里被打死
CHECK_LE(3UL, task_stat.st_nlink);
return task_stat.st_nlink == 3;
```

我们的 `linux_newfstatat` 里，只要 dirfd 不是 AT_FDCWD 且没带 AT_EMPTY_PATH，
一律 `return (uint64_t)-1` —— 而 Linux ABI 里 syscall 返回 -1 就是 **EPERM**。
于是 SandboxLinux::Warmup() 的 AssertSingleThreaded() 直接 CHECK 崩。

修法：
1. `fstatat(proc_fd, "self/task[/]", ...)` / `/proc/self/task[/]` 合成 stat：
   目录形态、`st_nlink = 3`（"."、".."、当前线程）——正好满足
   `CHECK_LE(3UL, nlink)` 且 `nlink == 3`（单线程判定）。
2. 其它"目录 fd + 相对路径"按 **ENOENT(-2)** 报，绝不再回 -1。

### 错误码语义清理：-1 一律不再当"未知错误"用

Linux ABI 里裸 -1 会被 glibc 翻成 EPERM，所有"缺文件"都变成
`cannot open shared object file: Operation not permitted`，查库缺失全被带偏。
本批统一：缺文件 -2(ENOENT)、坏 fd -9(EBADF)、路径拷贝失败 -14(EFAULT)。

### fstat(伪设备 fd)：不再把 ZH_DEV_* 小整数当指针解引用

`linux_fstat_fd` 的 else 分支把 ZH_FD_DEV 的 node（ZH_DEV_* 小整数）当
`ramfs_node_t*` 解引用，内核自己 #PF。现在伪设备 fd 合成 stat：
/proc 族给目录形态（PROCTASK 的 st_nlink=3），其余给 0100666 字符设备。

### 教训：换页"顺手还旧帧"是错的（回归实验）

试过在 vmm_map_4k 覆盖旧 PTE 时 `phys_release_frame` 还掉旧帧（堵泄漏），
结果立刻回归：pid=1 在 dlopen 时撞 `dl-version.c:204 needed != NULL`、
helper 报 `undefined symbol: XDamageQueryExtension`。整文件视图与段视图
可能共享同一批帧，换段就还帧会把还在别处映射的帧提前归还 → 数据变 0。
**泄漏无害、误还有害** —— 已撤销，恢复只盖 PTE 不还帧。

### 实测（QEMU + VirtualBox 双测通过）

- thread_helpers 的 CHECK 崩溃**消失**；
- pid=1（浏览器主进程）首次长时间存活：拉起 zygote 与整棵进程树（pid 3-21，
  含线程），看门狗 230 秒时仍在跑，比 b71b 的 sandbox 阶段又深了一层；
- 残留：zygote 子进程 exit 127 `undefined symbol: XRRQueryExtension`
  （符号在 libXrandr.so.2 里真实存在，主程序是 BIND_NOW 全量解析，
  pid=1 解析成功）——**每次崩的符号都不一样**（XRR/XDamage 轮换），
  是"新映射元数据被踩"这一类残留问题，留待 b73。

### 发布链

push `abe7b33016`（tree 2010104fa2）→ release v1.0 覆盖（asset 873257749，
22,288,384 字节，SHA256 bf58ab8b…，构建指纹 `7aec615f`）。
Chromium 仍在调试，`--dump-dom` 尚未成功输出 DOM。

## 批次 73（b73）：踩内存总根因定性——内核态抢占 × 共享暂存

**破案链条**：

1. 全部残留"新映射元数据被踩"症状（symtab/versym 读成 0、库名串混染
   "libatk-bridge"→"disablebridge"、符号查找随机轮换失败、堆元数据自踩）都
   指向同一件事：**两个任务的系统调用在共享状态上交错**。
2. 入口证据：`kernel/syscall64_entry.asm` 用 `syscall` 指令、全程无 `cli`，
   系统调用期间 IF=1；`sched_tick`（IRQ0）的量子任务切换不看 CS——
   **内核态（系统调用进行中）照样被时钟换出**。
3. 对症实验：量子切换前插 `if ((r->cs & 3u) != 3u) return;`（内核态不抢占）。
   结果：**踩踏症状全部消失**（零 Inconsistency / 零 CHECK / 零加载失败）——
   根因实锤。但**引入死锁回归**：`linux_poll` 的无限等待是
   `{查 fd → lx_idle_tick() → continue}` 循环，靠 tick 抢占让出 CPU；
   `pit_get_ticks` 是 PIT ISR 递增的软件计数器，cli 区间内不增长。
   结论：**内核态抢占是 load-bearing 的，不能关**。

**b73 修复（还原抢占 + 关中断临界区保护共享状态）**：

- 文件预拷贝暂存 `g_mmap_pre[64KB]`：整段预拷贝循环关中断
  （fill→read→copy 全程原子，杜绝别的任务用同一块暂存）。
- execve 三暂存（image/argv/envp）：整个 `linux_execve` 关中断。
- `kmalloc/kfree`（mm/heap.c）与物理帧分配器（mm/phys.c）：微临界区。
- 磁盘命令会话：`zh_pak_ata_read` 临界区；重试退避从"等 1 个 PIT tick"
  改成端口级 `pause` 空转——**临界区内不能依赖 tick**。
- shell 主循环每轮兜底 `sti`，防临界区漏配对冻结时钟。
- 泄漏式提前 return 不怕：返回用户态的 iretq 帧会把 IF 还原为 1。

**QEMU 实测（b73c）对比**：

| 症状 | 修复前 | b73c |
| --- | --- | --- |
| Inconsistency detected（symtab 被踩） | 每次启动多次 | 0 |
| Check failed / 库名串混染 | 多 | 0 |
| zygote ping 超时 | 有 | 0 |
| symbol lookup error | 大量轮换 | 剩 1 例 |

剩余 1 例：pid=4（fork 出的 chrome 子进程）启动报
`undefined symbol: wcsxfrm, version GLIBC_2.2.5` 后 exit 127。
fork 是目前唯一还没加保护的大共享操作（懒拷贝 COW 页表手术 + 帧引用计数），
下一步 b74 查 fork 路径竞争。

**教训**：
- 单核上"共享暂存 + 可抢占内核"= 必然互踩；治本要么每任务私有暂存，
  要么把"填充→使用"整段做成关中断原子区。
- 关中断区间里一切"等中断"的等待都会死等（PIT tick、sti;hlt），
  退避必须改成纯端口/寄存器轮询。
- 抢占策略实验的回归（poll/futex 死锁）说明：调度行为牵一发动全身，
  修复应落在"保护共享数据"，不要落在"改调度语义"。

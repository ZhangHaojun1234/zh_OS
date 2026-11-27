# Chromium / Edge 级浏览器移植可行性方案

> **2026-11-22 决策更新：** 已放弃“远程 Edge 主线”，改为原生 Chromium 长期路线。
> 本文件保留为可行性评估记录；新的 Gate 计划和第一步见 `docs/Chromium原生路线.md`。
> 远程 Edge PoC 代码与 ISO 保留，但不再继续迭代。

- 项目：zh_OS 1.0（x86_64，freestanding C + NASM）
- 日期：2026-11-21
- 目标：评估在 zh_OS 内实现“像 Edge 一样的完整浏览器”的可行性
- 结论先行：**原生 Chromium/Edge 级移植在当前 zh_OS 上不可行，不是加一个应用，而是补一整套 OS 平台。**
  要真正看到 Edge 能打开的网页，短期唯一现实路径是“宿主机跑 Edge/Chromium + zh_OS 做远程客户端”；
  原生路线只能从 NetSurf/WebKit 这类中间引擎起步，Chromium 只能作为长期预研，不能作为单次交付承诺。

---

## 1. “Chromium 级”到底指什么

Edge 的浏览器内核是 Chromium（Blink + V8），外面再加微软账号、同步、Copilot 等服务。
可移植的是 Chromium 开源部分；Edge 品牌服务是闭源的，不可能在 zh_OS 里 1:1 复刻。

本文把目标拆成三层，避免“完整”一词含糊：

| 层级 | 含义 | 典型能力 | 现实性 |
|---|---|---|---|
| L1 Edge 风格外壳 | 长得像 Edge、交互像 Edge | 标签页、地址栏、前进后退、书签、历史、下载、设置、查找、缩放、右键菜单 | 高，可在现有渲染器上做 |
| L2 现代网页兼容 | 能排版大多数现代网页 | CSS 2.1/3 子集、表格、表单、字体、图片、部分 JS | 中低，需要移植真实引擎 |
| L3 Chromium 级 | 和 Edge 打开同一网页结果基本一致 | Blink 全量 CSS、V8 JS、Skia、WebGL、音视频、Cookie、沙箱、多进程 | 极低，等于把 Chromium 移植到一个新 OS |

用户这次选的是 L3。以下按 L3 评估。

---

## 2. 当前 zh_OS 能力盘点

zh_OS 已经是一个能跑的最小 OS，但离 Chromium 的运行环境还很远。

| 领域 | 现状 | Chromium 需要 | 差距 |
|---|---|---|---|
| CPU / 内存 | x86_64 长模式、4 级页表、物理页帧分配、按需分页/COW 已有雏形 | 64 位大地址空间、TB 级虚拟内存、NUMA 可选、overcommit | 地址空间和物理内存上限小，默认 256MB 级别 |
| 进程 | ring3 ELF、fork/exec/wait、信号、`TASK_MAX=4` | 多进程、多线程、clone、futex、TLS、进程组、作业控制 | 没有 pthread/futex，任务槽只有 4 个 |
| 调度 | 单核时钟抢占、环形轮转 | SMP、优先级、CFS 类调度、CPU 亲和 | 只解析了 MADT，未真正启动 AP |
| 动态链接 | 只支持 `ET_EXEC`，无重定位、无 `.so` | `ET_DYN`、GOT/PLT、符号解析、`dlopen`、TLS | 完全没有动态加载器 |
| 文件系统 | ramfs / ext2 / FAT16，最小 POSIX 风格接口 | 完整 VFS、page cache、`mmap` 文件映射、`/proc`、`/dev`、权限、inotify | 没有通用文件映射和完整 POSIX 语义 |
| 网络 | e1000、IPv4、TCP、A 记录 DNS、TLS 1.2（X25519/P-256 + AES-128-GCM） | BSD socket、IPv6、UDP、TLS 1.3、HTTP/2、HTTP/3、代理、Cookie、WebSocket | 没有 socket API、IPv6、HTTP/2/3，TLS 只覆盖极窄套件 |
| 图形 | 自绘 framebuffer 合成器、窗口、鼠标指针 | Skia/GPU 合成、共享内存 surface、vsync、HiDPI、多窗口 | 没有 GPU 后端、共享 surface、vsync |
| 字体 | 8×16 ASCII 点阵，95 个字形 | FreeType + HarfBuzz + ICU，Unicode/CJK、字体回退、复杂文本 | 没有中文/Unicode，网页中文直接丢字 |
| 浏览器 | 文本 HTML、`<img>` 缩略图、4 张/页、256KB 页面、无 CSS/JS | Blink 全量排版、V8、Cookie、表单、下载、标签页、会话 | 只是“能看文字和缩略图”的阅读器 |
| 安全 | 内核态 GUI，无多进程沙箱 | seccomp/namespace 类沙箱、进程隔离、ASLR、权限 | 没有沙箱和进程隔离 |

关键结论：Chromium 不是“一个大程序”，而是一个 **自带 base 库、进程模型、IPC、图形栈、字体栈、网络栈、沙箱** 的平台。把它塞进当前 zh_OS，等于重做用户态和系统调用层。

---

## 3. Chromium 依赖拆解

### 3.1 Chromium 自身

- `base/`：线程、任务队列、文件、时间、内存、同步原语
- `build/`：GN + Ninja + Clang + Python + sysroot
- `third_party/blink/`：CSS、DOM、HTML、布局、渲染
- `v8/`：JavaScript 引擎
- `skia/`：2D 图形、文字、路径、图片
- `ui/views/`、`ui/aura/`：窗口、控件、事件、合成
- `net/`、`services/network/`：HTTP、DNS、代理、Cookie、TLS
- `mojo/`：多进程 IPC
- `sandbox/`：进程沙箱
- `components/`：书签、历史、下载、会话、同步等
- `content/`：Browser/Renderer 进程模型

### 3.2 第三方依赖

ICU、BoringSSL、FreeType、HarfBuzz、libpng、libjpeg-turbo、libwebp、zlib、SQLite、FFmpeg、ANGLE、Dawn/WebGPU、libevent、abseil、protobuf 等。

### 3.3 构建与运行资源

- 源码树：数 GB；完整构建产物数百 MB 到 1 GB+
- 构建机：建议 16GB+ 内存、100GB+ 磁盘，构建以小时计
- 运行内存：Chromium 单进程也常要数百 MB，多进程轻松 1GB+
- 当前 ISO 约 18.5MB，QEMU 默认 256MB，这组数字本身就不在一个量级

---

## 4. 最小 OS 能力清单（原生 Chromium 的前置条件）

按依赖顺序，至少需要：

### 4.1 进程与线程

- `clone` / `pthread_create` / `pthread_join`
- `futex`（wait/wake）、condvar、mutex、rwlock
- 每线程 TLS、`errno`、栈保护
- 进程组、会话、`waitpid`、作业控制
- `TASK_MAX` 从 4 提到数百，支持进程/线程两类任务

### 4.2 内存

- `mmap` / `munmap` / `mprotect` / `madvise`
- 文件映射、匿名共享映射、`memfd`
- `brk` 与堆扩展
- 页缓存、写时复制、按需分页的完整语义
- 64 位地址空间，至少支持数 GB 虚拟内存

### 4.3 动态链接

- ELF `ET_DYN`、`PT_DYNAMIC`、`R_X86_64_RELATIVE/GLOB_DAT/JUMP_SLOT`
- `ld.so` 类加载器、符号版本、`dlopen/dlsym`
- TLS 初始化、构造函数/析构函数
- `RPATH/RUNPATH`、库搜索路径

### 4.4 文件与 IPC

- POSIX `open/read/write/close/stat/seek/dup/fcntl`
- `pipe`、`socketpair`、Unix domain socket
- 共享内存、`shm_open` 或 `memfd`
- `/proc/self/maps`、`/dev/urandom`、`/tmp`
- 文件锁、目录遍历、权限位

### 4.5 网络

- BSD socket API：`socket/connect/bind/listen/accept/send/recv`
- IPv4 + IPv6、TCP/UDP、非阻塞 IO、`poll/epoll` 或 `select`
- DNS A/AAAA、缓存、超时、重试
- TLS 1.3（BoringSSL 需要）、证书链验证、SNI、ALPN
- HTTP/1.1、HTTP/2、代理、Cookie、重定向、压缩（gzip/br）

### 4.6 图形、字体、输入

- Skia 需要的 2D 后端：CPU 位图或 GPU（GL/Vulkan）
- 共享内存 surface、窗口 resize、vsync、帧提交
- 鼠标/键盘事件、滚轮、快捷键、剪贴板、拖放
- FreeType + HarfBuzz + ICU：Unicode、CJK、阿拉伯/印度复杂文本
- IME（中文输入）

### 4.7 安全与多媒体

- 多进程渲染、IPC 权限校验
- 沙箱（seccomp 类系统调用过滤、namespace 类隔离）
- 音频输出（PCM/ALSA 类接口）
- 视频解码（FFmpeg）与硬件/软件合成

---

## 5. 路线对比

| 路线 | 网页兼容性 | 工作量 | 关键依赖 | 是否原生 | 结论 |
|---|---|---|---|---|---|
| A. 原生 Chromium 移植 | 最高，等同 Edge | 极高，按年计 | 上面整套 OS 能力 + Chromium 源码 | 是 | 当前不现实，只能长期预研 |
| B. WebKitGTK 移植 | 高，现代网页较好 | 很高 | GTK/GLib/Cairo/Pango/HarfBuzz/JSC | 是 | 中期可行，但不是 Edge |
| C. NetSurf / Dillo 移植 | 低到中，CSS 2.1，基本无 JS | 中 | libcss/libdom/libhubbub/字体 | 是 | 可做过渡，不能算完整浏览器 |
| D. 远程 Edge 渲染 | 等同宿主 Edge | 中 | 宿主 Chromium/Edge + VNC/RFB + 网络 | 否（依赖宿主） | 短期唯一能“真打开 Edge 网页”的方案 |
| E. Edge 风格外壳 + 现有引擎 | 低（仍是文字/缩略图） | 低到中 | 现有 desktop/browser | 是 | UI 完整，网页不完整 |

### 5.1 原生 Chromium 的现实门槛

即使只做 **headless content_shell**（无界面、只加载网页），也要先有：

1. pthread/futex + 多进程
2. 动态 ELF + libc++ 运行库
3. `mmap` 文件映射 + 共享内存
4. socket + TLS 1.3 + HTTP/1.1
5. ICU/字体（headless 也要文本布局）
6. Skia（即使不显示，也要排版测量）

这六项没有一项是“加个驱动”能解决的。Chromium 的 `base` 和 `net` 单元测试能在这套 ABI 上跑通，才算摸到门槛；在此之前导入 Chromium 源码只会得到几万个编译错误。

### 5.2 远程 Edge 的边界

- 宿主侧：Windows 上跑 Edge，或 WSL/Linux 里跑 Chromium + Xvfb + x11vnc。
- zh_OS 侧：实现 RFB/VNC 客户端，显示远端 framebuffer，转发键鼠。
- 优点：网页兼容性直接等于宿主 Edge，不需要 Blink/V8/Skia 移植。
- 缺点：不是原生；依赖宿主在线；画面/音频有延迟；剪贴板、文件上传下载、打印、扩展都要额外协议；隐私上网页流量经过宿主。
- 适用：想最快在 zh_OS 窗口里看到真正 Edge 能打开的网页，且能接受“远程浏览器”的定位。

---

## 6. 推荐路径

### 6.1 如果目标是“真正的 Edge 网页兼容”

推荐 **D（远程 Edge）先做 PoC**，同时把 A 作为长期预研，不要直接开始 Chromium 源码移植。

PoC 验收：

1. 宿主机 WSL 启动 Chromium（headless 或 Xvfb），暴露 VNC/RFB。
2. zh_OS 浏览器窗口连接 VNC，显示 1280×720 画面。
3. 键鼠事件转发，能输入地址、点击链接、滚动页面。
4. 打开 `https://www.bing.com/`、GitHub、B 站等页面，画面与宿主 Edge 一致。
5. 断线重连、窗口缩放、基本剪贴板。

这一条能在现有 e1000 + TCP + framebuffer 基础上做，工作量远小于 Chromium 原生移植；但它不是“zh_OS 自带 Chromium”。

### 6.2 如果坚持原生、且能接受“不是 Edge 内核”

推荐 **C（NetSurf）→ B（WebKitGTK）** 的分阶段路线：

- 先补字体（FreeType/HarfBuzz/ICU）和 POSIX 文件/网络层；
- 移植 NetSurf 的 libcss/libdom/libhubbub，得到 CSS 2.1 级别的真实排版；
- 再评估 WebKitGTK：它自带 JavaScriptCore，网页兼容性比 NetSurf 高一个量级，但依赖 GTK/GLib/Cairo/Pango，仍然是巨大工程；
- 无论哪条，都不等于 Edge：Edge 的 Blink/V8 行为、扩展、同步、Copilot 无法复刻。

### 6.3 如果目标是“Edge 的交互体验”

先做 **E（Edge 风格外壳）**：标签页、地址栏/搜索、前进后退、书签、历史、下载、设置、查找、缩放、右键菜单、会话恢复、隐私窗口。渲染器可以先保持现有文字+图片，后续再接 NetSurf/WebKit。这个方向能在较短时间内让 zh_OS 的浏览器“像个现代浏览器”，但绝不能对外宣称网页兼容。

---

## 7. 原生 Chromium 的分阶段门槛

如果未来仍要尝试 A，建议按 Gate 推进，任何 Gate 不通过就不导入 Chromium 主源码：

| Gate | 验收 | 不通过的含义 |
|---|---|---|
| G0 | 8 个以上用户进程 + pthread/futex + 动态 ELF + `dlopen` | 连 Chromium base 都编不出来 |
| G1 | `mmap` 文件映射、共享内存、page cache、`/proc/self/maps` | Skia/字体/网络缓冲区无法工作 |
| G2 | socket + TLS 1.3 + HTTP/1.1 在 zh_OS 内跑通，能取 `https://example.com` | Chromium net 栈无法启动 |
| G3 | Chromium `base_unittests` / `net_unittests` 的子集在 zh_OS 上通过 | 平台 ABI 不成立 |
| G4 | headless `content_shell` 加载网页并输出标题/DOM | 引擎能跑，但还没有 UI |
| G5 | Skia + Views/Aura 窗口 + 键鼠 + 标签页 | 才算“浏览器”，仍不是 Edge 服务 |

现实预期：G0-G2 本身就是多个大版本；G3 以后需要专门团队和持续构建农场。以个人项目节奏，这不是“下一版功能”，而是长期路线。

---

## 8. 风险清单

- **架构风险**：当前 GUI 和浏览器在内核态，Chromium 需要强进程隔离；继续在内核态塞引擎会放大崩溃半径。
- **资源风险**：Chromium 源码/构建/运行体积与当前 18.5MB ISO、256MB 内存不在一个量级。
- **性能风险**：QEMU TCG 下 Chromium 启动可能以分钟计；VirtualBox 也不适合作为开发反馈环。
- **字体风险**：没有 Unicode/CJK 字体和 HarfBuzz，网页中文、复杂排版直接不可用；字体授权也要处理。
- **网络风险**：TLS 1.2 窄套件、无 HTTP/2/3、无 IPv6、无证书校验，现代站点会大量失败。
- **安全风险**：无沙箱、无进程隔离，直接跑 Chromium 等于把攻击面放进内核旁边。
- **法律/品牌风险**：Chromium 开源许可可移植；Edge 名称、图标、微软账号/同步/Copilot 是微软资产，不能打包进第三方 OS。

---

## 9. 验收测试集（任何路线都适用）

至少准备 10 个固定 URL，覆盖：

1. `https://example.com/`：基础 HTML
2. `https://www.bing.com/`：HTTPS + 图片 + 现代前端
3. `https://en.wikipedia.org/`：长文、表格、图片
4. `https://github.com/`：代码页、登录态、Cookie
5. 一个 CSS 重的页面（如 Bootstrap 示例）
6. 一个 JS 重的页面（如 React/Vue 示例）
7. 一个中文页面（验证字体/编码）
8. 一个表单/登录页（验证输入、Cookie、POST）
9. 一个视频页（验证编解码/音频）
10. 一个下载链接（验证文件落盘）

指标：能否打开、首屏时间、内存峰值、崩溃次数、中文显示、图片显示、键盘输入、滚动/缩放。

---

## 10. 最终建议

1. **不要把“原生 Chromium 移植”当作下一版功能。** 当前 zh_OS 缺的是平台，不是浏览器控件。
2. **想尽快得到真正的 Edge 网页兼容：先做远程 Edge PoC（D）。** 这是唯一能在短期看到“Edge 能打开的页面，zh_OS 也能看”的路线。
3. **想保持原生：先做字体/POSIX/网络底座，再上 NetSurf；WebKit 作为中期目标，Chromium 只在 G0-G3 通过后再谈。**
4. **想先改善体验：做 Edge 风格外壳（E），但文案必须写明“网页兼容有限”，不能把它叫完整浏览器。**
5. 如果确认走 D，我建议下一份交付物是《远程 Edge PoC 设计》：RFB 协议子集、帧编码、键鼠映射、宿主服务、性能预算；如果确认走 C，则下一份是《NetSurf 依赖裁剪与移植顺序》。

---

## 11. 一句话回答“能不能做成 Edge 一样”

- **在 zh_OS 内核里原生做成 Edge 一样：不能，至少不是这个项目当前阶段能交付的。**
- **在 zh_OS 窗口里用上 Edge 的网页兼容性：可以，走远程 Edge，但不是原生。**
- **在 zh_OS 里做一个 Edge 风格、网页兼容有限的浏览器：可以，先做外壳 + NetSurf/现有引擎。**

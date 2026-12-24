# OSuperBeauty

**队伍名称**：超级美少女队  
**学校名称**：中国人民解放军国防科技大学  
**队伍成员**：陈浩男、张朔瑜、张佳安琪  
**指导教师**：文艳军

OSuperBeauty 是一个面向 **RISC-V 64** 与 **LoongArch 64** 双架构的宏内核操作系统，参加 2026 年全国大学生计算机系统能力大赛操作系统设计赛（中西部与华南区域赛-内核实现赛道）。项目以 xv6 / SpringOS 生态的开源工作为基础，针对真实 Linux 用户态程序（glibc、musl、busybox、LTP、lmbench、iozone、iperf、netperf、cyclictest、libc-bench）完成了系统调用兼容、内存管理、进程/线程、文件系统、回环网络与 QEMU TCG 性能优化。

当前最终提交代码版本：**v22-c5p1**（GitLab main `7ae8b5e`，2026-12-24；本地 `main` 分支指针 `ee94160` 为旧指针，不要误用）。本地仓库当前检出分支为 `v2306-217-2715`（HEAD=`7ae8b5e`）；交付文档的 md/docx/pdf 为本地工作树版本，文档更新不改变平台提交的代码版本。

## 正式交付材料

| 材料 | 文件 |
|---|---|
| 设计文档 | [`docs/OSuperBeauty_设计文档_v2.pdf`](docs/OSuperBeauty_设计文档_v2.pdf) / [`.docx`](docs/OSuperBeauty_设计文档_v2.docx) / [`.md`](docs/OSuperBeauty_设计文档_v2.md) |
| 软件工程规范与代码注释说明 | [`docs/OSuperBeauty_软件工程规范与代码注释说明_v2.pdf`](docs/OSuperBeauty_软件工程规范与代码注释说明_v2.pdf) / [`.docx`](docs/OSuperBeauty_软件工程规范与代码注释说明_v2.docx) / [`.md`](docs/OSuperBeauty_软件工程规范与代码注释说明_v2.md) |
| AI 工具使用说明 | [`docs/OSuperBeauty_AI工具使用说明_v2.pdf`](docs/OSuperBeauty_AI工具使用说明_v2.pdf) / [`.docx`](docs/OSuperBeauty_AI工具使用说明_v2.docx) / [`.md`](docs/OSuperBeauty_AI工具使用说明_v2.md) |
| 评测记录 | [`docs/评测记录.md`](docs/评测记录.md) |

## 演示视频

> 演示视频：待上传并补充百度网盘分享链接（当前未提供链接）。

历史材料（初赛及 v2318 历史版）：[`pre.pptx`](pre.pptx)、[`OSuperBeauty_开发总结报告.md`](OSuperBeauty_开发总结报告.md)、[`docs/OSuperBeauty_设计文档_v2318.md`](docs/OSuperBeauty_设计文档_v2318.md)。旧版 `*_v2318.*`、`docs/02_*.md`、`docs/03_*.md` 保留为历史记录，不作为最终交付口径。

## 项目简介

- **双架构支持**：RISC-V 64（Sv39 分页）与 LoongArch 64（QEMU virt 平台）；通用子系统单份源码，架构差异集中在启动、陷入、页表位定义、中断控制器与设备驱动边界。
- **Linux ABI 兼容**：241 个唯一系统调用号（分派表含 242 个初始化项），负 errno、`*at` 家族、statx、prlimit、SysV IPC、信号/futex/线程组、共享 fd 表、ptrace 与作业控制。
- **内存管理**：伙伴分配器、COW fork、懒分配、fault-around、动态 VMA 表、共享零页读、用户指针检查、按架构区分的 TLB/ASID 策略与 LoongArch huge-TLB。
- **进程、线程与调度**：512 项进程表、fork/clone/execve/exit/wait 全家族、线程组、O(1) 位图调度器、RT/CFS 调度、按需保存的 FP/FCC 上下文、信号帧与 futex。
- **文件系统与 IPC**：薄 VFS、ext4（lwext4）、ramfs、procfs/devfs、pipe、eventfd/timerfd/signalfd、epoll、memfd、loop 设备、bind 挂载；256 KiB 管道、1 MiB socket 环、socket 接收侧 COW 零拷贝与 pipe zero-copy。
- **网络与设备**：回环 TCP/UDP/AF_UNIX 与 poll 边沿唤醒；UART、virtio-blk（MMIO 与 PCI）、PLIC/EXTIOI/APIC 中断控制器。
- **稳定性与性能**：非 KPTI 单页表、CSR 访问削减与中断镜像、Sstc 定时器、LA ASID/huge-TLB、写穿透与 orphan 丢弃、QEMU TCG 成本模型驱动的批量拷贝/页表/调度优化、LTO 与热点汇编快路径。

## 评测结果

- **官方自动评测平台最终成绩**（2026-12-24 12:39:00 提交，12:40:29 至 13:20:15 评测）：
  - 结果：**Accpted**
  - 总分：**2794.12609742246**
  - nonLTP：**1794.1261**；LTP raw：**20193**（glibc 10151，musl 10042），LTP 折算 **1000**
  - 固定通过型：**2094**（basic 408、busybox 216、libctest 434、lua 36、LTP 1000）
  - 六族性能分：lmbench **272.6536**、libcbench **149.8807**、iozone **158.8901**、iperf **47.4396**、netperf **39.5528**、cyclictest **31.7094**
  - 排名（动态快照）：2026-12-24 14:10:46 快照曾为真实 rank 2 / 官方 rank 3（有效第一“做啥都队”2794.8373，差距 0.7112）；2026-12-24 21:33:11 快照为真实 rank 6 / 官方 rank 7（有效第一“我的内核青春恋爱物语果然有问题”2798.7906，差距 4.6645）；榜单持续更新，以平台最新快照为准，本文成绩以 2794.12609742246 为准。
- **组内Intel i5-12400 with shift=1 预验证（7ae8b5e）**：总分 **2793.9607**（性能 699.9607 + 固定 2094），23/23 组通过，panic/kerneltrap/deadline=0，LTP raw 20193，busybox 54×4，wall 1314 s。
- 历史记录（非平台最终成绩）：v2318/`1508012` 本地开发工作站 2771.08；N62 `3d0d780` 平台 2768.2949；更早平台 2740.0622、2689.x 等仅作为历史版本记录，详见 [`docs/评测记录.md`](docs/评测记录.md)。

## 构建与运行

### Docker 编译环境（与官方评测一致）

仓库根目录的 [`Dockerfile`](Dockerfile) 使用官方评测镜像 `zhouzhouyi/os-contest:20260510`（RISC-V `riscv64-linux-gnu-gcc` 13.3.0、LoongArch `loongarch64-linux-gnu-gcc` 13.2.0、QEMU 10.0.2）：

```bash
docker build -t osuperbeauty-build .
docker run --rm osuperbeauty-build
```

或直接挂载源码编译：

```bash
docker run --rm -v "$(pwd)":/w -w /w --entrypoint sh \
  zhouzhouyi/os-contest:20260510 -c 'make all -j12'
```

### 本地编译

```bash
# 使用官方镜像中的交叉工具链（推荐）
docker run --rm -v "$(pwd)":/w -w /w zhouzhouyi/os-contest:20260510 \
  make all -j12

# 若本机已安装 riscv64-linux-gnu-gcc 13.3 / loongarch64-linux-gnu-gcc 13.2
make kernel-rv -j$(nproc)
make kernel-la -j$(nproc)
```

编译产物为 ELF 格式的 `kernel-rv` 与 `kernel-la`。提交评测时只提交源码，由官方 harness 在容器内执行 `make all`。

### 运行（QEMU）

```bash
# RISC-V
qemu-system-riscv64 -machine virt -bios default -kernel kernel-rv \
  -m 1G -smp 1 -nographic \
  -drive file=sdcard-rv.img,if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot

# LoongArch（使用官方镜像内 QEMU 10.0.2）
qemu-system-loongarch64 -machine virt -kernel kernel-la \
  -m 1G -smp 1 -nographic \
  -drive file=sdcard-la.img,if=none,format=raw,id=x0 \
  -device virtio-blk-pci,drive=x0 -no-reboot \
  -device virtio-net-pci,netdev=net0 -netdev user,id=net0 -rtc base=utc
```

### Makefile 目标速查

| 目标 | 说明 |
|---|---|
| `make all` | 编译 RISC-V 与 LoongArch 两个内核 |
| `make kernel-rv` | 编译 RISC-V 内核 |
| `make kernel-la` | 编译 LoongArch 内核 |
| `make qemu` / `make qemu-la` | 编译并在 QEMU 中运行 |
| `make qemu-gdb` / `make qemu-gdb-la` | 编译并启动 QEMU GDB 调试 |
| `make test` / `make test-la` | 本地官方 harness 评测（需要测试数据与 autotest 路径） |
| `make clean` | 清理对象文件、镜像与反汇编产物 |
| `make clean-test` | 清理评测产生的 `sdcard-*.img` |

## 目录结构

| 路径 | 内容 |
|---|---|
| `boot/` | 双架构入口、`start()`、`main()` 与嵌入的 initcode |
| `kernel/proc/` | 进程/线程、调度、信号、exec、FP 上下文 |
| `kernel/mm/` | 伙伴分配、页表、COW、缺页、用户拷贝、LA huge-TLB |
| `kernel/trap/` | 陷入/返回、时钟、中断、TLB refill |
| `kernel/syscall/` | 系统调用分派与按域实现 |
| `kernel/fs/` | VFS、ext4（lwext4）、ramfs、pipe、event、块/页缓存 |
| `kernel/net/` | 回环 TCP/UDP/AF_UNIX socket |
| `kernel/lock/`、`kernel/drive/`、`kernel/util/` | 锁、设备驱动、字符串/打印等基础设施 |
| `include/` | 公共类型、结构体、函数原型与架构差异定义 |
| `user/`、`tools/` | 评测初始化与辅助脚本 |
| `docs/` | 区域赛正式交付文档与评测记录 |
| `mydocs/` | 开发过程文档与历史实验记录 |

## 第三方组件与开源合规

本项目参考/复用了以下开源项目和往届参赛作品，详细来源、许可证、代码位置与修改说明见 [`NOTICE.md`](NOTICE.md)、设计文档第 1.6 节及源文件头部注释：

- **xv6-riscv**（MIT）：进程表、sleep/wakeup、自旋锁、trapframe、trampoline 骨架
- **xv6-loongarch-exp**：LoongArch 入口、DMW、页表与中断初始化参考
- **SpringOS**（2025 参赛作品）：模块化内核架构与部分实现基础
- **cabbageOS**（2024 参赛作品）：VFS 抽象与 ext4 集成思路参考
- **xv6-vf2**：VisionFive2 启动与 PLIC 布局参考
- **network-for-xv6-riscv**：socket 结构与缓冲区思路参考
- **lwext4**：ext4 读写、目录索引与块缓存实现（文件头保留原始声明）

### 许可证

- 本仓库整体按 **GPL-2.0** 分发，完整文本见 [`LICENSE-GPL-2.0`](LICENSE-GPL-2.0)。
- [`LICENSE`](LICENSE) 保留 xv6-riscv 的 MIT 许可文本，用于 xv6 衍生部分。
- 各第三方文件头中的版权与许可证声明继续有效。

## AI 工具使用

AI 工具仅用于研发辅助（代码走读、故障定位、实验数据整理、文档审校与交付检查），**不参与内核运行时**。实际使用的工具名称与版本（OpenAI Codex CLI v0.169.0、Aider v0.86.2、OpenCode v2.2.7 等）、使用环节、主要提示词及人工验证流程见 [`docs/OSuperBeauty_AI工具使用说明_v2.md`](docs/OSuperBeauty_AI工具使用说明_v2.md)。

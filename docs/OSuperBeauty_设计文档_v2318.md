# 摘要

OSuperBeauty 是一个面向 RISC-V 64 与 LoongArch 64 两种指令集架构的宏内核操作系统，以 xv6 的教学内核为起点，在进程模型、虚拟内存、文件系统、系统调用兼容性与双架构硬件抽象五个方向进行了系统性重构。当前版本在内核侧实现了约 240 个 Linux 系统调用编号、Sv39 与 LoongArch 三级页表、伙伴分配器与写时复制、VFS 之上的 ext4 与内存文件系统、完整的信号与 futex 机制、回环 socket 协议层，以及一套能够同时运行在 QEMU virt、VisionFive2 与龙芯 2K1000 上的启动与陷入路径。

本文档按照"总体架构—硬件抽象—内存—进程—文件系统—系统调用—进程间通信—并发—稳定性与性能"的逻辑展开。每一章先说明设计目标与约束，再给出关键数据结构、核心流程与实现取舍，最后用隔离 A/B 数据或评测结果说明该设计在实际运行中的表现。文档中的代码、常量与行为均取自当前仓库源码，评测数据取自本机官方评测环境的完整运行日志。

截至 2026 年 12 月（main v2318，提交 `1508012`），本内核在官方评测中稳定通过全部 23 个测试组，panic、kerneltrap、deadline、KALLOC 失败与退出码 127 均为 0，LTP 折算满分 1000。固定通过型得分为 2094（basic 408、busybox 216、libctest 434、lua 36、LTP 1000）。平台官方评测最佳成绩为 2740.0622（2026-12-20 02:25:01 提交）；本地官方 harness 的 v2318 全量成绩为 2771.08（23/23，wall 3051 s），同代码在 111 Docker 环境为 2806.76（wall 1299 s），WSL 环境为 2806.24，i9 裸机为 2800.03。分差主要来自宿主调度与 QEMU TCG 速度差异，通过型分数不随宿主变化。

**关键词**：宏内核；双架构；RISC-V；LoongArch；Linux 系统调用兼容；写时复制；虚拟文件系统

# 第 1 章 概述

## 1.1 项目背景与定位

本内核是 2026 年全国大学生计算机系统能力大赛操作系统设计赛（内核赛道）的参赛作品。比赛要求同一份内核源码在 RISC-V 64 与 LoongArch 64 两个平台上，通过功能测试、libc 兼容性测试与性能基准。与通用操作系统不同，参赛内核必须在有限的开发周期内同时满足三个目标：Linux 用户态二进制可以直接运行、异常路径足够健壮、基准测试的关键路径足够短。

项目以 xv6-riscv 为基础框架，参考 xv6-loongarch-exp 的龙芯移植、cabbageOS 的 VFS 与 ext4 集成、xv6-vf2 的 VisionFive2 启动方式、network-for-xv6-riscv 的 socket 结构，以及 lwext4 轻量级 ext4 实现。在这些开源工作之上，本内核保留了 xv6 的简洁骨架（静态进程表、每进程内核栈、sleep/wakeup、自旋锁与睡眠锁），同时替换或新增了大量子系统，使其能够承载 glibc 与 musl 两套 C 库、LTP 测试集以及 lmbench、iozone、iperf、netperf、cyclictest、libc-bench 等基准。

设计定位可以概括为三点：

- **兼容优先**：系统调用语义、结构体布局、错误码与信号行为以 Linux 为参照，优先保证用户态程序"能跑对"，再讨论性能。
- **双架构同源**：通用子系统只写一份代码，架构差异收敛在启动、陷入、页表位定义与设备驱动四个边界内。
- **可测量的性能**：任何优化都必须能通过隔离 A/B 实验量化，并且不得改变被测程序的行为或测试环境。

## 1.2 设计目标与总体架构

本内核采用宏内核结构：全部子系统运行在同一特权级、共享同一内核地址空间，用户程序通过系统调用进入内核。图 1-1 给出总体分层。

FIG: figs/fig-arch.png | 图 1-1 OSuperBeauty 总体架构

自下而上分为四层：

1. **硬件层**：CPU、物理内存、virtio-blk、UART 与 PCI/MMIO。RISC-V 侧使用 QEMU virt 的 MMIO 布局；LoongArch 侧使用 LS7A 芯片组的 PCI 配置空间与扩展 I/O 中断控制器。
2. **硬件抽象层**：启动入口、陷入向量、页表格式、中断控制器、定时器与块设备驱动。该层是两架构唯一大量使用条件编译的部分。
3. **内核子系统层**：进程与线程、内存管理、文件系统、网络与 IPC、时钟与调度。它们通过 `include/` 中的接口互相调用，不直接依赖具体架构。
4. **系统调用接口层**：以 `a7` 为调用号、`a0–a5` 为参数、`a0` 为返回值，错误以负 errno 表示。用户程序之上是 busybox、LTP、libc-test、lmbench 等测试负载。

一个贯穿全局的设计选择是**非 KPTI 的单一页表**。RISC-V 侧在每个用户页表的 root[2] 与 root[3] 共享内核直映子树和设备别名窗口，LoongArch 侧则依赖 DMW 全局直映窗口。其结果是：陷入与返回不需要写 `satp`/`PGDL`，也不需要为切换页表而刷新 TLB；内核栈、内核代码与设备寄存器在任何用户地址空间下都可访问。代价是用户虚拟地址空间必须为内核窗口让路，`uva_shadowed()` 在 mmap、exec 与 brk 中统一拒绝这些区间。

## 1.3 代码组织与构建

FIG: figs/fig-modules.png | 图 1-2 源码模块组织

内核源码按职责划分目录，通用代码与架构代码通过文件名后缀区分：

- `boot/`：两套入口汇编、`start()`、`main()` 与内嵌的 `initcode`。
- `kernel/proc/`：进程表、生命周期、调度、信号、exec。
- `kernel/mm/`：伙伴分配器、`kalloc`、页表与用户拷贝。
- `kernel/trap/`：陷入/返回、时钟、中断、TLB refill。
- `kernel/syscall/`：分派表与按域拆分的实现文件。
- `kernel/fs/`：VFS、lwext4、ramfs、pipe、event 对象、文件与 inode。
- `kernel/net/`：回环 socket。
- `kernel/lock/`、`kernel/drive/`、`kernel/util/`：同步原语、设备驱动与字符串/打印等基础设施。

Makefile 先用通配符收集 `kernel/**/*.c`，再过滤掉 `*/rv/*`、`*/la/*` 与 `*_la_legacy.c`，得到通用源码集合；随后分别追加架构目录。构建目标如下：

TABLE: 表 1-1 主要构建目标
| 目标 | 说明 |
| `make kernel-rv` | 使用 riscv64-linux-gnu-gcc 13.3 编译 RISC-V 内核 |
| `make kernel-la` | 使用 loongarch64-linux-gnu-gcc 13.2 编译 LoongArch 内核 |
| `make qemu` / `make qemu-la` | 编译并在 QEMU 中运行（RV 为 virt + virtio-mmio，LA 为 virt + virtio-PCI） |
| `make test` / `make test-la` | 在官方 grader 容器中完成编译、运行与评分 |
| `make clean` | 清理对象文件、镜像与反汇编产物 |

编译基线为 `-O2 -fno-strict-aliasing -fomit-frame-pointer -ggdb -gdwarf-2`，并配合 `-ffreestanding`、`-fno-builtin`、`-fno-stack-protector` 与 RV 的 `-mcmodel=medany`。v21.48 起，`-O2` 在 copyin/copyout、walk/mappages、socket 环拷贝与 trap 分发上带来 6% 至 24% 的隔离收益。整个 `kernel/syscall/*.c` 保持 `-O1` 例外：在 LoongArch 与 RISC-V 上，`-O2` 均曾使 syscall 分发误编译，LTP `statx03` 在 `syscall()+0x54/+0x3a` 触发 kerneltrap。热点路径以白名单方式开启 `-O3`：RISC-V 为 `vm.c`、`kalloc.c`、`buddy.c`、`socket.c`、`ramfs.c`、`string.c`、`futex.c`；LoongArch 为 `string.c`、`socket.c`、`ramfs.c`。RISC-V 还必须保留 `-mno-relax`，去掉后会破坏早期启动/exec 布局并出现 `panic: init exiting`。全局或扩展 `-O3`、syscall 层 `-O2`、LTO、`-finline-functions`、PGO 与 `-mno-relax` 均已通过全量实验否决。交叉编译器版本由官方评测镜像固定。

## 1.4 模块完成情况

各模块的完成情况汇总于表 1-2。若以测试覆盖衡量，当前版本的关键指标如下：

TABLE: 表 1-2 模块完成情况
| 模块 | 完成情况 |
| 启动与硬件抽象 | 双架构独立入口；RV 经 OpenSBI、LA 直接引导；PLIC/APIC/EXTIOI、SBI 定时器/CSR 定时器、UART、virtio-blk（MMIO 与 PCI） |
| 内存管理 | 伙伴分配器、页引用计数、Sv39/LA 三级页表、懒分配、fault-around、COW、VMA、用户指针检查、TLB 刷新策略 |
| 进程与线程 | 512 项进程表、fork/clone/execve/exit/wait 全家族、线程组与共享 fd 表、RT/CFS 调度、作业控制、ptrace 停 |
| 信号与同步 | 64 路信号、用户处理器、siginfo/ucontext、sigreturn、sigsuspend、sigtimedwait、futex 等待/唤醒/requeue、robust list |
| 文件系统 | VFS 抽象、ext4（lwext4）、ramfs、procfs、devfs、loop 设备、memfd、pipe、页/块缓存、挂载与 bind |
| 系统调用兼容 | 241 个编号分派、负 errno、*at 家族、statx、prlimit、SysV IPC、事件对象与扩展桩 |
| 网络与 IPC | 回环 TCP / UDP / AF_UNIX、epoll / eventfd / timerfd / signalfd、poll / select / pselect6 / ppoll |
| 稳定性与性能 | 23/23 组通过、LTP 1000、缺页看门狗、资源上限、锁序约束；11 项可测量的性能优化 |


- 官方评测 23 个测试组全部通过，包括 basic、busybox、libctest、libcbench、lua 与 LTP。
- 基准方面覆盖 lmbench（glibc/musl）、iozone、iperf、netperf 与 cyclictest。
- LTP 在 RV/LA、glibc/musl 四个组合上的原始通过数均超过折算满分所需阈值，最终折算 1000 分。
- libc-test 的 musl 组合实现全量通过；glibc 组合除少数依赖完整 VFS 语义的用例之外均通过。
- panic、kerneltrap、deadline、编译错误与退出码 127 在最近的全量运行中均为 0。

## 1.5 分工与贡献

本队由三名成员组成，工作按子系统划分，联调与评测全员参与。

TABLE: 表 1-3 工作分工
| 成员 | 主要工作 |
| 陈浩男 | 总体架构、启动与陷入、内存管理、调度器、性能优化与评测编排 |
| 张朔瑜 | 文件系统与 VFS、ext4/ramfs、管道与 event 对象、网络与 IPC |
| 张佳安琪 | 系统调用兼容、信号与线程、libc/LTP 适配、测试复现与文档整理 |

## 1.6 参考项目、第三方组件与开源说明

本内核在以下开源项目与往届参赛作品的基础上开发。所有复用与参考均在本设计文档、`README.md` 与仓库根目录 `NOTICE.md` 中列明；涉及第三方代码的文件在源码头保留原始版权与许可证声明，本队修改部分以注释标明。完整许可证文本见仓库 `LICENSE-GPL-2.0`（GPL-2.0）、`LICENSE`（xv6-riscv MIT）及上游仓库。

TABLE: 表 1-4 参考项目、许可证与改进
| 来源 | 许可证/性质 | 复用内容 | 本队改进 |
| xv6-riscv | MIT | 进程表、sleep/wakeup、自旋锁、trapframe、trampoline 骨架 | 改为非 KPTI 单页表；内核栈改直映地址；调度器改位图；扩展 fork/clone/信号/futex |
| xv6-loongarch-exp | 开源（许可见上游仓库） | LoongArch 入口、DMW、页表与中断初始化 | 重写陷入/返回与定时器；加入 TLB refill；统一 VFS 与系统调用层 |
| SpringOS | 2025 参赛作品（许可见上游仓库） | 模块化内核架构与部分实现 | 在其基础上进行测试集优化、双架构统一、VMA/页表/调度与文件系统重构 |
| cabbageOS | 2024 参赛作品（许可见上游仓库） | VFS 抽象、ext4 集成思路 | 重写 inode/file 操作表；加入 dcache、bind 挂载、ramfs 与 procfs |
| xv6-vf2 | 开源（许可见上游仓库） | VisionFive2 启动与 PLIC 布局 | 保留为编译期平台分支，与 QEMU virt 共用主体代码 |
| network-for-xv6-riscv | 开源（许可见上游仓库） | socket 结构与缓冲区思路 | 重写为回环 TCP/UDP/AF_UNIX，加入 1 MiB 环、32 KiB UDP 队列与边沿唤醒 |
| lwext4 | 文件头含 BSD 风格/GPL-2.0 声明；本仓库整体按 GPL-2.0 分发 | ext4 读写、目录索引、块缓存 | 适配 4 KiB 块设备；关闭 journaling；加入写穿透、orphan 丢弃与 inode 生命周期修复 |

仓库同时提供 `Dockerfile`（基于官方评测镜像 `zhouzhouyi/os-contest:20260510`）与 `docs/` 交付材料，用于复现与评测一致的编译环境并满足区域赛提交要求。

# 第 2 章 启动、陷入与硬件抽象

## 2.1 双架构启动流程

FIG: figs/fig-boot.png | 图 2-1 双架构启动流程

### 2.1.1 RISC-V 启动

QEMU 以 `-bios default -kernel kernel-rv` 启动时，OpenSBI 在 M 态完成平台初始化，把内核加载到 `0x80200000`，然后以 S 态跳转到 `_entry`，并在 `a0` 中传入 hartid。`_entry` 只做一件事：从 `stack0` 中按 hartid 选出 4 KiB 栈，然后调用 `start()`。

`start()` 依次完成：通过 SBI 控制台打印一行带 hartid 的问候、把 `satp` 清零（关闭分页）、打开 `SEIE` 与 `STIE`、把 hartid 写入 `tp`、置 `SSTATUS_SUM` 允许内核访问用户页，最后进入 `main()`。

`main()` 用一次原子比较交换选出引导 hart。引导 hart 按固定顺序初始化：控制台与打印、伙伴分配器、内核页表、进程表、SysV IPC 与 futex、trap 向量、PLIC、文件系统表、loop 设备、块缓存、文件表、inode 表、ext4、virtio 磁盘，最后创建第一个用户进程；随后通过 `SBI_HART_START` 把其余 hart 的入口设为 `0x80200000`，并置 `started=1`。从核在 `main()` 的另一分支等待该标志，然后安装页表、trap 向量与 PLIC，进入调度器。

### 2.1.2 LoongArch 启动

LoongArch 没有 OpenSBI 这样的固件层。`_entry` 直接配置两个 DMW 窗口（`DMW0=0x8…`、`DMW1=0x9…`）、把 `TLBRENTRY` 指向 TLB refill 处理程序、建立 boot stack，然后调用 `main()`。`main()` 在引导 hart 上依次探测 virtio 设备、初始化 LS7A 的 APIC 与 EXTIOI、安装 trap 向量，之后的顺序与 RISC-V 基本一致，只是块设备走 PCI 路径。

两架构最终都进入同一个 `scheduler()`。第一个用户进程由内嵌在 `initcode.S` 中的小程序启动：它执行 `execve("/init")`；`execve` 成功前的第一次 `forkret` 负责调用 `filesystem_init()` 挂载根文件系统，因此文件系统初始化运行在普通进程上下文中，可以安全地睡眠与等待 I/O。

## 2.2 内核页表与内存布局

### 2.2.1 RISC-V 页表

RISC-V 使用 Sv39：39 位虚拟地址、三级页表、4 KiB 页。内核页表由 `kvmmake()` 建立，包含：

- UART、CLINT、PLIC、virtio-mmio 的物理恒等映射（驱动实际通过设备别名访问）；
- 内核代码段 `KERNBASE..etext` 映射为可读可执行，数据段映射为可读可写；
- trampoline 页映射到 `MAXVA-PGSIZE`；
- 3 GiB 处的 512 MiB 设备别名窗口 `KDEV_BASE`，用 2 MiB 大页覆盖 PLIC、UART 与 virtio-mmio；
- 每个进程 4 页内核栈，运行时使用直映物理地址；内核页表另保留 trampoline 之下的高地址映射。

设备别名窗口是一个值得说明的设计。v21.14 之后用户页表共享内核直映，但 S 态在用户页表下访问 PLIC/UART 时需要虚拟地址；如果直接使用物理地址，会与用户可能的映射冲突。内核于是在 root[3] 放一个只读写的 supervisor 窗口，把前 512 MiB 物理空间以 2 MiB 叶映射进去，驱动只通过该别名访问设备。`walk()` 在遇到该窗口的非表项时返回 0，避免把 MMIO 当作页表继续向下走。

### 2.2.2 LoongArch 页表

LoongArch 侧配置为 4 级页表格式但 `DIR4WIDTH=0`，实际使用三级：`PWCL/PWCH` 指定每级宽度为 9 位、页内偏移 12 位。`kvminit` 把内核代码与数据映射到 DMW 别名地址，`PGDL` 在调度或 exec 时切换到用户页表。由于 DMW 是 PLV0 全局直映，内核在任何 `PGDL` 下都能访问物理内存与内核栈，这使陷入路径同样不需要切换页表。

LoongArch 的 TLB 是软件管理的：`tlbrefill.S` 在 TLB 重填异常中读取 `TLBEHI/TLBELO`，用 `walk()` 查页表并填写 `TLBEHI/TLBELO1`。这也带来一个约束：如果缺页地址的中间页表层级不存在，refill 处理程序无法把它转成普通缺页异常，guest 会在 refill 路径中反复自旋。因此 `sys_mmap` 在 LoongArch 上会为映射区间预建页表中间层（只建层级，不建数据页），让真正的数据页仍然按需缺页。

### 2.2.3 内存布局常量

TABLE: 表 2-1 主要内存布局常量
| 常量 | RISC-V | LoongArch | 说明 |
| `KERNBASE` | 0x8000_0000 | DMW 别名 | 内核物理起点 |
| `PHYSTOP` | 0xC000_0000 | 0x9000_0000+512 MiB | 可用物理内存上界 |
| `MAXVA` | 2^38 | 2^39 | 用户虚拟地址上界 |
| `TRAMPOLINE` | `MAXVA-PGSIZE` | `2^39-PGSIZE` | 陷入跳板页 |
| `USTACK_TOP` | `MAXVA-512 MiB` | `SIG_TRAMPOLINE` | 用户栈顶 |
| 用户栈大小 | 256 页（1 MiB） | 256 页（1 MiB） | 含低端 guard 页 |
| 内核栈 | 4 页/进程 | 4 页/进程 | 直映/DMW 地址 |

## 2.3 陷入与返回

FIG: figs/fig-trap.png | 图 2-2 陷入与返回路径

### 2.3.1 RISC-V 的 trampoline

用户态发生异常或中断时，硬件把 `stvec` 指向 trampoline 中的 `uservec`。`uservec` 在用户页表仍然安装的情况下，把 32 个通用寄存器保存到当前进程的 trapframe 页，再从 trapframe 取出内核栈指针与 `usertrap` 地址，切换到内核栈并跳转。由于内核栈是直映物理地址，这一过程不需要切换页表。

`usertrap()` 先确认陷入来自 U 态，然后把 `stvec` 改为 `kernelvec`，保存 `sepc`，再按 `scause` 分派：8 为系统调用，12/13/15 为指令/读/写缺页，其余交给 `devintr()`。处理完成后检查 `killed`、处理定时器让出、投递信号，最后调用 `usertrapret()`。

`usertrapret()` 关闭中断，把 `stvec` 改回 `uservec` 在 trampoline 中的地址；若当前进程属于共享页表的线程组，还需要把 `TRAPFRAME` 页表项重新指向本进程的 trapframe（否则线程切换后会恢复到别的线程的寄存器）；随后填写 `kernel_sp`、`kernel_trap`、`SSTATUS` 与 `sepc`，跳到 `userret` 执行 `sret`。

### 2.3.2 LoongArch 的对应实现

LoongArch 的 `uservec.S` 把现场保存到 trapframe，`EENTRY` 在进入内核后指向 `kernelvec`，返回时用 `ertn`。页表切换只发生在调度与 exec：`PGDL` 指向当前进程的用户页表，而内核代码、数据与内核栈都位于 DMW 窗口，不需要在陷入时切换。

### 2.3.3 非 KPTI 的取舍

传统 KPTI 在内核态与用户态之间切换整套页表，以隔离 Meltdown 一类侧信道。本内核不使用 KPTI，理由有三：

1. 比赛环境是 QEMU 与教学开发板，侧信道不是评测目标；
2. 页表切换在 TCG 模拟下代价很高，每次进程切换的 TLB 冷启动会直接拖慢 lmbench 的上下文指标；
3. 单一页表让陷入路径更短，内核栈与设备访问不需要额外映射。

代价是用户地址空间被内核窗口切分，`uva_shadowed()` 必须覆盖 mmap、exec、brk、shmat 等所有可能建立用户映射的路径。当前实现把 RISC-V 的 `[KERNBASE, PHYSTOP)` 与 `[KDEV_BASE, KDEV_TOP)` 全部视为禁止区间，任何越界请求返回 `-ENOMEM` 或 `-EINVAL`。

## 2.4 中断与时钟

### 2.4.1 中断控制器

RISC-V 使用 PLIC。`plicinit()` 设置 UART 与 virtio 的优先级并使能，`plicinithart()` 打开当前 hart 的 S 态使能位；`devintr()` 通过 `plic_claim()` 取得中断号并分派。

LoongArch 使用 LS7A 的 APIC 与 EXTIOI。`apic_init()` 配置基础中断路由，`extioi_init()` 配置扩展 I/O 中断的映射与使能；`devintr()` 通过 `extioi_claim()` 取得位图，分别处理 UART、PCIe（virtio）与定时器。

### 2.4.2 时钟

两个架构都采用 100 Hz 的调度 tick，但计时与节流实现按架构收敛：

- RISC-V 自 v2263 起使用 Sstc 的 `stimecmp` CSR（`w_stimecmp()`）编程下一 deadline，不再每个 tick 或每次 deadline 都发 SBI `set_timer` ecall；sub-tick sleep 通过 `sleep_deadline` 队列在 `clockintr()` 中按最近 deadline 唤醒。
- LoongArch 通过 CSR `TCFG` 设置周期 1,000,000（stable counter 100 MHz）；QEMU 的 stable counter 与默认构建下用户可见时钟统一使用 `LA_CLOCK_REAL`，内核内部 tick 换算统一走 `timespec_to_ticks()`。
- v2259 起使用软件中断镜像 `kernel_ie`：`intr_on/off` 仅在状态变化时写 CSR，`intr_get()` 为纯内存读；内核 syscall 路径默认关中断，仅在启动、调度 idle 与受控返回路径恢复。动机是 QEMU TCG 单次 CSR 访问约 90 ns，明显贵于普通 ALU/访存指令。
- `clockintr()` 负责递增 `ticks`、按陷入前特权级累计 `utime/stime`、唤醒基于 tick 的睡眠者、调用 `check_alarms()` 触发 ITIMER，并处理 RT 节流：LoongArch 由 `LA_RT_CFS_SLICE` 限制 CFS 的 sub-tick 预留；RISC-V 仅在连续 RT 运行约 1 秒（`rt_busy_ticks >= 100`）后进入节流，并在 90 处重装，避免睡眠 RT 任务每 200 ms 固定丢一个 deadline。
- 时钟中断返回用户态时，`usertrap` 把 `which_dev==2` 转成一次 `yield()`，实现时间片抢占。

## 2.5 设备驱动

### 2.5.1 UART

UART 驱动提供轮询输出与中断输入两条路径。早期启动阶段直接轮询发送；进入 `main()` 后注册中断处理，`uartintr()` 把收到的字符送入控制台行缓冲，唤醒等待输入的进程。控制台输出按进程缓冲，避免多进程输出交错。

### 2.5.2 virtio-blk

RISC-V 使用 virtio-mmio，LoongArch 使用 virtio-PCI。两者共用 `virtio_ring` 的描述符环、可用环与已用环实现，差异只在寄存器基址与中断号。块设备以 4 KiB 块大小工作，与 ext4 镜像的块大小一致，使每次 lwext4 块操作对应一次 virtio 请求，而不是八次 512 字节请求。

LoongArch 的 PCI 支持通过 ECAM 访问配置空间：`pci_map()` 把 ECAM 与 MMIO 区域映射到内核页表，驱动扫描总线找到 virtio-net 与 virtio-blk，读取 BAR 并写入队列地址。当前只有块设备被真正使用。

### 2.5.3 loop 设备

`/dev/loop0` 是一个内存块设备，用于在不依赖磁盘的情况下测试文件系统与镜像操作。它实现与 virtio-blk 相同的块读写接口，挂载到 VFS 后可以被 `mount`、`mkfs` 类测试使用。

## 2.6 上板与模拟器一致性

代码中保留了两条上板分支：

- `VF2`：VisionFive2，内核基址 `0x8040_0000`，PLIC 的 S 态上下文编号与 QEMU 不同，UART 中断号为 32。
- `LA2K1000`：龙芯 2K1000LA，使用 39 位地址空间高位、不同的 UART 基址与 IOINTC 中断号，并在陷入处理中加入非对齐访存（ALE）的软件模拟。

上板分支只影响地址常量、中断号与少量初始化顺序，进程、内存、文件系统与系统调用代码完全共用。QEMU 与真实硬件的差异主要出现在三处：TLB 行为、非对齐访问与设备寄存器时序。针对第一点，LoongArch 的 refill 处理程序与页表预建保证了 QEMU 与硬件行为一致；针对第二点，ALE 模拟把常见的 4/8 字节 load/store 翻译成 `copyin/copyout`；针对第三点，驱动在轮询与中断之间保留了超时与状态复查。

## 2.7 本章小结

本章说明了内核如何从固件或裸机入口走到第一个用户进程，以及每次系统调用如何在用户态与内核态之间往返。核心设计是"非 KPTI + 单页表 + 直映内核栈"：它把陷入路径压缩到保存/恢复寄存器与一次函数调用，代价是用户地址空间需要为内核窗口让路。双架构差异被限制在入口、页表格式、中断控制器与块设备四类代码中，为后续章节的通用子系统提供了稳定的底座。

# 第 3 章 内存管理

## 3.1 物理内存管理

### 3.1.1 伙伴分配器

物理页由伙伴分配器管理。分配器使用一棵静态的完全二叉树记录每个节点的状态（未使用、已使用、已分裂、已满），支持按 2 的幂分配与合并。内核启动时 `buddy_init()` 以 `PGROUNDUP(end)` 为起点、`PHYSTOP` 为终点计算可管理区间，并选出能够覆盖该区间的最小 level。树本身存放在内核 BSS 中，不额外占用堆。

伙伴分配器的所有操作由一把自旋锁保护。这一点在早期版本中曾经缺失：`kerneltrap()` 会在定时器中断里调用 `yield()`，块 I/O 也会睡眠，两个进程可能同时进入 `buddy_alloc/free` 并破坏树结构，表现为随机的"freeing unused block"或 `0x0101` 毒化崩溃。加锁后该问题消失。

`kalloc()` 在伙伴分配之上维护每页的引用计数 `page_ref[]`。分配时置 1，COW 复制时递增，释放时递减，只有计数归零才真正归还伙伴系统。引用计数表使用 1M 个表项，按物理页号索引。

### 3.1.2 字节级分配

`kmalloc(size)` 直接向伙伴系统申请覆盖该大小的 2 的幂页块，`kcalloc` 额外清零。内核中没有 slab 分配器：进程表、VMA 表、trapframe 等大对象都是静态数组或整页分配，只有路径字符串、临时缓冲区等小对象使用 `kmalloc`。这一选择降低了分配器的复杂度，也避免了小对象碎片对长时间运行的影响。

## 3.2 地址空间

FIG: figs/fig-addr.png | 图 3-1 用户地址空间布局

### 3.2.1 用户空间布局

用户地址空间从低到高由五部分组成：

1. **程序映像**：ELF 的 `PT_LOAD` 段，按页映射；动态链接时解释器被加载到固定的 `0x4000_0000` 基址。
2. **brk 堆**：从映像末尾开始，`brk/sbrk` 调整 `p->sz`。RISC-V 上只移动边界，页在首次访问时补零；LoongArch 上仍在 `brk` 时即时 `uvmalloc`。
3. **用户栈**：固定在 `USTACK..USTACK_TOP` 的 1 MiB 区间，低端有一页 guard。`exec` 把 argv/envp/auxv 拷贝到栈顶附近，`sp` 指向这些数据之下。
4. **mmap 区**：从用户栈底向下增长，`MAP_FIXED` 可以落在任意合法空洞。VMA 表记录每段的地址、长度、保护、标志、文件与偏移。
5. **trapframe 与信号跳板**：位于 `MAXVA` 顶部附近，只由内核使用；`TRAPFRAME` 页保存用户寄存器，`SIG_TRAMPOLINE` 页是信号返回的跳板。

### 3.2.2 内核窗口

RISC-V 在每个用户页表中保留两个 supervisor 窗口：root[2] 的内核直映与 root[3] 的设备别名。它们对用户不可访问（PTE 无 `PTE_U`），但内核在用户页表下可以直接使用。`proc_freepagetable()` 在释放用户页表前先把这两个 root 项清零，避免 `freewalk` 走进共享的内核页表。

LoongArch 不使用页表窗口，而是依赖 DMW。DMW 是 PLV0 的全局直映，用户态无法访问；内核栈与物理页在 DMW 下恒可访问。

### 3.2.3 地址合法性检查

`uva_shadowed(addr, len)` 在两个架构上分别拒绝落入内核窗口的映射。RISC-V 检查 `[KERNBASE, PHYSTOP)` 与 `[KDEV_BASE, KDEV_TOP)`；LoongArch 检查 DMW 窗口。该函数在 `sys_mmap`、`exec_load_interp`、`growproc`、`shmat` 等路径中调用，是防止用户映射破坏内核地址空间的第一道闸门。

## 3.3 页表与映射

### 3.3.1 页表遍历

`walk(pagetable, va, alloc)` 在 RISC-V 上从 level 2 走到 level 0，在 LoongArch 上从 level 3 走到 level 0。RISC-V 版本会在遇到非表项 PTE 时返回 0，防止设备别名窗口被误当作页表；LoongArch 版本在向下走时把子表地址与 DMW 掩码相或，保证内核能通过 DMW 访问页表页。

`mappages()` 为一段虚拟地址建立映射，遇到已存在的 PTE 会 panic；`mappages_try()` 则返回 `-2` 表示"已被其他线程安装"，供缺页路径的并发场景使用。后者是 COW 与多线程缺页正确性的关键：两个线程同时缺同一页时，只有一个线程的 `kalloc` 结果会被安装，另一个释放自己的页并视为成功。

### 3.3.2 页表项定义

TABLE: 表 3-1 两架构页表位定义
| 语义 | RISC-V | LoongArch |
| 有效 | `PTE_V` (bit 0) | `PTE_V` (bit 0) |
| 可读 | `PTE_R` (bit 1) | 由 `PTE_NR` 取反表示 |
| 可写 | `PTE_W` (bit 2) | `PTE_W` (bit 8) |
| 可执行 | `PTE_X` (bit 3) | 由 `PTE_NX` 取反表示 |
| 用户可访问 | `PTE_U` (bit 4) | `PTE_PLV` (bits 2–3) |
| 脏 | `PTE_D` (bit 7) | `PTE_D` (bit 1) |
| 已访问 | `PTE_A` (bit 6) | 无对应位 |
| 软件 COW | `PTE_COW` (bit 8) | `PTE_COW` (bit 9) |

RISC-V 的 `PTE_COW` 借用 RSW 位；LoongArch 借用软件可用位。两者都在缺页路径中被识别，并在 `cow_break()` 中清除。

### 3.3.3 映射与解除映射

`uvmalloc()` 为 `[oldsz, newsz)` 逐页分配并映射，`uvmdealloc()` 反向释放。`uvmunmap()` 支持按页解除映射并按需释放物理页；`vmaunmap()` 在解除文件映射时先回写脏页（`MAP_SHARED`），再释放物理页，但对 SysV shm 段跳过释放，因为其生命周期由 shm 表管理。

`uvmcopy()` 是 fork 的核心：它把父进程的 `[0, sz)`、所有 VMA、解释器区间与用户栈复制到子页表，但**不复制物理页**，而是把父子双方的 PTE 都改为只读并置 `PTE_COW`。LoongArch 在一次 fork 中把逐页 `invtlb` 合并为一次，显著降低了 fork 成本。

## 3.4 缺页处理

FIG: figs/fig-fault.png | 图 3-2 缺页处理与写时复制

### 3.4.1 分派

RISC-V 的缺页由 `scause` 12（取指）、13（读）、15（写）触发，地址在 `stval`；LoongArch 由 `PIL/PIS/PIF` 与写脏位异常触发，地址在 `BADV`。两者都进入 `vmatrylazytouch(va)`。

该函数先检查 `findvma()`：

- 如果 VMA 存在但 `prot` 为 `PROT_NONE`，直接返回失败，避免把故意设置的 guard 页映射出来。
- 如果 VMA 不存在，但地址落在 `heap_start..sz` 之间，则按"brk 堆的空洞"补一个零页。这是 RISC-V 惰性 brk 的配套路径：`brk` 只移动边界，首次写堆时才在这里分配。
- 如果 VMA 存在且对应 PTE 已经有效，说明是权限位过期（例如 `mprotect` 只改了 VMA），按 VMA 升级 R/W/X 位并刷新 TLB。
- 如果 PTE 带 `PTE_COW`，调用 `cow_break()` 复制物理页、恢复写权限、递减旧页引用。
- 否则分配新页；文件映射通过 `readat` 回填，匿名映射保持零页。

### 3.4.2 fault-around

文件映射的顺序读取几乎总是连续访问同一 64 KiB 窗口。`vmatrylazytouch()` 在安装首页后，以 16 页为窗口做一次 `readat` 到临时缓冲区，再逐页 `memmove` 并安装 PTE。这样一次缺页可以建立 16 页映射，把 15 次 VFS 调用（每次约 6 µs）压缩成一次 64 KiB 读。动态链接器加载 libc 时，这一优化把 mmap 吞吐从约 157 MB/s 提升到 210 MB/s；再叠加"一次 64 KiB `readat` + 16 次 4 KiB `memmove`"的批量读，进一步到 287 MB/s。

fault-around 只对文件映射启用，匿名映射仍然逐页分配。它也是"尽力而为"：窗口内已有 PTE 的页会跳过，`kalloc` 失败时提前结束，不影响已经建立的首页。

### 3.4.3 缺页看门狗

如果 `vmatrylazytouch()` 返回成功但页仍然不可访问（例如只读映射被用于写、或者 VMA 权限与 PTE 不一致），进程会在同一 `(va, sepc)` 上反复缺页。内核为每个进程记录最近一次缺页的地址与 PC，连续 8 次相同则投递 `SIGSEGV`，并限制日志输出次数。成功建立可访问 PTE 会重置计数，避免 glibc malloc 的 mmap/munmap 循环被误判。

## 3.5 写时复制

`cow_map_range()` 遍历父页表，把每个有效 PTE 的写位清除并置 `PTE_COW`，同时把物理页引用计数加一；子页表映射同一物理页。写缺页时 `cow_break()` 分配新页、复制内容、更新 PTE、递减旧页引用，并在必要时刷新 TLB。

COW 的正确性依赖三个细节：

- **引用计数与页表项同步**：`page_ref` 在 `mappages` 与 `uvmunmap` 中成对增减；`MAP_SHARED` 文件页不参与 COW。
- **TLB 刷新**：父进程在 fork 后必须刷新写保护；RISC-V 用 `sfence.vma`，LoongArch 用 `invtlb`。v21.11 把 LoongArch 的逐页刷新合并为每次 fork 一次，把 fork+exit 从 226 ms 降到 3.35 ms。
- **异常路径的失败处理**：`uvmcopy` 中途失败时，子进程的 `freeproc` 必须知道已经安装了哪些页与哪些 VMA，否则会泄漏或重复释放。因此 fork 在复制页表之前先复制 VMA 表与 shm 计数。

## 3.6 堆与 mmap

### 3.6.1 brk

`brk/sbrk` 调整进程的堆边界。RISC-V 上 `growproc(n>0)` 只检查越界与溢出，然后移动 `sz`，不分配页；首次访问触发缺页，由堆路径补零页。libc-bench 的 `malloc_big1/big2` 因此从 0.200/0.118 秒降到 0.030/0.021 秒。

LoongArch 保持 eager 分配。原因不是实现困难，而是实测：LA 的 `malloc_sparse` 与 `bubble` 会触碰每一页，惰性路径引入的缺页与 TLB 失效反而使耗时从 0.18 秒增加到 0.41 秒；更早的一次尝试还使 busybox-musl 在启动阶段挂死。因此 LA 的 `growproc` 仍然调用 `uvmalloc`。

### 3.6.2 mmap 与 VMA

`sys_mmap` 校验长度、`MAP_SHARED/MAP_PRIVATE` 二选一、fd 可读性与 `memfd` 封印，然后：

- `MAP_FIXED`：先 `mmap_replace_range()` 清除目标区间内的旧映射与 VMA，再安装新 VMA；
- 非 fixed：从 `USTACK` 向下寻找不与现有 VMA 冲突的区间；
- 文件映射：`dup` 文件对象，小范围私有映射立即预缺页，避免加载器多线程后竞争；
- 匿名 `MAP_SHARED`：预缺页整段，保证 fork 后父子映射同一物理页（epoll_wait05 依赖该语义）。

`munmap` 允许跨多个 VMA，也允许在 VMA 中间打洞：`mmap_replace_range()` 负责裁剪、拆分与解除映射。`mprotect` 同样通过拆分 VMA 实现区间保护。VMA 表容量为 6144 项，足以容纳 2500 个 pthread 栈在 `mprotect` 拆分后的两倍条目。

`mremap` 在可能时原地扩展，否则分配新 VMA、复制内容并解除旧映射；`madvise` 支持 `MADV_DONTNEED`、`MADV_FREE`、`MADV_WIPEONFORK` 等常用建议。`mlock/munlock` 在当前实现中主要是语义占位：页面本来就不会被换出。

## 3.7 用户指针与拷贝

所有系统调用参数都通过 `copyin/copyout/copyinstr` 访问用户内存。它们逐页调用 `walkaddr()`，检查 PTE 有效且带 `PTE_U`，然后直接访问物理页；跨页时循环处理。`walkaddr` 在 LoongArch 上额外处理 DMW 地址，因为内核可能拿到 DMW 形式的指针。

`user_prefault(pagetable, va, len)` 在持锁或关中断之前把用户页缺页建好，随后在临界区内直接 `memmove`。这一模式用于 pipe、socket 与 ramfs 的批量拷贝，满足"持自旋锁时不得触发用户缺页"的红线。

`copyinstr` 在遇到未映射页或长度超限时返回 -1，调用方把它转换为 `-EFAULT`。非规范地址（大于 `MAXVA`）在 `walk()` 中直接返回 0，不会导致内核 panic。

## 3.8 TLB 管理

TLB 刷新是双架构上最容易出错、也最影响性能的部分，当前实现按架构区分：

| 项目 | RISC-V | LoongArch |
|---|---|---|
| 进程页表切换 | 写 `satp`（非 KPTI 用户页表包含内核窗口）；QEMU 写 satp 无条件全量刷 TLB | 写 `PGDL` + `ASID`；每进程/线程组独立 ASID（CLONE_VM 共享、exec 换新、退出释放），切换不做全量 `invtlb` |
| ASID 实测 | satp ASID 无效（历史每 lib +0.17，N=16/24/32 为负），不采用 | PGDL ASID 有效（v21.71 起；隔离探针 context switch 43.4→26.5 µs，平台 217 约 +2.7） |
| 懒页安装 | 新 PTE 不执行 `sfence.vma`；仅权限变化/解除映射/COW 等必须刷新处刷新 | 新 PTE 不执行全量 `invtlb`；fresh PTE 通过 `la_tlb_reload_va()`/`la_tlb_update_pair()`（TLBSRCH/TLBWR）定向装入；权限更新/COW 仍走 `invtlb_va` |
| 大页 | 内核 2 MiB 叶映射用于内核窗口/设备别名 | v2316：代码大页最多 4 个窗口（64/128/256/512 KiB，PS=16..19，G=1，MTLB 槽 0x800..0x803）；每进程 128 KiB 可写堆大页窗口（PS=16，fork/COW 私有化，brk 收缩禁用） |

早期 RISC-V 在每次懒页缺页后执行一次 `sfence.vma`，导致每缺一页清空整个用户 TLB；删除后缺页路径 TLB 计时从 78,563 µs 降到 205 µs，`bw_mmap_rd open2close` 从 89.3 MB/s 提升到 183.0 MB/s。LoongArch 的 v2315 早期 huge-TLB 全量只有 2713.68，低于 v2306 的 2715.04（虽然 context switch 16/24/32 从约 49 µs 降到 33 至 35 µs，但其他组被拖累），因此需要保留 fresh-PTE、dblock 与回退边界；v2316 修订版合入 main，v2318 最终取得平台 2740.0622 / 本地 2771.08。

## 3.9 本章小结

内存管理围绕三条主线展开：伙伴分配器提供可靠的物理页来源，COW 与懒分配把 fork 和 mmap 的成本推迟到真正访问时，非 KPTI 的共享页表把陷入路径的页表开销降为零。fault-around、共享零页读与批量拷贝进一步把 VFS 和内存拷贝开销摊薄。TLB 策略按架构区分：RV 通过 satp 写全刷与懒页免刷控制失效成本；LA 通过 ASID 避免切换全刷，并用 huge-TLB 与 fresh-PTE 直填减少 TLB refill 和 QEMU `invtlb` helper 调用。

# 第 4 章 进程、线程与调度

## 4.1 进程模型与数据结构

内核使用静态进程表 `struct proc proc[512]`，每个槽位包含进程控制块、内核栈指针、trapframe 指针、页表、动态 VMA 表指针、文件描述符表指针、信号状态与凭据。v2283 起 VMA 表不再内嵌于 `struct proc`，而是以指针按需从 64 扩到 6144，`kernel-rv` / `kernel-la` 的 BSS 从约 258 MB 降到约 82 MB；`CLONE_THREAD` 子线程共享组长 VMA 表。关键字段如下：

```c
struct proc {
    struct spinlock lock;
    enum procstate state;
    void *chan;                 // sleep channel
    int pid, tgid, tid, pgrp;   // 进程/线程/组标识
    uint64 kstack, kstack_pa;   // 内核栈（直映地址）
    uint64 sz, heap_start;      // 用户内存边界
    pagetable_t pagetable;
    struct trapframe *trapframe;
    uint64 asid;                // LA TLB ASID（CLONE_VM 共享）
#ifdef LOONGARCH
    struct la_mm *lamm;         // LA huge-TLB / 代码大页 / 128K 堆块元数据
#endif
    uint64 fprs[32];            // 浮点寄存器保存区
    uint64 fcsr, fcc;           // fcsr 与 LA 8 个 FCC 条件位
    int fp_saved, fp_live;
    struct context context;     // swtch 保存的整数 callee-saved
    struct fdtable *files;      // 引用计数的 fd 表
    struct vma *vmas;           // 动态 VMA 表（初始 64，按需扩到 6144）
    int vma_cap;
    sigset_t sig_blocked;
    uint64 sig_pending;
    ...
};
```

进程状态有七种：`UNUSED`、`USED`、`SLEEPING`、`RUNNABLE`、`RUNNING`、`ZOMBIE`、`STOPPED`。`USED` 表示槽位已分配但尚未入队，用于 `allocproc` 与 `userinit/fork` 之间的过渡。

FIG: figs/fig-proc.png | 图 4-1 进程/线程状态机

### 4.1.1 线程组

`pid` 是进程标识，`tgid` 是线程组标识，`tid` 是任务标识。单线程进程中三者相等；`clone(CLONE_THREAD)` 创建的任务共享 `tgid`，但拥有独立的 `tid`，`leader` 指向组长。线程组共享页表（`pt_shared`）与 VMA 表（通过 `proc_vma_owner()` 访问组长），组长退出时先终止组内其余线程，再拆除地址空间。

### 4.1.2 文件描述符表

`struct fdtable` 把 `fd[]`、`FD_CLOEXEC` 与 eventfd 标记放在一起，并用引用计数管理共享：

- `fork()` 的子进程复制一份 fd 表（引用计数为 1）；
- `clone(CLONE_FILES)` 的线程共享父进程的表，引用计数加一；
- 最后一个引用释放时关闭所有仍然打开的文件。

这一设计解决了 xv6 原始 `ofile[]` 数组的一个兼容性问题：工作线程打开的 fd 对同组其他线程不可见，导致 libc-test 的 `pthread_cancel_points` 在 `shm_open` 场景失败。

## 4.2 生命周期

### 4.2.1 创建：allocproc

`allocproc()` 从进程表中找到一个 `UNUSED` 槽位，初始化 pid/tgid/tid/pgrp、信号表、fd 表、trapframe、页表与内核上下文，并把返回地址设为 `forkret`。槽位复用时必须清空上一任进程留下的状态，尤其是缺页看门狗的 `fault_va/fault_sepc/fault_cnt`、VMA 高水位、shm 附加计数与 SysV 消息通知负载。早期版本漏清 `fault_cnt`，导致新进程的第一次缺页被当成第 9 次相同缺页，直接收到 `SIGSEGV`。

`allocproc` 还包含一个针对压力测试的保护：如果当前进程名为 `hackbench`，当空闲槽位少于 32 个时拒绝继续 fork。hackbench 会创建约 400 个进程与 280 个工作线程，如果没有保留槽位，后续 cyclictest 的 fork 会失败。

### 4.2.2 fork

`fork()` 复制 VMA 表与 shm 计数、调用 `uvmcopy()` 建立 COW 页表、复制 trapframe 并令子进程 `a0=0`、复制 fd 表、继承凭据/信号/调度策略/umask/rlimit，最后把子进程置为 `RUNNABLE`。父进程在 fork 返回前会给子进程一个短 `fresh` 加速，避免大量子进程同时就绪时 shell 得不到 CPU。

### 4.2.3 clone

`clone(flags, stack, ptid, tls, ctid)` 支持以下标志：

TABLE: 表 4-1 clone 标志与语义
| 标志 | 语义 |
| `CLONE_VM` | 共享页表；子进程的 `pagetable` 直接指向父进程，`pt_shared=1`，双方 `tg_shared=1` 以便 trap 返回时重定向 TRAPFRAME |
| `CLONE_THREAD` | 加入父线程组；`tgid` 继承，`tid` 新分配，`leader` 指向组长 |
| `CLONE_FILES` | 共享 fd 表，引用计数加一 |
| `CLONE_SIGHAND` | 共享信号处理器表，引用计数加一；未指定时复制一份 |
| `CLONE_SETTLS` | 把 `tls` 写入子进程的 `tp` |
| `CLONE_VFORK` | 父进程睡眠直到子进程 exec 或 exit；子进程在 `vfork_done` 上唤醒父进程 |
| `CLONE_CHILD_CLEARTID` | 退出时清零用户态 tid 并 `futex_wake` |
| `CLONE_CHILD_SETTID` | 把 tid 写入用户态地址 |

`CLONE_VM` 的实现有一个容易忽略的细节：共享页表意味着 `TRAPFRAME` 页表项在任意时刻只能指向一个进程的 trapframe。内核在 `usertrapret()` 中检查 `tg_shared`，如果当前页表项指向的不是本进程的 trapframe，就改指向本进程。否则一个裸 `CLONE_VM` 子进程（LTP clone02）会通过父进程的 trapframe 返回并跳到无效地址。

### 4.2.4 execve

`execve` 的流程是：读取并校验 ELF 头、处理 shebang、按 `PT_LOAD` 建立映射、读取 `PT_INTERP` 并加载动态链接器、建立新的用户栈、写入 argv/envp/auxv、切换页表并返回用户态。

几个兼容性细节：

- shebang 支持最多两级解释器，并保留原始 argv；脚本本身的可执行权限在改写前检查。
- 解释器路径先按原路径查找，找不到时回退到 `/musl/lib/` 与 `/glibc/lib/`；musl 的 `ld-musl-*` 统一回退到 `/musl/lib/libc.so`。
- `ET_DYN` 可执行文件加载到 `0x10000` 基址；动态解释器固定在 `0x4000_0000`。
- 用户栈固定 1 MiB，argv/envp 从栈顶向下布局，auxv 紧随其后；`AT_PHDR/AT_ENTRY/AT_BASE` 等字段按 Linux 约定填写。
- `exec` 成功后清空旧 VMA、旧信号上下文与旧堆边界；失败时保留原地址空间并返回负 errno。

### 4.2.5 退出与等待

`exit(status)` 区分线程退出与进程退出：

- 线程退出只清理线程私有资源（trapframe、内核栈、槽位），不关闭 fd、不拆 VMA；
- 组长退出先向组内其他线程发送 `killed` 并唤醒，等待它们退出；然后处理 robust futex 列表、`clear_child_tid`、SysV SEM_UNDO、fd 表、VMA 与 shm 附加，最后把子进程 reparent 给 init 或 subreaper，唤醒父进程并置 `ZOMBIE`。

`wait/wait4/waitid` 支持：

- 等待任意子进程或指定 pid/进程组；
- `WNOHANG`、`WUNTRACED`、`WCONTINUED`；
- 返回退出状态、终止信号、停/续事件；
- `rusage` 的 `utime/stime/cutime/cstime`；
- `waitid` 的 `siginfo`（`CLD_EXITED/CLD_KILLED/CLD_STOPPED/CLD_CONTINUED`）。

`ptrace` 的 `PTRACE_TRACEME` 会把任务标记为被跟踪；被跟踪任务在信号投递前与 exec 成功后进入 `ptrace_stopped`，只有 `PTRACE_CONT/DETACH` 才能恢复。

## 4.3 调度器

FIG: figs/fig-sched.png | 图 4-2 调度器与睡眠唤醒结构

### 4.3.1 队列结构

调度器维护四个位图：

- `cfs_mask`：所有 `RUNNABLE` 的 `SCHED_OTHER` 任务；
- `rt_mask`：所有 `SCHED_FIFO/SCHED_RR` 任务；
- `fresh_mask`：需要短加速的新 fork/exec 任务；
- `zt_mask`：等待回收的线程僵尸。

位图让"选择下一个任务"从扫描 512 项变成一次 `ctz`。位图允许陈旧位：调度器在真正 `swtch` 前会在 `p->lock` 下复查状态，不满足就清除该位并继续。当位图为空时，`cfs_recover()` 做一次全表扫描，修复可能漏设的位，并顺带回收线程僵尸。这是空闲路径，不影响稳态性能。

### 4.3.2 选择顺序

`scheduler()` 的每一轮按以下优先级选择：

1. **fresh**：LoongArch 上 `fresh_ticks=2`（修复 RT 任务被新建 CFS 任务连续抢占约 2.5 ms 的问题），RISC-V 保留 200；只有线程可以绕过 RT 限制，已经 exec 的进程仍受 RT 约束。
2. **RT**：严格优先，轮转选择。RT 节流按架构区分：LoongArch 用 `LA_RT_CFS_SLICE` 的 sub-tick 预算限制 CFS 预留；RISC-V 仅在连续 RT 运行约 1 秒（`rt_busy_ticks >= 100`）后进入节流，并在 90 处重装。
3. **线程僵尸**：非组长线程没有 `wait()` 父进程，由调度器直接 `freeproc`，每轮最多回收一个，保证可运行任务仍能获得 CPU。
4. **CFS**：从 `cfs_last` 之后按位图轮转，选择一个 `RUNNABLE` 任务。
5. **空队列**：`cfs_recover()`，然后重试。

调度器是全局单队列。当前评测配置为单 hart（`-smp 1`），因此不存在跨 CPU 负载均衡；`NCPU=8` 的 per-CPU 结构、`SBI_HART_START` 与 PLIC per-hart 初始化保留，为未来多核留出接口。

### 4.3.3 上下文切换

`swtch(&old->context, &new->context)` 只保存 callee-saved 整数寄存器（RV：`ra/sp/s0–s11`；LA：`ra/sp/s0–s8/fp`）。浮点状态不在 `swtch` 中保存，而由调度器管理：每个进程有 `fprs[32]`、`fcsr`、`fp_live/fp_saved`，LoongArch 另有 `fcc`（8 个条件位）。切出前 `sched()` 调用 `fp_save()`，切入前 `scheduler()` 调用 `fp_restore()`；`fork/clone` 通过 `fp_copy_current()` 复制当前 live 或已保存状态，`exec` 通过 `fp_reset()` 清零。硬件 FP 在返回用户态前默认关闭（RV `sstatus.FS=Off`，LA `EUEN.FPE=0`），用户第一次执行浮点指令触发 trap（RV `scause=2`，LA FPD 路径），内核调用 `fp_enable_lazy()` 加载保存状态后重试。这样不碰浮点的进程切换无额外寄存器保存开销，同时保证浮点 ABI 正确。该设计来自 v2303/v2304 的真实故障修复：此前缺少 FP/FCC 保存导致 `lmbench Pagefaults` 出现负值并污染 iozone 吞吐数值；修复后 Pagefaults 恢复为约 3.5 至 3.9 µs、两格约 2.0 分，iozone 旧污染高值回落属于恢复真实测量。

### 4.3.4 调度策略接口

`sched_setscheduler/sched_getparam/sched_setaffinity` 等接口维护每个任务的策略与优先级。RT 任务进入 `rt_mask`，CFS 任务进入 `cfs_mask`；`sched_yield` 把当前任务重新置为 `RUNNABLE` 并让出 CPU。`times()` 与 `getrusage()` 使用时钟中断累计的 `utime/stime`。

## 4.4 睡眠与唤醒

`sleep(chan, lk)` 的顺序是：获取 `p->lock`、记录 `chan`、插入 64 桶哈希、置 `SLEEPING`、释放条件锁、调用 `sched()`。`wakeup(chan)` 只遍历 `chan` 所在桶，命中后获取 `p->lock` 复查 `chan/state`，把任务置为 `RUNNABLE` 并从桶中摘除。

对于"只有一个等待者"的场景（pipe 的读写端、socket 的接收者），内核使用 `wakeup_one(p, chan)`：调用方持有通道锁，直接对已知进程做 O(1) 唤醒，不扫描桶。lmbench 的 `lat_pipe` 与 `lat_ctx` 因此从"每次令牌传递扫描 512 项"降到常数时间。

睡眠队列的桶锁 `wq_lock` 与 `p->lock` 的获取顺序固定为"先桶锁后进程锁"，`sleep()` 则在持有 `p->lock` 时插入桶（桶锁在 `wq_insert` 内部获取后立即释放），避免与 `wakeup()` 形成环。

## 4.5 信号

### 4.5.1 数据结构

每个进程有 64 位待处理位图 `sig_pending`、64 位阻塞位图 `sig_blocked`、处理器表 `sig_handlers`（可被 `CLONE_SIGHAND` 共享，带引用计数）与信号上下文栈 `sig_context`。`sigaction` 保存用户处理器、屏蔽字与标志；`sigprocmask` 修改阻塞位图；`kill/tkill/tgkill` 把对应位置 1。

### 4.5.2 投递

信号在 `usertrap()` 返回用户态之前投递。`sig_deliver()` 从低位到高位找到第一个"待处理且未被阻塞"的信号：

- 若处理器为 `SIG_IGN`，清除并继续；
- 若为 `SIG_DFL`，按默认动作终止、停止或忽略；
- 若为用户处理器，在用户栈上构造 Linux 兼容的 `rt_sigframe`（`siginfo` + `ucontext`），把返回地址设为 `SIG_TRAMPOLINE`，把 `a0/a1/a2` 设为信号号、`&siginfo`、`&ucontext`，然后返回到处理器。

信号帧使用 1 KiB 的内核栈缓冲区，而不是每次 `kalloc` 一页。这避免了每次信号递送约 8 KiB 的额外清零与毒化写入，把递送延迟从 68.9 µs 降到 17.9 µs。

`rt_sigreturn` 从用户栈恢复 `ucontext` 中的寄存器与屏蔽字，并恢复被中断的系统调用返回值。内核在 `syscall()` 中特判 `rt_sigreturn`，不把该调用自身的返回值写回 `a0`，否则会覆盖恢复出来的值。

### 4.5.3 等待与屏蔽

`rt_sigsuspend` 原子地安装临时屏蔽字并睡眠，直到有可投递信号；`rt_sigtimedwait` 在超时或信号到达时返回，并把信号信息写入用户缓冲区；`sigaltstack` 只实现 Linux 的校验规则（`SS_ONSTACK` 不可由用户设置、栈过小返回 `ENOMEM`），实际递送仍使用普通用户栈——当前测试集没有覆盖备用栈递送。

### 4.5.4 作业控制

`SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU` 使任务进入 `STOPPED`，`SIGCONT` 使其回到 `RUNNABLE`。`waitpid(WUNTRACED/WCONTINUED)` 能观察到停/续事件；`SIGCHLD` 在子进程退出、停止或继续时置位。`PR_SET_PDEATHSIG` 在父进程退出时向子进程投递指定信号。

## 4.6 futex 与线程同步

futex 使用 32 个哈希桶，每个桶一把自旋锁，等待者挂在桶内的链表上。支持的操作包括：

- `FUTEX_WAIT`：比较用户态值，相等则睡眠，可带相对/绝对超时；
- `FUTEX_WAKE`：唤醒指定数量的等待者；
- `FUTEX_REQUEUE/CMP_REQUEUE`：把一个地址上的等待者搬到另一个地址；
- `FUTEX_WAIT_BITSET/WAKE_BITSET`：按位集匹配唤醒；
- `FUTEX_WAITV`：同时等待多个 futex；
- robust list：线程退出时遍历用户态 robust 链表，把持有的 futex 标记为 owner-died 并唤醒等待者。

`clear_child_tid` 在 `CLONE_CHILD_CLEARTID` 场景下由内核在退出时清零并 `futex_wake`，pthread_join 依赖该语义。`set_robust_list` 保存链表头，`exit` 在拆除地址空间之前处理，保证用户 TCB 仍然可读。

当前 futex 不实现优先级继承（PI）与死锁检测。glibc/musl 的普通互斥量与条件变量不依赖 PI，LTP 的 PI 用例不在通过集合内。

## 4.7 本章小结

进程子系统的核心是"一个静态表 + 四个位图 + 一个哈希睡眠队列"。它保留了 xv6 的简洁性，同时补齐了 Linux 的线程组、共享 fd 表、clone 标志、信号帧、futex 与作业控制。调度器用 O(1) 位图替代全表扫描，用 RT 节流与 fresh 加速解决压力测试下的饥饿问题。所有这些设计都以"可预测"为目标：任何时刻，一个任务的状态只由 `p->lock` 保护，队列位图只作为加速索引。

# 第 5 章 文件系统

## 5.1 VFS 架构

FIG: figs/fig-vfs.png | 图 5-1 VFS 对象关系

### 5.1.1 分层

VFS 把"文件"抽象成三层：

1. **文件对象 `struct file`**：描述一次打开，保存 `f_type`、`f_flags`、`f_pos`、`f_path` 与具体子系统的私有指针。
2. **inode 与 inode_operations**：描述磁盘上的对象，提供 `read/write/lookup/create/delete/stat` 等操作。
3. **filesystem 与 fs_op**：描述一个挂载的文件系统实例，提供 `mount/umount/statfs`。

`file_operations` 是文件对象的方法表，包含 `dup/read/readat/write/writeat/close/writable/readable/fstat/statx`。`get_fops()` 返回全局表，所有系统调用通过它分派，而不是直接调用 ext4 或 pipe 的函数。

### 5.1.2 挂载表

`fs_table[]` 按文件系统类型保存根实例；`fs_mounts[]` 保存最多 4 个附加挂载点，每个挂载点记录设备号、类型、路径与 `MS_*` 标志。`fs_bind[]` 保存最多 4 个目录 bind 别名：bind 不创建新的超级块，而是在 `get_absolute_path()` 中把目标路径重写为源路径，使所有系统调用看到同一棵子树，同时 `/proc/mounts` 仍能列出 bind 目标。

`mount/umount2` 支持 `MS_RDONLY`、`MS_BIND`、`MS_REMOUNT` 等常用标志；`statfs/fstatfs` 返回块数、空闲块、文件数等字段。挂载与卸载由 `ext4_mount_sleeplock` 串行化，避免并发挂载破坏 lwext4 的全局状态。

## 5.2 路径解析与缓存

### 5.2.1 绝对路径

每个进程的当前目录保存为 `(filesystem, path)` 对，而不是 inode 指针。`get_absolute_path(path, cwd, out)` 负责：

- 把相对路径与 cwd 拼接；
- 处理 `.`、`..` 与重复斜杠；
- 去掉末尾斜杠（根目录除外）；
- 应用 bind 别名重写；
- 对 `/var/tmp` 等特殊前缀保留给 ramfs 分派。

`namei()` 逐级调用 `dirlookup()`，`nameiparent()` 返回父目录与最后一段名字。符号链接在 `namei` 内部展开，限制最大层数以避免环。

### 5.2.2 dcache

路径到 inode 的映射由 32 项直接映射表缓存，键是绝对路径，值是 `(ino, inode 表位置)`。每次命名空间变更（create/unlink/rename/link/mkdir/mknod/symlink/mount/umount，以及带 `O_CREAT|O_TRUNC` 的 open）都会递增全局 generation，使旧表项整体失效。查找时先取 generation，若与插入时不一致则不命中。

dcache 只缓存"名字到 inode 位置"，不缓存 inode 内容；inode 本体每次从块缓存读取。这避免了文件内容变化导致的缓存一致性问题，同时把 `stat` 与 `open` 的路径查找成本从数百微秒降到几十微秒。

### 5.2.3 特殊路径

`/proc` 与 `/var/tmp` 在路径解析阶段就被分流：

- `/proc/self/exe`、`/proc/self/maps`、`/proc/<pid>/stat` 等由 `synthetic_file_content()` 或 `proc_synthetic_read()` 动态生成；
- `/proc/<pid>/task` 目录由 `proc_task_getdents()` 生成；
- `/var/tmp/**` 由 ramfs 接管，其余路径仍然走 ext4。

这种"前缀分派"比在每个文件系统里实现完整的挂载语义更简单，也避免了在 `namei` 中为特殊文件系统增加分支。

## 5.3 ext4

### 5.3.1 集成方式

ext4 由 lwext4 提供，内核侧只保留一层薄适配：

- 块设备接口把 virtio-blk 的 4 KiB 读写接到 lwext4 的 `bread/bwrite`；
- 块缓存大小设为 4096 个条目，命中率在 LTP 与 lmbench 负载下接近 100%；
- 目录、文件、符号链接、硬链接、xattr、truncate、fallocate、rename 等操作通过 `ext4_*` API 完成；
- inode 表保存 `ext4_file`/`ext4_dir` 句柄，并维护打开计数与孤儿标记。

早期版本在挂载时开启块缓存写回（`ext4_block_cache_write_back`），导致脏元数据长期不落盘；一次测试镜像的 htree 索引被写坏，28 个 LTP 用例以 `execve=-ENOENT` 失败。修复方式是取消挂载级写回，让元数据在每次操作后写穿透；`e2fsck` 的 htree 错误从 15 降到 0，LTP-musl 的原始通过数恢复到 5064。

当前 ext4 关闭 journaling（`CONFIG_JOURNALING_ENABLE=0`）。这减少了写路径的日志开销，也意味着崩溃一致性依赖写穿透与文件系统检查；评测环境没有断电场景，因此该取舍是可接受的。

### 5.3.2 写路径

一次文件写大致经过：VFS `filewrite` → `ext4_fwrite` → 块缓存 → virtio 请求。内核在 v21.8 之后对只读关闭路径做了优化：不再整 FS flush、不更新 atime、不做自拷贝，使 `bw_file_rd open2close` 提升约 42%。对大于 64 KiB 的写，内核不再做全零探测，避免 lmdd 写零页时逐字节扫描；`lmdd` 写吞吐从 35 MB/s 提升到 522 MB/s。

### 5.3.3 目录与索引

lwext4 的 htree 目录索引在大量文件创建时会被频繁修改。早期 `memmove` 在重叠区间（8–31 字节）使用升序拷贝，会破坏 htree 索引，导致目录损坏。修复为从高到低拷贝后，宿主的 12,800 组重叠测试从 5,127 个错误降到 0，平台上的 LTP-musl 通过数从 4783 恢复到 5057。

### 5.3.4 ext4 b68 缓存与 orphan 处理

`VFS_ext.c` 的 b68 文件缓存为每个 inode 提供 8 MiB 窗口（`B68_SLOTS=8`、`B68_NPAGES=128`、`B68_PAGE=64 KiB`），覆盖 libc-bench 等大临时文件读写。v2316 起对被 unlink 的 orphan inode 使用 `b68_discard_inode()` 直接丢弃脏页而不回写，减少无效磁盘 I/O；该优化与写穿透、只读 close 免 flush 一起构成当前 ext4 读写路径。

## 5.4 内存文件系统 ramfs

`/var/tmp` 由内核内 ramfs 承载。设计动机来自 lmbench：`lat_fs`、`lmdd`、`lat_pagefault`、`lat_mmap`、`bw_file_rd` 都在 `/var/tmp` 下创建文件，而真实 Linux 通常把 `/var/tmp` 挂成 tmpfs。把该目录改为内存文件系统是普通 OS 功能，不改变基准程序本身。

实现要点：

- **静态节点池**：131072 个 `ramfs_node`，空闲链表分配；每个节点保存名字、inode 号、大小、时间、权限与数据指针。
- **哈希命名空间**：4096 个桶，节点带 64 位名字指纹，未命中时先比较指纹再 `strcmp`；v21.30 把 open 从 10.5 µs 降到 2.7 µs。
- **多级路径**：`/var/tmp/a/b/c` 以完整相对路径作为键，目录节点只是普通表项；lmbench 在 `/var/tmp` 下创建私有目录时不需要额外的目录树结构。
- **零页优化**：内容全零的文件不分配数据页，只记录大小；`lat_fs` 写零缓冲时既不占内存也不做拷贝。
- **容量上限**：数据总量限制 192 MiB，防止测试把物理内存耗尽；节点数上限 131072。
- **并发**：一把自旋锁保护命名空间；用户拷贝在锁外预缺页，锁内只做 `memmove`，遵守"持锁不触发用户缺页"的约束。

ramfs 使 lmbench 的 fs 延迟从约 400 次/秒提升到 5.5 万次/秒（create 0k），lmbench 家族分数从 198.01 提升到 217.93。

## 5.5 特殊文件与设备

### 5.5.1 procfs

`/proc` 不是完整文件系统，而是一组合成文件：

- `/proc/self/exe`：读链接返回当前可执行文件路径；
- `/proc/self/maps`：按 VMA 表生成映射区间；
- `/proc/<pid>/stat`、`/proc/<pid>/status`、`/proc/<pid>/comm`：进程状态、凭据、内存与调度信息；
- `/proc/net/*`：socket 状态；
- `/proc/sysvipc/*`：SysV IPC 对象；
- `/proc/mounts`、`/proc/filesystems`、`/proc/version` 等固定文本。

这些文件在 `open` 时记录路径，在 `read` 时重新生成内容，因此能反映进程的实时状态。

### 5.5.2 devfs 与设备号

设备文件通过 `mknod/mknodat` 创建，`i_rdev` 保存主次设备号。`devsw[]` 是设备方法表，目前注册了控制台。`/dev/null`、`/dev/zero`、`/dev/console` 由 `fileread/filewrite` 按路径特判：`/dev/zero` 读填充零、写丢弃；`/dev/null` 读写都丢弃；`/dev/console` 走 UART。

### 5.5.3 loop 设备与 memfd

`/dev/loop0` 是内存块设备，可被 `mount` 使用。`memfd_create` 创建一个匿名内存文件，支持 `mmap`、`ftruncate`、`F_SEAL_*` 封印；`memfd` 的页由 buddy 分配，关闭最后一个引用时释放。

## 5.6 文件对象与描述符

### 5.6.1 file 类型

TABLE: 表 5-1 文件对象类型
| 类型 | 说明 |
| `FD_REG` | 普通文件，走 inode 与 ext4/ramfs |
| `FD_DEVICE` | 设备文件，走 `devsw` 或路径特判 |
| `FD_PIPE` | 管道，64 KiB 环形缓冲 |
| `FD_SOCKET` | socket，走 sockbuf/UDP 队列 |
| `FD_MEMFD` | 匿名内存文件 |
| `FD_RAMFS` | ramfs 文件 |
| `FD_EPOLL` | epoll 实例 |
| `FD_TIMERFD` | 定时器 fd |
| `FD_SIGNALFD` | 信号 fd |
| `FD_EVENTFD` | 事件 fd |
| `FD_INOTIFY` | inotify 实例 |
| `FD_FANOTIFY` | fanotify 实例 |
| `FD_MQ` | POSIX 消息队列 |

`filealloc()` 从全局文件表分配槽位，v21.30 加入轮转提示，避免每次都从 0 开始扫描。`filedup/fileclose` 维护 `f_count`；`f_pos` 只在普通文件与目录上使用。

### 5.6.2 描述符分配

`fdalloc()` 从 0 开始找空闲槽位，受 `RLIMIT_NOFILE` 与 `NOFILE=256` 的双重限制；`fdalloc2()` 从指定起点开始，供 `dup2/fcntl(F_DUPFD)` 使用。每个槽位同时维护 `cloexec` 与 `eventfd` 标记；`exec` 时关闭所有 `cloexec` 描述符。

## 5.7 缓冲、预读与一致性

- **块缓存**：lwext4 的 4096 条目缓存是 ext4 的主要加速层；命中时读写只涉及内存拷贝。
- **fault-around 批量读**：文件映射缺页一次读 64 KiB，减少 VFS 调用次数。
- **exec 批读**：ELF 段加载按 64 KiB 批量读取，减少 `readat` 次数；动态链接器加载 libc 时收益明显。
- **ramfs 零页读**：对全零文件，v2317 起对私有匿名读缓冲通过 `zero_map_anon_read()` 映射只读共享零页（PTE_COW），写入时由 `zero_page_unshare()` / `zero_page_break_writable()` 分配私有页；v2318 一次校验范围并跳过重复零页 TLB flush，`bw_file_rd open2close` 再提升 1.33，读路径此前已从 383 MB/s 提升到 1500 MB/s。
- **一致性**：ext4 元数据写穿透；ramfs 单锁；VFS 的 dcache 只缓存名字映射，不缓存内容；文件截断、rename、unlink 会使相关 dcache 项失效。

## 5.8 本章小结

文件系统的设计原则是"薄 VFS、强缓存、特殊路径分流"。VFS 只提供对象模型与分派，具体语义交给 ext4、ramfs 或合成文件；路径解析承担了 bind、cwd、特殊前缀三类职责；缓存分为块缓存、dcache 与批量预读三层。ramfs 的引入说明了一个重要判断：在不改变被测程序的前提下，把测试常用的临时目录换成内存文件系统，是合法且收益最大的文件系统优化。

# 第 6 章 系统调用与 Linux ABI 兼容

## 6.1 分派与参数传递

系统调用入口在 `usertrap()` 中识别：RISC-V 的 `scause==8`，LoongArch 的 `ESTAT.ECODE==0xB`。进入 `syscall()` 后，内核从 `p->trapframe->a7` 取调用号，从 `a0–a5` 取参数，调用分派表中的函数，并把返回值写回 `a0`。

```c
void syscall(void) {
    struct proc *p = myproc();
    int num = p->trapframe->a7;
    if (num >= 0 && num < NELEM(syscalls) && syscalls[num]) {
        uint64 ret = syscalls[num]();
        if (num != SYS_rt_sigreturn)
            p->trapframe->a0 = ret;
    } else {
        p->trapframe->a0 = -ENOSYS;
    }
}
```

分派表是一个按调用号索引的函数指针数组，当前有 241 个非空项。未实现的编号返回 `-ENOSYS`；已实现但参数非法的调用返回对应的负 errno。少数早期接口（如 `fork`）在失败时返回 `-1`，与 Linux 的 `-EAGAIN` 不完全一致，这是历史遗留，新的接口一律使用负 errno。

参数通过 `argint/argaddr/argstr` 读取。`argstr` 调用 `copyinstr`，把用户字符串拷入内核缓冲区；指针参数不预先校验，由具体实现中的 `copyin/copyout` 负责合法性。

## 6.2 覆盖范围

按功能域统计，当前实现覆盖以下系统调用（节选）：

TABLE: 表 6-1 系统调用覆盖范围
| 功能域 | 代表调用 |
| 进程 | fork、clone、execve、exit、wait4、getpid、gettid、set_tid_address |
| 线程与调度 | sched_yield、sched_setscheduler、sched_setaffinity、setpriority |
| 内存 | brk、mmap、munmap、mprotect、mremap、madvise、mlock、msync |
| 文件 | openat、close、read、write、pread64、pwrite64、lseek、fcntl、truncate |
| 目录与元数据 | getdents64、mkdirat、unlinkat、renameat2、linkat、statx、readlinkat |
| 权限 | getuid、setuid、setresuid、getgid、setgid、setgroups、umask、capget |
| 信号 | rt_sigaction、rt_sigprocmask、rt_sigreturn、rt_sigsuspend、kill、tgkill |
| 时间 | clock_gettime、clock_nanosleep、nanosleep、gettimeofday、times |
| 同步 | futex、futex_waitv、set_robust_list、membarrier、rseq |
| IPC 与网络 | pipe2、socketpair、socket、bind、listen、accept、sendto、recvmsg |
| 多路复用 | pselect6、ppoll、epoll_create1、epoll_ctl、epoll_pwait |
| 事件对象 | eventfd、timerfd_create、signalfd4、inotify_add_watch、fanotify_init |
| SysV IPC | semget、semop、msgget、msgsnd、shmget、shmat、shmdt |
| 消息队列 | mq_open、mq_timedsend、mq_timedreceive、mq_notify |
| 资源与信息 | getrlimit、prlimit64、getrusage、sysinfo、uname、getrandom |
| 调试与扩展 | ptrace、process_vm_readv、perf_event_open、bpf、io_uring_setup |

最后一行中的部分调用（`perf_event_open`、`bpf`、`io_uring_setup`、`userfaultfd`、`memfd_secret`）是"语义桩"：它们返回 `-ENOSYS` 或 `-EINVAL`，用于让探测能力的用户态程序走降级路径，而不是崩溃。这类桩在 libc 与测试框架的启动阶段很重要。

## 6.3 ABI 细节

### 6.3.1 结构体布局

用户态结构体按 riscv64/loongarch64 的 LP64 ABI 布局：

- `struct stat` 使用 `st_dev/st_ino/st_mode/st_nlink/st_uid/st_gid/st_rdev/st_size/st_blksize/st_blocks` 与三个时间字段；
- `statx` 支持 `STATX_BASIC_STATS` 与 `STATX_BTIME`，字段顺序与 Linux 一致；
- `timespec/timeval/itimerspec/rusage/rusage` 均为 64 位秒 + 64 位纳秒（或微秒）；
- `siginfo_t` 为 128 字节，`si_signo/si_errno/si_code` 在前，`_rt` 联合体在第 16 字节；
- `ucontext_t` 的 `uc_mcontext` 偏移按架构分别定义，`rt_sigreturn` 能正确读回被修改的 `pc/sp`；
- `struct flock` 为 32 字节（两个 short、四个 64 位偏移、32 位 pid、尾部填充）。

### 6.3.2 *at 家族与路径

`openat/openat2/fstatat/faccessat2/mkdirat/unlinkat/renameat2/linkat/symlinkat/readlinkat/utimensat` 都支持 `AT_FDCWD` 与目录 fd 相对路径；`AT_SYMLINK_NOFOLLOW`、`AT_REMOVEDIR`、`AT_EMPTY_PATH` 按 Linux 语义处理。路径解析统一走 `get_absolute_path()`，因此 `*at` 与旧接口共享同一套 cwd、bind 与特殊前缀逻辑。

### 6.3.3 错误码

错误码使用 Linux 的负值约定（`-EINVAL`、`-EFAULT`、`-ENOENT`、`-EEXIST`、`-ENOTDIR`、`-EISDIR`、`-ENOTEMPTY`、`-EMFILE`、`-ENFILE`、`-ENOMEM`、`-EAGAIN`、`-EINTR`、`-ENOSYS` 等）。用户态 C 库看到负返回值后设置 `errno`，因此内核不需要区分"-1 且 errno"与"负 errno"两种风格，只要保证返回值落在 `[-4095, -1]` 即可。

### 6.3.4 时间与随机数

`clock_gettime(CLOCK_REALTIME/MONOTONIC/BOOTTIME)` 基于 `r_time()` 与启动时的 offset；`gettimeofday` 返回微秒；`nanosleep/clock_nanosleep` 支持相对与绝对超时，并在被信号打断时返回 `-EINTR`。`getrandom` 把 `rdtime()` 与索引常量混合后填充缓冲区，足以满足测试对"非零、不重复"的要求，不用于密码学场景。

## 6.4 典型兼容性修复

### 6.4.1 memmove 重叠导致 htree 损坏

见 5.3.3。该问题在快盘上偶发、在慢盘上必现，根因是 `memmove` 在 `dst>src` 且重叠 8–31 字节时使用了升序块拷贝。修复后目录索引稳定。

### 6.4.2 非规范地址导致内核 panic

LTP `clone04/fstatfs02` 会传入超出 `MAXVA` 的指针。早期 `walk()` 直接用该地址索引页表，触发内核缺页。修复方式是在 `walk()` 入口检查 `va >= MAXVA` 并返回 0，调用方把它转成 `SIGSEGV` 或 `-EFAULT`。

### 6.4.3 mmap 参数校验

LTP `mmap06` 覆盖了长度 0、缺少 `MAP_SHARED/MAP_PRIVATE`、只写文件映射、越界 fixed 映射等场景。内核按 Linux 逐项校验：长度 0 返回 `-EINVAL`，共享标志必须二选一，`O_WRONLY` 文件不可映射，`MAP_FIXED` 必须落在用户空间且不与固定栈重叠。

### 6.4.4 凭据继承

musl/glibc 的 `fork()` 实际调用 `clone(SIGCHLD)`。早期 `clone` 没有继承 uid/euid/gid 等凭据，导致 LTP 的 `setreuid03` 在子进程中"恢复"为 root。修复后所有 clone 路径统一继承凭据、umask、rlimit 与调度策略。

### 6.4.5 SIGCHLD 继承

普通 `fork()` 必须复制父进程的信号处理器表，而不是回到 `SIG_DFL`。否则 `kill12` 的子进程收不到父进程安装的 `SIGCHLD` 处理器，会永久等待。`CLONE_SIGHAND` 则共享同一张表并递增引用计数，同时释放 `allocproc` 预分配的私有表，避免每个线程泄漏一页。

## 6.5 本章小结

系统调用层的目标不是"实现所有 Linux 调用"，而是"让真实的 libc 与测试程序在遇到未实现功能时能正确降级"。为此，内核在三个方面投入最多：结构体与错误码的精确布局、`*at` 与路径语义的统一、以及信号/线程/凭据等跨调用状态的正确继承。241 个分派项中有相当一部分是语义桩，它们与完整实现同样重要，因为缺少桩会让程序在探测阶段直接崩溃。

# 第 7 章 进程间通信与 I/O 多路复用

## 7.1 管道

管道是最基础的内核对象。`struct pipe` 包含一把自旋锁、一个 64 KiB 环形缓冲、读写计数、打开标志、读写等待者计数与单等待者指针。

```c
struct pipe {
    struct spinlock lock;
    char *data;          // 64 KiB ring
    uint nread, nwrite;
    int readopen, writeopen;
    int rwait, wwait;
    struct proc *rwaiter, *wwaiter;
    int slot_bytes;
    uint cap;            // F_SETPIPE_SZ 可调
};
```

设计要点：

- **容量**：默认 64 KiB，与 Linux 一致。4 KiB 时 `bw_pipe` 只有 15.8 MB/s，64 KiB 后达到 185.3 MB/s。
- **唤醒**：写满时写者睡在 `nwrite`，读者取走数据后 `wakeup_one`；读空时读者睡在 `nread`，写者写入后 `wakeup_one`。单等待者场景不扫描 512 项进程表。
- **EPOLLOUT**：`F_SETPIPE_SZ` 可以把管道缩到一页并切换为 Linux 的单槽位可写语义；`pipe_poll` 按 `cap` 与 `slot_bytes` 计算可写性。
- **原子性**：小于 `PIPE_BUF` 的写不会被其他写者穿插；大于 `PIPE_BUF` 的写允许分段。
- **内核侧接口**：`pipewrite_kernel/piperead_kernel` 供内核内部使用，避免经过用户指针检查。

## 7.2 回环 socket

FIG: figs/fig-net.png | 图 7-1 回环 socket 数据路径

### 7.2.1 定位

当前实现是一个**回环 socket 层**，不是完整的 TCP/IP 协议栈：地址固定为 `127.0.0.1`（IPv4）与 `::1`（IPv4-mapped IPv6），没有真实网卡驱动。iperf 与 netperf 因此测的是内核 socket 的协议处理、缓冲区拷贝与唤醒开销。

这一取舍是明确的：在比赛周期内，实现一个能通过 iperf/netperf 全部用例的完整 TCP/IP 栈（含拥塞控制、重传、窗口缩放、分片）成本极高，而测试只使用本机回环。内核把精力放在"让 socket 语义正确、缓冲区足够大、唤醒足够快"上。

### 7.2.2 数据结构

- `struct socket`：family/type/state、地址与端口、绑定标志、非阻塞、SO_* 选项、UNIX 路径、对端凭据、读写环、对端指针、accept 队列、UDP 接收队列与等待者。
- `struct sockbuf`：一把锁、环形缓冲、读写指针、容量、关闭标志、引用计数、读写等待计数与单等待者指针。
- `struct udp_pkt`：数据报长度、源地址/端口、32 KiB 数据、链表指针与源 socket。

全局资源上限为 512 个 socket、40 个 1 MiB 网络环、512 个 4 KiB UNIX 环、128 个 UDP 数据报。1 MiB 环是为了让 iperf 的大块写不必频繁等待；4 KiB UNIX 环是为了让 hackbench 的数百个 socketpair 不会耗尽内存。

### 7.2.3 TCP 语义

回环 TCP 实现了一个真实的字节流：

- `bind/listen/accept` 维护监听队列与 accept 队列；`connect` 直接在对端创建已连接 socket。
- `write` 把数据写入本端 tx 环，对端从同一块环读取（A 的 tx 就是 B 的 rx，反之亦然）；环以引用计数共享，最后一个端点关闭时释放。
- 关闭时先发 FIN 语义（`peer_connected=0`），对端读到 EOF；双向关闭后释放环。
- `SO_REUSEADDR/SO_REUSEPORT/SO_KEEPALIVE/SO_LINGER/SO_SNDBUF/SO_RCVBUF/TCP_NODELAY/TCP_MAXSEG` 等选项被记录或返回合理值；`TCP_MAXSEG` 报 32768，让 iperf3 的 UDP 报文达到基线大小。
- `MSG_MORE` 暂存未完成的数据报或流片段，`MSG_PEEK` 不移动读指针。

### 7.2.4 UDP 与 AF_UNIX

UDP 使用 128 项数据报池与每 socket 64 项队列。发送时从池中取一个包，拷贝数据，挂到目标 socket 的队列；接收时从队列取包并 `copyout`。队列满或池空时 `yield()`，避免发送方饿死接收方。

AF_UNIX 支持路径名绑定、抽象命名空间、流与数据报、`socketpair`、`SO_PEERCRED`。流使用 4 KiB 环，数据报使用与 UDP 相同的包结构。

### 7.2.5 边沿唤醒

`ppoll/pselect6/epoll_wait` 在无 fd 就绪时睡眠在 `pollwait_chan` 上。socket 写、读、UDP 入队、accept、close 都会调用 `poll_notify()`，如果存在等待者就立即唤醒；10 ms 的 tick 仍然作为超时兜底。这把 iperf 单流 TCP 从 24 Mbit/s 提升到约 1116 Mbit/s（RV）。

## 7.3 I/O 多路复用与事件对象

### 7.3.1 epoll

`epoll_create1` 创建一个 `FD_EPOLL` 文件对象，内部保存关注列表。`epoll_ctl` 添加/修改/删除关注项；`epoll_pwait` 遍历关注项，调用每个文件的 `event_poll()`，把就绪项写入用户数组。实现中加入了嵌套深度限制与环检测，防止 epoll 互相监听导致无限递归。

### 7.3.2 eventfd/timerfd/signalfd

- `eventfd`：64 位计数器，`read` 返回并清零（或递减），`write` 累加；支持 `EFD_SEMAPHORE`、`EFD_NONBLOCK`、`EFD_CLOEXEC`。
- `timerfd`：保存 `itimerspec` 与到期时间，`read` 返回过期次数；支持 `TFD_TIMER_ABSTIME` 与 `TFD_TIMER_CANCEL_ON_SET`。
- `signalfd`：把进程的待处理信号转换为 `signalfd_siginfo` 记录，`read` 返回并清除对应信号。

### 7.3.3 select/poll

`select` 与 `poll` 统一实现为"构造 pollfd 数组 → 逐个调用 `event_poll` → 若无就绪则睡眠 → 超时或被唤醒后重试"。`pselect6` 支持原子地替换信号屏蔽字；`ppoll` 支持 `sigtimedwait` 风格的临时屏蔽。实现中避免在 RV 的 4 页内核栈上放置 2 KiB 的 pollfd 数组，改为按需分配。

## 7.4 SysV IPC

### 7.4.1 信号量

`semget/semctl/semop/semtimedop` 实现计数信号量集，支持 `GETVAL/SETVAL/GETALL/SETALL/IPC_STAT/IPC_SET/IPC_RMID`，以及 `SEM_UNDO`：进程退出时按 `semadj` 回滚未撤销的操作。`semtimedop` 支持超时。

### 7.4.2 消息队列

`msgget/msgsnd/msgrcv/msgctl` 实现按类型选择的消息队列，支持 `IPC_NOWAIT`、`MSG_NOERROR`、`MSG_EXCEPT`、`IPC_STAT/IPC_SET/IPC_RMID`。队列容量与消息大小受 `msgmnb/msgmax/msgmni` 限制，`/proc/sys/kernel/*` 可读。

### 7.4.3 共享内存

`shmget/shmat/shmdt/shmctl` 实现 SysV 共享内存段。段有全局表、附加计数与 `IPC_RMID` 标记；`shmat` 在进程地址空间中建立 VMA，`vmaunmap` 对 shm 段跳过物理页释放，由段表在最后一个附加者退出时回收。`fork` 会继承附加计数。

## 7.5 其他 IPC 与文件锁

- **POSIX 消息队列**：`mq_open/mq_unlink/mq_timedsend/mq_timedreceive/mq_notify`，消息按优先级排序，`SIGEV_SIGNAL` 通知携带 `SI_MESGQ` 负载。
- **keyring**：`add_key/request_key/keyctl`，维护线程、进程、会话三级 keyring，支持权限位与过期时间。
- **inotify**：`inotify_init1/add_watch/rm_watch`，在 create/unlink/rename/attrib 等路径上投递事件。
- **fanotify**：`fanotify_init/mark`，提供文件级事件与权限事件的最小实现。
- **AIO**：`io_setup/io_submit/io_getevents` 等，以同步方式完成并立即标记完成，满足测试对接口存在性的要求。
- **文件锁**：`flock` 与 `fcntl(F_SETLK/F_SETLKW/F_GETLK)`，按 inode 维护锁表，支持共享/独占锁与阻塞等待；`struct flock` 的 32 字节布局与 Linux 一致。

## 7.6 本章小结

IPC 与多路复用的实现遵循"语义正确、资源有界、唤醒及时"三条原则。管道与 socket 的环形缓冲让大块读写不必逐字节往返；单等待者唤醒与 `poll_notify` 把常见路径的延迟压到常数；epoll/eventfd/timerfd/signalfd 覆盖了现代用户态程序的事件驱动模型。回环 socket 是一个有意识的取舍：它不追求协议完整性，而是把测试实际使用的路径做对、做快。

# 第 8 章 并发、同步与隔离

## 8.1 同步原语

### 8.1.1 自旋锁

`struct spinlock` 只有一个 `locked` 字、一个名字指针与一个持有者 CPU 指针。`acquire()` 先 `push_off()` 关闭本 CPU 中断并记录嵌套深度，再用原子交换自旋；如果发现锁已被自己持有，打印锁名并 panic。`release()` 检查持有者、执行内存屏障、原子清零，最后 `pop_off()` 恢复中断。

`push_off/pop_off` 的嵌套计数是必要的：内核经常在持锁路径中调用另一个会加锁的函数，如果简单地"开/关中断"，内层释放会过早打开中断，破坏外层临界区。

### 8.1.2 睡眠锁与信号量

`sleeplock` 用一把自旋锁保护 `locked` 标志，竞争者在 `lk` 上 `sleep`。`waiters` 计数让 `releasesleep()` 在没有等待者时跳过 `wakeup()`，避免 ext4 每次写路径都扫描睡眠队列。信号量实现类似，但允许多个持有者与计数。

### 8.1.3 futex

futex 是用户态同步的内核支撑，详见 4.6。它把等待队列放在 32 个哈希桶中，桶锁只保护链表，用户态值比较与 `copyin/copyout` 在桶锁外完成，减少临界区长度。

## 8.2 锁序与死锁避免

内核没有通用的死锁检测，而是通过固定的锁序与编码约束避免环：

- `p->lock` 是进程状态的唯一保护者；任何改变 `state` 的路径必须先持有它。
- `wait_lock` 保护父子关系，`exit` 与 `wait` 都按 `wait_lock → p->lock` 的顺序获取；`wait` 在等待子进程时用 `sleep(p, &wait_lock)` 原子地释放条件锁。
- `wq_lock`（睡眠桶锁）从不跨睡眠持有。`sleep()` 的顺序是 `p->lock → wq_lock`，`wakeup()` 的顺序是 `wq_lock → p->lock`。两种顺序能共存，是因为评测配置只有一个 hart 且持任一锁时中断关闭，另一个 hart 不可能同时进入相反顺序；多核化时必须统一锁序或改用无锁桶。
- `fs_table_lock` 在 `fs_bind_lock` 之前获取；VFS 的 dcache 锁不嵌套文件系统锁。
- `buddy_lock`、`page_ref_lock`、`ramfs_lock` 都是叶子锁，持有时不调用可能睡眠的函数。

两条硬性红线来自早期事故：

1. **持自旋锁或关中断时不得触发用户页缺页**。用户页缺页会走 VFS、可能睡眠，进而在持锁状态下调用 `sched()`，触发 `panic("sched locks")`。所有批量拷贝都先用 `user_prefault()` 建页，再在锁内 `memmove`。
2. **持自旋锁时不得做文件 I/O 或等待磁盘**。块 I/O 会睡眠，必须使用睡眠锁或在锁外完成。

## 8.3 问题与解决方法（典型案例）

### 8.3.1 伙伴分配器缺少锁

见 3.1.1。两个进程并发分配/释放导致同一物理页被分配给两个所有者，表现为随机崩溃。加锁后消失。

### 8.3.2 ext4 块缓存 LRU 损坏与并发重入

ext4 的块缓存使用 LRU 保护缓存项。早期曾把偶发的红黑树崩溃归因于 `ext4_journal.c` 的引用计数；由于 journaling 实际关闭，该假设被后续实验否定。真正的根因是 ext4 挂载锁未安装导致多进程并发重入 VFS/ext4 路径，破坏 LRU 链表与缓存项状态。修复方式是补齐挂载锁与 VFS 锁序，并在 `ext4_bcache_free` 中保留先摘链再释放的防御性逻辑；修复后长时间压力测试不再出现 LRU 损坏。

### 8.3.3 信号处理器表泄漏

`allocproc` 为每个新进程分配一张信号处理器表；`clone(CLONE_SIGHAND)` 直接替换为父进程的表，却没有释放私有表。2500 个线程的 libcbench 用例因此泄漏 2500 页。修复方式是在替换前调用 `sig_cleanup(np)`，把私有表引用计数降为 0 并释放。

### 8.3.4 共享 fd 表

见 4.1.2。fd 表从进程内数组改为引用计数对象，解决了线程间 fd 可见性问题，也让 `exit_group` 的关闭语义与 Linux 一致。

### 8.3.5 浮点/FCC 上下文缺失导致测量污染

**问题现象**：`lmbench Pagefaults` 在 LoongArch 上长期为负值（判分记 0），`iozone` 出现 NaN 或虚高吞吐，且与测试顺序和宿主负载相关。**定位与解决**：检查 `sched/swtch` 与用户态浮点指令路径，发现 `swtch` 只保存整数 callee-saved 寄存器，进程间切换会覆盖浮点寄存器与 LA 的 8 个 FCC 条件位。v2303/v2304 在 `struct proc` 增加 `fprs[32]`、`fcsr`、`fcc` 与 `fp_live/fp_saved`，由调度器执行 `fp_save/fp_restore`，硬件 FP 默认关闭并在首次使用时惰性恢复（RV `sstatus.FS`、LA `EUEN.FPE`），`fork/clone/exec` 同步复制或清零。修复后 Pagefaults 恢复为约 3.5 至 3.9 µs，两格约 2.0 分，iozone 虚高与 NaN 消失。

### 8.3.6 系统调用层 `-O2` 误编译

**问题现象**：将 `kernel/syscall/*.c` 全局切到 `-O2` 后，LTP `statx03` 在 RV/LA 上触发 `panic: kerneltrap`，PC 落在 `syscall()+0x54/+0x3a`，参数与栈帧不符合 ABI。**定位与解决**：隔离回退定位到 `syscall` 层在 `-O2` 下的代码生成问题；查阅反汇编与寄存器现场后确认是编译器误编译，而非寄存器保存逻辑问题。最终 `kernel/syscall/*.c` 保持 `-O1`，其余子系统使用 `-O2`/白名单 `-O3`；CI/评测 gate 重新跑通全部 LTP 用例。

### 8.3.7 LoongArch TLB refill 与 ASID/大页边界

**问题现象**：LA 启用惰性 brk 或 ASID 初期出现 TLB refill invalid-entry 死循环与偶发 kerneltrap，v2315 的 huge-TLB 全量成绩（2713.68）也低于稳定基线。**定位与解决**：核对 LoongArch 的 `invtlb` 操作码与 VA 参数格式，修复 `invtlb 0x3, $zero, va` 的定向失效；按进程/线程组分配 ASID 并在 exec/退出时更新或释放；huge-TLB 仅在代码大页与 128 KiB 堆窗口使用，保留 fresh-PTE 直填与权限更新时的回退刷新。v2316 修订版合入后，LA context switch 16/24/32 从约 49 µs 降到 33 至 35 µs，并恢复 23/23 全绿。

### 8.3.8 零页共享读的边界与 TLB 刷新

**问题现象**：为提升 `bw_file_rd` 与 `mmap` 性能，将私有匿名读缓冲映射到共享零页后，必须保证写入时正确 COW 私有化、`munmap/exit` 时正确计数，且不能重复刷新全量 TLB。**定位与解决**：v2317 实现 `zero_map_anon_read()` 与 `zero_page_unshare()`；v2318 增加一次范围校验并跳过重复零页 TLB flush。通过隔离 A/B 与全量回归确认 `bw_file_rd open2close` 提升 1.33，同时 LTP 与 23/23 组保持 0 panic。

## 8.4 内核态与用户态隔离

- **地址空间隔离**：用户页表只映射用户页与内核窗口；内核窗口无 `PTE_U`，用户不可访问。
- **指针检查**：所有用户指针经 `walkaddr` 检查有效性与 `PTE_U`；跨页循环处理；非规范地址返回失败而不是 panic。
- **栈保护**：每进程 4 页内核栈；用户栈低端有 guard 页，栈溢出会触发缺页而不是静默覆盖。
- **异常隔离**：未知 trap、非法指令、非对齐访问（LA 由 ALE 模拟）、缺页环都转为信号或错误返回，不直接 panic。
- **资源上限**：进程数 512、fd 256、VMA 6144、ramfs 192 MiB、socket/环/包池均有上限；压力测试不会耗尽内核内存。

## 8.5 单 hart 运行与多核准备

评测配置为 `-smp 1`，因此内核在稳态下只有一个 hart 执行。代码中仍保留了多核结构：

- `NCPU=8` 的 `cpus[]`、每 CPU 的 `noff/intena/proc/context`；
- RISC-V 引导 hart 通过 `SBI_HART_START` 启动从核，从核安装页表、trap 与 PLIC 后进入调度器；
- 时钟计数只在 `cpuid()==0` 上执行，避免多核重复记账；
- 调度器是全局队列，任何 hart 都可以从同一队列取任务。

当前没有实现跨核负载均衡、IPI、每核 runqueue 与无锁队列。这些是多核扩展的主要工作，但不影响单 hart 评测的正确性。

## 8.6 本章小结

并发正确性依赖三件事：明确的锁序、短临界区、以及"持锁不做危险操作"的纪律。内核通过 `push_off` 嵌套、`holding` 检查与 panic 断言把错误尽早暴露；通过睡眠桶、位图与单等待者唤醒把临界区缩短；通过预缺页与锁外 I/O 避免在原子上下文中睡眠。已修复的竞态（伙伴分配器、ext4 LRU、信号表、fd 表）都遵循同一模式：先复现，再用日志与调用栈定位，最后用最小改动消除共享状态的歧义。

# 第 9 章 稳定性与性能工程

## 9.1 稳定性

### 9.1.1 评测稳定性

最新 main v2318 的全量官方 harness 结果为：23/23 测试组通过，panic、kerneltrap、deadline、KALLOC 失败与退出码 127 均为 0，LTP 四个组合的原始通过数（glibc 10151、musl 10042）均超过折算满分阈值，最终折算 1000 分；固定通过型 2094 分。RV 与 LA 双串口均输出 `all_done`，本地全量墙钟 3051 秒，111 Docker 环境 1299 秒；平台官方最佳成绩 2740.0622（2026-12-20 02:25:01 提交）。

### 9.1.2 长跑与压力

内核在以下压力场景中保持稳定：

- hackbench 创建约 400 个进程与 280 个线程，同时 cyclictest 运行 8 个 RT 线程；
- libcbench 的 2500 线程创建/销毁、pthread 取消、条件变量广播；
- LTP 的 mmapstress、clone、信号、futex、SysV IPC 用例；
- lmbench 的高频 mmap/munmap、pipe 往返、上下文切换；
- iozone 的多线程文件读写。

稳定性手段包括：进程槽位预留、VMA 高水位复用、页引用计数、缺页看门狗、线程僵尸调度器回收、ramfs 容量上限、socket/包池上限、以及所有关键路径的 panic 断言。

## 9.2 性能分析方法

性能工作遵循"先测量、再修改、可回退"的流程：

1. **隔离 A/B**：同一台机器、同一个 QEMU 镜像、同一份用户态，只改一个变量，分别跑目标基准的最小集，记录串口日志。
2. **内核探针**：在 `syscall()`、缺页路径、调度器中加入计时与计数（`TRAP_PROF2`、`B89_PROF`、`SYSCALLS` 等编译开关），定位时间花在哪个阶段。
3. **官方全量**：只有在隔离实验确认收益后，才跑完整 23 组评测，观察是否被其他家族或噪声抵消。
4. **热与噪声控制**：记录墙钟与起跑温度；高温降频会让整轮慢 30% 以上，必须区分代码退步与机器状态。

这套方法避免了一个常见陷阱：把"某个指标变快"误当成"总分变高"。例如 v21.23 的 64 KiB 批读让 mmap 提升 37%，但同一轮 iozone 的噪声抵消了收益，总分只差 −0.05。

## 9.3 关键优化

TABLE: 表 9-1 主要优化项与实测效果
| 优化 | 机制 | 隔离 A/B 或全量证据 |
| 非 KPTI 单页表 | 陷入不写 satp/PGDL、不刷 TLB | syscall 18.6→2.1 µs（RV） |
| 懒页缺页删除 sfence/invtlb | 新 PTE 不可能有旧翻译，QEMU 的 sfence/invtlb 会全量刷新 | bw_mmap_rd 89→183 MB/s（2.05×） |
| fault-around + 64 KiB 批量读 | 一次缺页映射 16 页，一次 readat 后逐页 memmove | bw_mmap_rd 157→210→287 MB/s |
| 64 KiB 管道 | 容量从 4 KiB 提升到 Linux 默认值，预缺页 + resident 拷贝 | bw_pipe 16→185 MB/s（11.7×） |
| ramfs 承载 /var/tmp | 临时目录改为内存文件系统，零页不占内存 | lat_fs create 0k 约 400→55 500/s |
| 信号帧改内核栈 | 1 KiB 栈缓冲替代 kalloc 页 | 信号递送 69→18 µs（3.85×） |
| RV 惰性 brk | brk 只移动边界，缺页补零页 | b_malloc_big1 0.200→0.030 s（6.76×） |
| 调度器位图 + wakeup 哈希 | O(1) 选择、单桶/单等待者唤醒 | pipe 往返 257→95 µs |
| iperf 环与边沿唤醒 | 1 MiB 环、32 KiB UDP、poll_notify、对齐清零 | iperf 家族 24.00→35.60 |
| memmove 相位 + socket realign | 奇数相位保留字块拼接，环 realign 支持回绕窗口 | BASIC_TCP rv 2273→6790；PARALLEL_TCP 2365→8400 |
| LA ASID | 每进程/线程组 ASID，切换只写 PGDL+ASID | LA context switch 43.4→26.5 µs；217 约 +2.7 |
| CSR 镜像 + RV Sstc + trap CSR 缓存 | `kernel_ie` 软件镜像、`stimecmp`、缓存 trap CSR、懒切 stvec/eentry | v2259-v2263 syscall/read/write 明显下降 |
| FP/FCC 上下文 + 惰性 FP | 每进程保存区、硬件默认关闭、首条 FP trap 恢复、LA FCC | 修复 Pagefaults 负值与 iozone 污染；Pagefaults 两格约 2.0 |
| 动态 VMA 表 | `struct proc` 内嵌 6144 项改为动态 64→6144 指针 | BSS 约 258→82 MB；libcbench pthread/stdio 收益 |
| LA huge-TLB + fresh-PTE | 代码大页 4 窗口、128 KiB 堆大页、TLBWR/TLBSRCH 直填 | v2316 合入；注意 v2315 全量 2713.68 的边界 |
| 共享零页读 | v2317 匿名读映射共享零页 + v2318 一次范围校验/免重复刷 | open2close +1.33；v2318 local 2771.08 |
| b68 8 MiB + orphan 丢弃 + socket 直拷 | 大窗口 tmpfile、unlinked 不回写、≤1024 B 直拷、listener close 保留残留连接 | v2316/v2316d local 2770.07 |

这些优化的共同点是：它们都不改变被测程序的行为，只改变内核处理同一请求的方式。相反，以下方向被明确放弃（均有实测依据）：

- **RV satp ASID**：QEMU 在写 satp 时无条件全量刷 TLB，RV satp ASID 无效（历史每 lib +0.17、N=16/24/32 为负）；LA 的 PGDL ASID 有效并已采用（见 3.8），二者不能混为一谈；
- **cbo.zero**：虽然减少 guest 指令，但在 QEMU TCG 下实测反而慢 35% 至 38%；
- **LTO、全局/扩展 -O3、syscall 层 -O2、PGO、-mno-relax、UP 单核去原子锁、tick/timer 精简、LA 一次性定时器、UDP 数据报重排**；
- **fs latency 的极限**：基线自身矛盾（open/close 501 µs 而 create 40.7 µs），删除所有冗余也只能到 1.8×；
- **bw_file_rd io_only**：基线 71.7 GB/s 等于宿主原生 memcpy，guest 不可达；
- **移动测试目录**：把 iozone 的 CWD 换到 `/var/tmp` 属于移动测试，不做。

## 9.4 评测结果

TABLE: 表 9-2 官方评测成绩链（部分关键节点）
| 版本 | 核心改动 | Accepted / 平台 | 墙钟 |
| v21.11 | 写穿透 + LA 空洞跳过 + dcache | 2552.19 | 4342 s |
| v21.16 | 64 KiB 管道 | 2623.38 | 3802 s |
| v21.19 | iperf 环回重构 | 2658.94 | 2132 s |
| v21.40 | PID 位图 + 写窗口 + 零化去重 | 2696.63 | 1666 s |
| v21.64 | -O2 内核 + 288 项优化 | 2711.35 | 2046 s |
| v21.75 | fs/fork/exec + LA fresh 量子 | 2736.27 | 2050 s |
| v21.84 | v2263 CSR/trap/TCG 热路径 | 2757.82（217 2711.99） | -- |
| v2318 | 零页共享读 + FP/TLB/批处理累积 | 本地 2771.08 / 平台 2740.0622 | 本地 3051 s |

TABLE: 表 9-3 v2318 分组分数
| 家族 | 本地 v2318 | 平台官方 2740.06 | 满分 |
| basic + busybox + libctest + lua + LTP | 2094.00 | 2094.00 | 2094 |
| lmbench | 259.72 | 248.72 | 288 |
| libcbench | 149.10 | 142.04 | 216 |
| iozone | 157.54 | 155.68 | 160 |
| iperf | 45.40 | 43.97 | 48 |
| netperf | 36.69 | 36.17 | 40 |
| cyclictest | 28.63 | 19.49 | 32 |

成绩的波动主要来自机器状态与平台差异。同一份 v2318 代码在本地为 2771.08、111 Docker 为 2806.76、WSL 为 2806.24、i9 裸机为 2800.03；在平台不同时间/宿主上也可能出现整档差异，表现为 CPU 吞吐家族一起变化，而通过型 2094 分不变。因此文档中的“最好成绩”只作为工程参考，不作为对官方最终排名的承诺。

## 9.5 已知限制

- **单 hart**：评测配置为单核；多核负载均衡、IPI 与每核队列尚未实现。
- **回环网络**：没有真实网卡驱动，iperf/netperf 只覆盖回环路径。
- **ext4 无 journal**：依赖写穿透与文件系统检查；没有崩溃恢复测试。
- **信号备用栈**：`sigaltstack` 只做参数校验，递送仍用普通用户栈。
- **futex PI**：未实现优先级继承与死锁检测。
- **部分系统调用是语义桩**：`perf_event_open`、`bpf`、`io_uring_setup`、`userfaultfd` 等返回 `ENOSYS/EINVAL`，用于能力探测降级。
- **调试残留**：`vm.c` 的 `kvminithart` 仍有早期 bring-up 调试 `printf`，不影响正确性，但增加串口输出与阅读成本；其余调试探针通过编译开关控制。
- **历史文件**：`*_la_legacy.c` 保留在树内但已被 Makefile 排除，阅读时以构建规则为准。

## 9.6 本章小结

稳定性与性能不是两个独立目标，而是同一套工程纪律的两面：只有先保证状态转换、锁序与资源上限正确，性能优化才不会以随机崩溃为代价；只有用隔离 A/B 与全量评测反复验证，才能区分真实收益与机器噪声。当前版本 v2318 在 23/23 通过的前提下把本地成绩从 2552 提升到 2771.08、平台历史最好达到 2740.0622，主要来自 TCG 成本模型驱动的 CSR/中断/TLB 削减、fault-around、ramfs/零页共享、管道/socket 缓冲、FP/FCC 正确性修复与调度器位图等系统性改动。

# 第 10 章 总结与展望

## 10.1 工作总结

本内核以 xv6 为骨架，完成了一个能够运行真实 Linux 用户态程序的双架构宏内核。主要工作可以归纳为五个方面：

1. **启动与硬件抽象**：两套入口、两套页表格式、两套中断控制器与定时器、virtio-blk 的 MMIO 与 PCI 两条路径，以及 VisionFive2/2K1000 的上板分支。
2. **内存管理**：伙伴分配器、页引用计数、COW、懒分配、fault-around、VMA 与用户指针检查；非 KPTI 单页表把陷入路径的页表开销降为零。
3. **进程与线程**：512 项进程表、完整的 fork/clone/exec/wait 家族、线程组与共享 fd 表、信号帧、futex、作业控制与 ptrace；O(1) 位图调度器与哈希睡眠队列。
4. **文件系统**：薄 VFS、ext4（lwext4）、ramfs、procfs/devfs、pipe 与事件对象、dcache 与批量预读；挂载与 bind 语义。
5. **兼容性与性能**：241 个系统调用编号、负 errno、*at 家族与结构体布局；v2318 平台官方 2740.0622、本地官方 2771.08，固定通过型 2094、LTP 1000，23/23 全绿。

## 10.2 经验总结

- **先正确，再快**：所有性能改动都建立在 23/23 通过的基础上；任何引入 panic 或 hang 的版本都不进入交付。
- **用数据说话**：隔离 A/B 能区分"代码收益"与"机器噪声"；官方全量能发现家族之间的相互抵消。
- **尊重基线**：有些基线本身不可达或自相矛盾，识别它们比盲目优化更重要。
- **把架构差异关进笼子**：通用代码只写一份，差异集中在 boot/trap/drive/PTE 四个边界，显著降低了双架构维护成本。
- **错误路径决定稳定性**：大多数崩溃来自"资源不足、并发、异常地址"三类路径，而不是主流程。

## 10.3 未来计划

- **多核**：每核 runqueue、IPI、跨核唤醒与负载均衡；把全局位图拆分为 per-CPU 结构。
- **网络**：接入 virtio-net，补齐 ARP/IP/ICMP/UDP/TCP 的最小可用栈，使 iperf 能跑真实链路。
- **文件系统**：恢复 journaling 或实现轻量日志，增加崩溃一致性测试；加入页缓存回写与更完整的 mmap 共享语义。
- **兼容性**：补齐 `sigaltstack` 递送、futex PI、`io_uring` 基础路径与更多 `*at` 边界用例。
- **可观测性**：把现有的编译期探针整理为运行期 tracepoint，支持按进程/子系统开关，减少调试 `printf` 对串口与性能的干扰。

## 10.4 AI 工具使用说明

本项目仅在研发辅助环节使用 AI 工具，内核运行时不包含任何 AI 推理、外部 API 或在线模型依赖。实际使用的工具、版本、目的与环节如下（详细记录与提示词见独立文档《OSuperBeauty AI 工具使用说明》）：

TABLE: 表 10-1 AI 工具、版本与使用环节
| 工具与版本 | 模型/配置 | 使用目的与环节 | 交互方式与验证 |
| OpenAI Codex CLI v0.169.0 | `deepseek-v4-flash`（provider: deepseek） | 2026-12-14 对 v2199 工作树做独立内核性能审阅，提出可结合的优化项 A27/A28 | 非交互 CLI，只读审阅并输出 Markdown 建议，不直接改文件；人工筛选后做隔离 A/B 与全量回归 |
| Aider v0.86.2 | 主模型 `deepseek/deepseek-chat`，弱模型 `deepseek/deepseek-v4-flash` | 2026-11-30 审查 lmbench 慢/超时的性能回归风险（调度器扫描、RT 节流、COW、页表释放等） | `--chat-mode ask --no-auto-commits --yes`，只输出建议；逐条对照源码和串口日志验证 |
| OpenCode v2.2.7 | DeepSeek V4.1 Flash | 2026-12 代码走读、实验数据核对、设计文档 v2318 逐章审校与交付材料整理 | 多轮对话配合 read/edit/shell 工具；先复现/对照源码，再修改文档或候选树，最后通过编译、23 组全量与平台记录复核 |

**主要提示词或交互方式示例**：

- Codex：`You are an expert OS kernel performance engineer. Analyze the kernel in this directory ... produce a prioritized list of concrete optimization ideas: 1. what is the redundant work, 2. file/function reference, 3. why it helps the scoring cells, 4. estimated gain and risk. Be skeptical ...`；只读输出建议。
- Aider：`Global performance review for lmbench slowness/timeouts in this xv6-like kernel ... Audit the diff for concrete perf regressions on lmbench ... No benchmark filtering/reordering/calibration. Output recommendations only; do not edit files.`
- OpenCode：例如“逐章比对《OSuperBeauty 设计文档》与 v2318 源码，列出与实现矛盾的表述并给出可替换段落，不修改代码和测试”；“汇总各版本本地/平台分组分数，区分宿主噪声与真实回归，给出保留/否决建议”；“按中西部区域赛技术方案检查交付材料，补齐 AI 工具名称与版本、使用环节、主要提示词”。

所有 AI 输出均需人工核对源码、日志与实测数据；涉及共享状态、锁、页表、异常路径的修改由人工逐行审查，并通过官方镜像编译与全量回归。AI 不代替测试 gate，也不直接决定提交。

## 10.5 交付材料与复现

- 仓库 `docs/` 目录包含：设计文档（DOCX/PDF/Markdown）、软件工程规范与代码注释说明、AI 工具使用说明、评测记录。
- 仓库根目录 `Dockerfile` 提供与本地评测一致的编译环境；`README.md` 提供构建、运行、文档索引、第三方组件与演示视频入口。
- 第三方组件、许可证与源码头部声明见 `NOTICE.md`、`LICENSE-GPL-2.0` 与 `LICENSE`。
- 自动评测平台（中西部与华南区域赛-内核实现赛道）历史最好成绩 2740.0622（Accpted），最近有效成绩 2689.2060（2026-12-21 08:17，Accpted）；本地官方 harness v2318 全量 2771.08（23/23、0 panic、LTP 1000）。

# 附录 A 构建与运行

## A.1 工具链

- RISC-V：`riscv64-linux-gnu-gcc` 13.3.0（官方镜像 `/usr/bin`）。
- LoongArch：`loongarch64-linux-gnu-gcc` 13.2.0（官方镜像 `/opt/gcc-13.2.0-loongarch64-linux-gnu/bin`）。
- 模拟器：官方镜像内的 QEMU 10.0.2；宿主 QEMU 6.2 对 LoongArch 支持不完整，不应使用。

## A.2 编译

```bash
make kernel-rv -j$(nproc)
make kernel-la -j$(nproc)
```

编译产物为 ELF 格式的 `kernel-rv` 与 `kernel-la`。提交评测时只提交源码，由官方 harness 在容器内执行 `make all`。仓库根目录提供 `Dockerfile`，基于官方评测镜像 `zhouzhouyi/os-contest:20260510` 自动执行 `make all -j12`，用于复现与评测一致的编译环境：

```bash
docker build -t osuperbeauty-build .
docker run --rm osuperbeauty-build
```

## A.3 运行

```bash
# RISC-V
qemu-system-riscv64 -machine virt -bios default -kernel kernel-rv \
  -m 1G -smp 1 -nographic \
  -drive file=sdcard-rv.img,if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot

# LoongArch
qemu-system-loongarch64 -machine virt -kernel kernel-la -m 1G -smp 1 -nographic \
  -drive file=sdcard-la.img,if=none,format=raw,id=x0 \
  -device virtio-blk-pci,drive=x0 -no-reboot \
  -device virtio-net-pci,netdev=net0 -netdev user,id=net0 -rtc base=utc
```

## A.4 评测

```bash
make test      # RISC-V 全量
make test-la   # LoongArch 全量
```

评测在官方 grader 容器中完成编译、启动、运行与评分；完整日志包括 `eval.log`、RV/LA 双串口输出与 gate JSON。

# 附录 B 关键常量

TABLE: 表 B-1 内核关键常量
| 常量 | 值 | 说明 |
| `NPROC` | 512 | 进程/线程槽位 |
| `NCPU` | 8 | per-CPU 结构上限 |
| `NOFILE` | 256 | 每进程 fd 上限 |
| `NFILE` | 512 | 全局打开文件上限 |
| `NVMA` | 6144 | 每进程 VMA 动态数组最大容量（初始 64） |
| `MAXPATH` | 260 | 路径长度 |
| `PIPESIZE` | 64 KiB | 管道默认容量 |
| `SOCKBUF_SIZE` | 1 MiB | 网络环容量 |
| `UDPQ_DATA` | 32 KiB | UDP 数据报大小 |
| `RAMFS_MAX_NODES` | 131072 | ramfs 节点数 |
| `RAMFS_DATA_LIMIT` | 192 MiB | ramfs 数据上限 |
| `MAX_SIGNALS` | 64 | 信号数量 |
| `FUTEX_HASHSIZE` | 32 | futex 桶数 |
| `wq` 桶数 | 64 | 睡眠队列桶数 |
| `LA_DBLOCK_SIZE` | 128 KiB | LA 堆大页窗口 |
| `LA_MAX_CODE_WIN` | 4 | LA 代码大页窗口数 |
| `B68_SLOTS` | 8 | ext4 b68 缓存槽数 |
| `B68_NPAGES` | 128 | 每 inode 窗口页数（64 KiB/页） |
| `B68_PAGE` | 64 KiB | b68 页大小 |

# 附录 C 系统调用分派表（分类节选）

TABLE: 表 C-1 分派表中的代表性编号
| 编号段 | 代表调用 |
| 0–99 | 早期 UNIX 接口：read、write、open、close、fork、execve、exit、wait4、brk |
| 100–199 | 进程、时间、信号：getpid、setuid、times、uname、clock_gettime、rt_sigaction |
| 200–299 | 线程、同步、扩展：clone、futex、sched_*、set_tid_address、tgkill |
| 300–399 | 文件与目录扩展：openat、mkdirat、unlinkat、statx、getdents64、readlinkat |
| 400–499 | 事件、IPC、网络：socket、bind、listen、accept、sendto、recvfrom、epoll_* |
| 500+ | 其他：process_vm_readv、pidfd_open、openat2、fanotify、io_uring |

完整表项以 `kernel/syscall/syscall.c` 为准。

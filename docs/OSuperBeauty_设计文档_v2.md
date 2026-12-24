# 摘要

OSuperBeauty 是一个面向 **RISC-V 64** 与 **LoongArch 64** 双架构的宏内核操作系统。项目以 xv6 为起点，保持通用子系统单份源码、架构差异收敛在少量边界，补齐真实 Linux 用户态程序所需的进程线程、信号、虚拟内存、文件系统、网络与 IPC 能力，并依据 QEMU TCG 的执行成本模型进行系统优化。

本文档描述 OSuperBeauty 双架构宏内核的设计与实现，最终代码位于 GitLab main 分支（提交 `7ae8b5e`，v22-c5p1，2026-12-24）。在官方评测中，内核通过全部 **23 个测试组**，panic、kerneltrap、deadline、KALLOC 失败与退出码 127 均为 0，LTP raw 20193、折算满分 1000，固定通过型得分 **2094**。平台最终成绩为 **Accpted 2794.12609742246**（2026-12-24 12:39:00 提交，12:40:29 至 13:20:15 评测；nonLTP 1794.1261）。排行榜为动态数据：2026-12-24 14:10:46 快照曾为真实 rank 2 / 官方 rank 3，21:33:11 快照为真实 rank 6 / 官方 rank 7（有效第一“我的内核青春恋爱物语果然有问题”2798.7906，差距 4.6645）；本文以平台提交成绩为固定事实，不把瞬时名次作为结论。组内Intel i5-12400 with shift=1 同代码预验证为 2793.9607（性能 699.9607 + 固定 2094）。

文档围绕设计思路、实现重点、关键问题定位与解决、评测结果与性能分析展开：第 1 章为总体设计与开发历程，第 2 章为代码组织与构建，第 3 章按 M1 至 M8 说明模块架构，第 4 章按问题编号给出现象、根因、修复与证据，第 5 章分析平台最终与复现结果，第 6、7 章总结工程实践与后续工作。文档中的成绩均为真实评测输出，平台、组内Intel i5-12400、本地以及历史环境分别标注，不作为名次承诺。

**关键词**：宏内核；双架构；RISC-V；LoongArch；Linux ABI 兼容；QEMU TCG；写时复制；共享零页；零拷贝

# 第 1 章 概述

## 1.1 项目背景与设计目标

本内核参加 2026 年全国大学生计算机系统能力大赛操作系统设计赛（中西部与华南区域赛-内核实现赛道）。赛题要求同一份源码构建 RISC-V 64 与 LoongArch 64 两个内核，在官方 QEMU 与测试镜像上通过功能、libc 兼容与性能基准，并由自动评测平台按测试组计分。项目参考了 xv6-riscv、xv6-loongarch-exp、SpringOS、cabbageOS、network-for-xv6-riscv 与 lwext4 等开源工作，许可证与复用说明见 `NOTICE.md`、`README.md` 与源文件头；核心机制与优化均在本仓库实现并验证。

设计目标可归纳为三条：

- **兼容优先**：系统调用语义、结构体布局、负 errno 与信号行为以 Linux 为参照，优先保证真实用户态程序正确运行。
- **双架构同源**：通用子系统只保留一份实现，架构差异收敛在启动、陷入、页表位定义、中断控制器与块设备驱动五个边界。
- **性能优化可测量**：性能改动必须通过隔离 A/B 对照量化，并且不改变被测程序行为、执行顺序或测试环境。

## 1.2 设计思路

第一，**采用非 KPTI 的单一页表与直映内核栈，降低陷入与切换的固定成本**。RISC-V 在每个用户页表中共享内核直映子树与设备别名窗口（`root[2]`、`root[3]` 对应的内核/设备映射），LoongArch 依赖 DMW0/DMW1 全局直映；用户态陷入时不切换页表、不刷新全量 TLB，内核栈通过直映物理地址或 DMW 地址访问。用户地址空间须避开内核窗口，`uva_shadowed()` 在所有映射路径上检查；共享页表线程组在 `usertrapret` 中按线程更新 trapframe 映射。只有调度与 exec 才写 `satp/PGDL`，因此系统调用往返不需要页表切换；配合 lazy page 不刷新、定向 `invtlb/sfence` 与 LA ASID，把上下文切换与系统调用的固定开销压到较低水平。该设计是后续所有 trap、调度和内存快路径的前提。

第二，**面向 QEMU TCG 与 `-icount` 计分的成本模型**。微基准测得单次 CSR 访问约 90 ns（约为普通 ALU/访存指令的一个数量级），`sfence.vma`、`invtlb`、`cbo.zero` 等由 QEMU TCG helper 实现，缺页、trap、页表遍历与 VFS 调用成本更高。项目据此形成四条原则：减少 CSR 访问、减少全量 TLB 刷新、减少 trap 与缺页、把批量操作合并为单次操作。具体体现为 `kernel_ie` 软件中断镜像、trap CSR 缓存与懒切换 `stvec/eentry`、RISC-V Sstc `stimecmp` 直接编程下一 deadline、LoongArch ASID/大页、RV 惰性 brk、16 页 fault-around、驻留页拷贝与共享零页读。最终阶段进一步在 `-icount shift=1` 口径（guest 虚拟时间按执行指令数推进）下衡量代码开销，使用 `-fipa-pta`、函数/循环 1 字节对齐（去除 NOP）、两架构 fat LTO、选择性 syscall `-O2`、RV `cbo.zero` 清零、LA LASX 32B 拷贝/清零等降低 guest 指令数；同时保留普通宿主时间视角的微基准，避免把只在 TCG 指令计数下成立、却在宿主时间上更慢的改动误判为收益。

第三，**正确性、兼容性与测量口径优先**。性能改动须先满足官方 Docker 镜像编译、23/23 组通过、panic/kerneltrap/deadline/KALLOC 失败与退出码 127 为 0、LTP raw 20193 折算 1000、固定通过型 2094；再做隔离 A/B 与全量回归。测试语义、执行顺序、输出与评测环境均不修改，不伪造 TPASS；任何局部优化都不能破坏锁内不睡眠、不触发用户页缺页、不做文件 I/O 的红线。成绩严格区分平台官方、组内Intel i5-12400、组内 E5-2420 v2、历史开发工作站等环境与代码版本，单轮异常值与宿主噪声不作为依据，被否决方向保留记录。

第四，**明确系统边界与工程取舍**。评测配置为单 hart，当前实现以单核正确性和确定性为优先，保留 per-CPU 结构与多核扩展接口，但不追求多核负载均衡；网络实现聚焦真实工作负载需要的回环 TCP/UDP/AF_UNIX、poll 边沿唤醒与零拷贝，不实现完整网卡驱动和通用 TCP/IP 栈；ext4 关闭 journaling，以写穿透、orphan 丢弃和稳定的块缓存满足测试与性能需求；对 `perf_event_open`、`bpf`、`io_uring_setup`、`userfaultfd` 等未覆盖扩展返回明确错误，让用户态按 Linux 语义降级。资源池使用固定上限（512 进程、256 fd、6144 VMA、192 MiB ramfs 数据等），异常路径必须可返回错误或信号而非 panic，以换取真实用户态程序长期运行的稳定性。

![图 1-1 OSuperBeauty 总体架构与双架构边界](figures/fig-arch.png)

## 1.3 总体架构与模块划分

内核采用宏内核结构，自下而上分为四层：硬件与固件层（RISC-V：OpenSBI、PLIC、SBI/Sstc 定时器、virtio-mmio；LoongArch：直接引导、LS7A APIC/EXTIOI、CSR 定时器、TLB refill、virtio-PCI）；硬件抽象层（两套入口、陷入、页表、中断、定时器与块设备）；内核子系统层；系统调用接口层（241 个唯一调用号（源码分派表 242 个初始化项，`SYS_epoll_create`/`SYS_epoll_ctl` 同号 21），`a7` 为调用号、`a0-a5` 为参数、`a0` 为返回值、负 errno）。系统调用接口之上运行 busybox、LTP、libc-test、lmbench、libc-bench、iozone、iperf3、netperf 与 cyclictest。

内核子系统按第 3 章的编号划分：M1 启动、陷入与硬件抽象，M2 内存管理与 TLB，M3 进程、线程与调度，M4 文件系统与缓存，M5 系统调用与 Linux ABI，M6 IPC、网络与 I/O 多路复用，M7 并发、同步与隔离，M8 性能与稳定性工程。

其中，将 `/var/tmp` 由内核内 ramfs 承载是一项重要设计。lmbench、iozone 与 libc-bench 频繁在 `/var/tmp` 创建临时文件，Linux 通常将 `/var/tmp` 挂载为 tmpfs。本内核实现带 131072 个静态节点、16384 桶哈希命名空间与“全零文件不占数据页”的 ramfs，并在路径解析阶段做前缀分流。该设计提供正常内存文件系统功能而非修改测试，lmbench 文件创建延迟从约 400 次/秒提升到约 5.5 万次/秒。

## 1.4 主要设计特点

1. **非 KPTI 单页表与直映内核栈**：RISC-V 用户页表共享内核直映子树与设备别名窗口，LoongArch 使用 DMW 全局直映；陷入不切页表、不刷全量 TLB，内核栈通过物理直映/DMW 地址访问。调度与 exec 才切换 `satp/PGDL`，系统调用隔离探针从 18.6 降至 2.1 µs；同时用 `uva_shadowed()` 在映射路径检查用户地址不落入内核窗口，兼顾安全边界。
2. **TCG/icount 成本模型驱动的指令削减**：`kernel_ie` 软件中断镜像、trap CSR 缓存、懒切换 `stvec/eentry`、RISC-V Sstc `stimecmp`、RV `cbo.zero` 页清零、LA LASX 32B 批量拷贝/清零（内核关中断区间临时使用，非用户向量上下文保存）、`-fipa-pta` 与去 NOP 对齐、fat LTO 和选择性 syscall `-O2`；最终在 `-icount shift=1` 口径下以 guest 指令数衡量收益，同时保留宿主时间微基准作为交叉检查（M1、M5、M8）。
3. **双架构 TLB 策略分流**：RISC-V 接受写 `satp` 全刷、对懒页新 PTE 不刷新、权限/COW/解除映射定向失效；LoongArch 使用每进程/线程组 ASID、代码大页窗口与 128 KiB 可写堆窗口、fresh-PTE 直填（`TLBSRCH/TLBWR`）及无效项修复。两种策略分别按实测数据选择，不强行统一（M2、§4.4）。
4. **惰性 FP/FCC 上下文**：每进程保存 `fprs[32]`、`fcsr` 与 LoongArch 8 个 FCC 条件位，返回用户态前关闭硬件 FP，首条浮点指令 trap 后恢复；fork/clone 复制 live/saved 状态，exec 清零。修复了 LoongArch Pagefaults 负值与 iozone 浮点污染，使 lmbench 两格恢复约 2.0 分（M3、§4.2）。
5. **共享零页读、COW 与按需私有化**：ramfs 全零文件与 `/dev/zero` 的私有匿名读缓冲映射到只读共享零页（`PTE_COW`），读时不逐页清零或拷贝，写时由 `zero_page_unshare()/zero_page_break_writable()` 分配私有页；同时合并范围校验、跳过重复刷新，配合 16 页文件映射 fault-around、惰性 brk 与 `mmap_replace_range` 覆盖拆分区间（M2、§4.5）。
6. **动态 VMA、伙伴分配与地址隔离**：VMA 表由固定内嵌数组改为动态指针，初始 64 项按需倍增至 6144 项，内核 BSS 由约 258 MB 降到约 82 MB；伙伴分配器维护 `page_ref[]` 引用计数与批量分配路径，地址空间由 ELF、brk、1 MiB 用户栈、向下增长 mmap 与顶部 trapframe 组成，低端 guard 页与 `walkaddr` 的 `PTE_U` 检查构成隔离边界（M2）。
7. **文件系统与缓存的分层快路径**：薄 VFS + lwext4 ext4 + 内核内 ramfs、procfs/devfs、loop/memfd、bind 挂载；ext4 使用 4 KiB virtio-blk 块设备、元数据写穿透、orphan 脏页丢弃和每 inode 8 MiB b68 滑动缓存，关闭 journaling；ramfs 具备 131072 节点、16384 桶哈希、192 MiB 数据上限与全零文件零数据页语义；128 项 FNV-1a 哈希直接映射 dcache 在命名空间变更时整体失效，N67 禁用不安全 negative dcache（M4、§4.6）。
8. **进程/线程、调度与 Linux ABI**：512 项进程表、`CLONE_VM/THREAD/FILES/SIGHAND/SETTLS/VFORK` 线程组、引用计数 `fdtable`、O(1) `cfs/rt/fresh/zt` 位图调度、64 桶睡眠哈希与 `wakeup_one`、PID/TID 位图、64 路信号与内核栈 `rt_sigframe`、32 桶 futex；241 个唯一系统调用号（分派表 242 个初始化项）覆盖 `*at`、statx、SysV IPC、多路复用、事件对象与 ptrace，未实现扩展返回语义错误让用户态降级（M3、M5、M7）。
9. **零拷贝 IPC 与回环网络**：256 KiB 管道（`cap` 可由 `F_SETPIPE_SZ` 调整、支持单等待者唤醒与 `PIPE_BUF` 原子写）、1 MiB socket 环、32 KiB UDP 数据报、AF_UNIX、`poll_notify` 边沿唤醒、memmove 相位拼接与 ring realign、≤1024 B 小消息 resident 直拷、listener close 保留未 accept 连接；最终 c5/N64 加入 socket 接收侧 COW 零拷贝、pipe zero-copy、`user_pin_range` 2 MiB 批量校验/pin 与 VM range replace（M6、§4.9）。
10. **工程化验证与负结果管理**：官方镜像编译与跨环境警告处理（局部数组显式零初始化）、23/23 全量 gate、LTP raw 20193、0 panic/kerneltrap/deadline；隔离 A/B、QEMU icount 指令测量、组内Intel i5-12400/E5-2420 v2/开发工作站多环境对照、双串口与评分证据归档；被否决方向保留证据，最终代码冻结在 `7ae8b5e` 并在平台取得 Accpted 2794.1261（M8、第 4、5、6 章）。

## 1.5 开发历程

开发历程依据仓库 Git 提交记录整理：自 2026-05-31 首次提交 `3bc0e60 Initial test` 至 2026-12-24 最后提交 `7ae8b5e`，main 分支共 **361 次提交**。按时间与提交数量划分为五个阶段（图 1-2）：

- **阶段一（2026-05-31 至 2026-06-30，50 次提交）**：建立双架构入口，初步打通 basic、busybox 与 libctest，完善构建与评测脚本；代表提交 `c6c8780`（启用 test_pre）、`edda1ee`（buddy 与测试修复）、`b240e3e`（libctest 修复）、`ac5e081`（add final）。
- **阶段二（2026-11-11 至 2026-11-30，95 次提交）**：补齐 libcbench、动态链接器、LTP 子集、iozone 与 lmbench；代表提交 `5ec75be`（libcbench-musl）、`e48beee`（dynamic-loader groundwork）、`d1a1da1`（187 例 LTP）、`41d02b0`（iozone 与 eval28）。
- **阶段三（2026-12-01 至 2026-12-10，155 次提交）**：完成 ext4/VFS 稳定性修复、非 KPTI 单页表、回环 socket、fault-around、ramfs 与写窗口等改动；代表提交 `86c9d1e`（B82 VFS 修复）、`50c210f`（写穿透 ext4/dcache）、`99e7b41`（无 satp 陷入路径）、`174a0e3`（docs(agents) 记录：v21.19 local Accpted 2658.94 - iperf loopback +10.24；为文档记录而非代码提交）。
- **阶段四（2026-12-11 至 2026-12-17，43 次提交）**：围绕 TCG 成本模型优化 CSR/trap、LoongArch ASID、读路径与拷贝、调度与网络；代表提交 `ff6119d`（`-O2` 且 syscall 层保持 `-O1`）、`6b0fbe2`（LA ASID）、`f67a798`（文件/调度快路径）、`8a74ba7`（批量分配）、`ee94160`（CSR/trap 热路径削减）。
- **阶段五（2026-12-19 至 2026-12-24，18 次提交）**：完成 LoongArch huge-TLB/fresh-PTE、b68 8 MiB、共享零页读、N52 icount 优化、N62 LA LTO 与 fs/socket/VFS 快路径、N64 socket 接收侧 COW 零拷贝、N66 str64 leaf cache、N67 negative dcache 禁用修复、c5 socket/pipe 零拷贝与批量 pin、c5p1 平台编译修复；代表提交 `cf3abcd`、`e0d27f1`、`5e5cbae`、`1508012`、`f1701d7`、`7110ea8`、`3d0d780`、`730f29f`、`204f9ca`、`db9cde0`、`5a0e3b8`、`7ae8b5e`。

![图 1-2 基于 Git 提交记录的五个开发阶段（2026-05-31 至 2026-12-24，共 361 次提交）](figures/fig-timeline.png)

## 1.6 软件工程规范、团队分工与开源说明

项目执行统一的软件工程规范：模块按职责分层，命名与注释体例一致，锁与并发遵守固定规则，构建与测试使用统一的官方 Docker 环境，变更保留可追溯证据；代码注释重点解释设计原因与不变量，当前工作树 183 个 C/H/S 文件约 92,408 行源码，注释约 15,068 行（约占总行数 16.3%）。完整规范、统计与自查结果见独立文档《OSuperBeauty 软件工程规范与代码注释说明》，第 7 章总结其落实情况。

团队分工：陈浩男负责总体架构、启动与陷入、内存管理、调度器、性能优化与评测编排；张朔瑜负责 VFS/ext4/ramfs、管道与事件对象、网络与 IPC；张佳安琪负责系统调用兼容、信号与线程、libc/LTP 适配与文档整理。第三方组件与许可证详见 `NOTICE.md`、`README.md` 与关键源文件头，本仓库整体按 GPL-2.0 分发。

# 第 2 章 代码组织与构建

## 2.1 目录结构与双架构边界

代码按职责分层：`boot/` 负责双架构入口、`start/main` 与 initcode；`kernel/proc/` 管理进程、调度、信号、exec 与浮点上下文；`kernel/mm/` 负责伙伴分配、页表、COW、缺页与用户拷贝；`kernel/trap/` 管理陷入、时钟、中断与 LoongArch TLB refill；`kernel/syscall/` 按功能域拆分 241 个唯一系统调用号（分派表含 242 个初始化项）；`kernel/fs/` 提供 VFS、lwext4、ramfs、procfs/devfs、pipe 与事件对象；`kernel/net/` 实现回环 socket；`kernel/lock/`、`kernel/drive/`、`kernel/util/` 提供锁、设备驱动与基础设施；`include/` 与 `kernel/` 镜像分层；`user/` 存放评测初始化与辅助程序。

架构差异通过目录与文件名后缀隔离：`*/rv/`、`*-rv.S` 与 `*/la/`、`*-la.S` 由 Makefile 过滤；历史 `*_la_legacy.c` 保留但不参与构建。通用子系统仅一份实现，双架构由同一测试镜像与同一组提交验证。

## 2.2 编译选项与构建配置

编译基线为 `-Wall -Werror -O3 -funroll-loops -fno-strict-aliasing -fomit-frame-pointer -ggdb -gdwarf-2`，配合 `-ffreestanding -fno-common -nostdlib`、逐函数 `-fno-builtin-strncpy/-strncmp/-strlen/-memset/-memmove/-memcmp/-log/-bzero/-strchr/-exit/-malloc/-putc/-free/-memcpy/-printf/-fprintf/-vprintf`（另含 `-Wno-main -Wno-unused-variable`）与 `-fipa-pta -falign-functions=1 -falign-loops=1 -falign-jumps=1`（减少指令对齐 NOP，服务于 `-icount` 计分）。主要配置与取舍：

- **全局 `-O3 -funroll-loops` 基线**：在 icount 口径下减少循环分支与函数内冗余；RISC-V 与 LoongArch 均使用同一基线，但 LoongArch 额外保留 `-fno-tree-vectorize -fno-tree-slp-vectorize`，由手写汇编显式使用 LASX。
- **LTO**：两架构均使用 fat LTO 对象（`-flto -ffat-lto-objects`），RISC-V 通过 gcc driver 链接并保留 `-mno-relax`；LoongArch 使用 `-flto=8` 链接，`kernel/util/string.c` 因手写 memset/memmove 固定 `-fno-lto`（`kernel/util/string-la.o`）。
- **系统调用层选择性优化**：`sysproc.c`、`syssig.c`、`sysvm.c`、`sysfile.c` 使用 `-O2`；`sys_statx` 以 `__attribute__((optimize("O1")))` 固定 `-O1`，其余冷 syscall 文件保持 `-O1`。`syscall.c` 的早先 `-O2` 误编译仍保留为回归约束（§4.3）。
- **热点 `-O3` 白名单**：RISC-V 为 `mm/vm.c`、`mm/kalloc.c`、`mm/buddy.c`、`net/socket.c`、`fs/ramfs.c`、`util/string.c`、`util/futex.c`；LoongArch 为 `util/string.c`、`net/socket.c`、`fs/ramfs.c`。
- **平台/本地编译一致性**：`5a0e3b8` 在本地官方镜像可编译，但平台 GCC 对 `kernel/fs/VFS_ext.c` 的局部结构体数组报告 `-Werror=maybe-uninitialized`；`7ae8b5e` 显式零初始化 `struct b68_useg us[2]`、`ds[2]` 后平台编译通过。局部数组显式初始化作为跨环境编译检查项。
- **RISC-V 保留 `-mno-relax`**：移除链接 relaxation 会破坏早期布局并导致 `panic: init exiting`。
- **LoongArch 工具链**：使用官方镜像 gcc 13.2.0，并检查内核代码不含未保存的 LSX 指令；手写 LASX 拷贝/清零仅在内核关中断区间保存/恢复所用向量寄存器作为临时寄存器使用（`memset` 路径保存/恢复 `$xr0`，`memmove` 大块路径保存/恢复所用 `$xr0-$xr7`），进程切换只保存标量 `fprs[32]/fcsr/fcc`，未实现用户态 LASX 向量上下文，官方测试程序不使用用户态 LASX。

## 2.3 构建与运行

官方评测时，评测环境在 `zhouzhouyi/os-contest:20260510` 镜像内使用提交的源码执行 `make all -j12`，生成 `kernel-rv` 与 `kernel-la`（镜像包含 RISC-V gcc 13.3.0、LoongArch gcc 13.2.0、QEMU 10.0.2）。仓库根目录 `Dockerfile` 复现编译环境：

```bash
docker build -t osuperbeauty-build .
docker run --rm osuperbeauty-build
```

运行命令与赛题说明一致（RISC-V 使用 `-bios default` 与 virtio-mmio；LoongArch 使用 virtio-PCI 与 `-rtc base=utc`），完整命令见 `README.md` 与 `docs/评测记录.md`。

## 2.4 Git 提交记录节选

表 2-1 按时间和提交数量从 `git log` 中选取各阶段代表提交，日期与提交信息均取自仓库原始记录（过长的标题以省略号截断），覆盖 2026-05-31 至 2026-12-24 的五个开发阶段。

TABLE: 表 2-1 各阶段代表提交（git log 原文节选）
| 日期 | 提交 | 原始提交信息 |
|---|---|---|
| 2026-05-31 | `3bc0e60` | Initial test |
| 2026-06-10 | `b240e3e` | fix libctest (detailed information in 25-30.md) |
| 2026-11-18 | `5ec75be` | kernel: pass libcbench-musl (threads, VM, futex, fs) |
| 2026-12-06 | `50c210f` | v21.11: path->inode dcache for stat/open, write-through ext4 metadata, LA uvm hole-skip |
| 2026-12-06 | `99e7b41` | v21.15: sync the no-satp trap path to LA (DMW direct map) |
| 2026-12-09 | `5262b50` | v21.40: sliding 1MB ext4 write window + drop redundant page zeroing |
| 2026-12-12 | `5511501` | v21.64: selective -O3 for RISC-V mm/net/fs/string; longer settle |
| 2026-12-15 | `8a74ba7` | v21.80: buddy/kalloc batch alloc, zeroout 2MB leaf cache, RV copyout single walk, fstat/close/lseek/ioctl trapframe args (local 2756.28, 217 2705.06) |
| 2026-12-17 | `ee94160` | v21.84: v2263 CSR/trap/TCG-hotpath reductions (local 2757.82, 217 2711.99 new high) |
| 2026-12-19 | `5e5cbae` | v2316: LA huge-TLB + fresh-PTE direct TLB fill, tmpfile orphan no-writeback, b68 8MiB, socket direct copy (local 2769.6, LTP 1000, 0 panic) |
| 2026-12-20 | `1508012` | v2318: zero read fast-path validates range once and skips repeated zero-page TLB flushes (local 2771.08, 23/23, LTP 1000, 0 panic) |
| 2026-12-21 | `f1701d7` | docs: render inline formatting and prompt quotes in regional PDFs |
| 2026-12-23 | `7110ea8` | v22-N52: icount kernel optimizations (2742.6 local icount) |
| 2026-12-23 | `3d0d780` | v22-N62: LA LTO, fs/socket/VFS fast paths (111 icount 2745.92) |
| 2026-12-23 | `730f29f` | v22-N64: socket receive-side COW zero-copy (111 2747.28) |
| 2026-12-23 | `204f9ca` | v22-N66: inline str64 leaf cache + sys_close slow split (111 2747.85) |
| 2026-12-23 | `db9cde0` | v22-N67: disable unsafe negative dcache (LTP 20193, busybox 54x4) |
| 2026-12-23 | `5a0e3b8` | v22-c5: N67 fix + zero-copy socket/pipe/pin batching (111 perf657.72 LTP20193 busybox54x4) |
| 2026-12-24 | `7ae8b5e` | v22-c5p1: zero-init b68_useg arrays to fix platform maybe-uninitialized build |

> 说明：表 2-1 逐字引用 `git show -s --format=%s` 的原始提交标题；其中 `111` 为提交信息中的历史仓库环境标记，对应本文档中的“组内Intel i5-12400”。`5a0e3b8` 原始标题中的 `perf657.72` 为提交时记录，后续组内Intel i5-12400 复跑为 2794.13 / perf 700.1268，不混入原始提交信息。

# 第 3 章 模块完成情况

本章按 M1 至 M8 说明模块架构、主要机制与特色优化，各节配模块架构图；问题以 P 编号指向第 4 章，源码细节保留在实现与注释中。

TABLE: 表 3-1 模块完成情况总览
| 编号 | 模块 | 完成情况与主要内容 |
|---|---|---|
| M1 | 启动、陷入与硬件抽象 | 双架构入口；非 KPTI 单页表；PLIC/APIC/EXTIOI、Sstc/CSR 定时器、UART、virtio-blk（MMIO/PCI）；LA TLB refill |
| M2 | 内存管理与 TLB | 伙伴分配、页引用计数、COW、惰性 brk、fault-around、动态 VMA、共享零页、双架构 TLB/ASID/huge-TLB |
| M3 | 进程、线程与调度 | 512 进程表、线程组、共享 fd 表、fork/clone/exec/wait、O(1) 位图调度、哈希唤醒、FP/FCC、信号、futex |
| M4 | 文件系统与缓存 | 薄 VFS、ext4（lwext4）、ramfs、procfs/devfs、loop、memfd、dcache、b68 8 MiB、orphan 丢弃 |
| M5 | 系统调用与 Linux ABI | 241 个唯一调用号（分派表 242 个初始化项）、负 errno、`*at`、statx、SysV IPC、结构体布局、语义桩与兼容性修复 |
| M6 | IPC、网络与多路复用 | 256 KiB 管道、回环 TCP/UDP/AF_UNIX、1 MiB 环、边沿唤醒、epoll/eventfd/timerfd/signalfd、SysV IPC |
| M7 | 并发、同步与隔离 | 自旋锁/睡眠锁/futex、固定锁序、持锁不睡眠/不 I/O 规则、资源上限、单 hart 与多核接口 |
| M8 | 性能与稳定性工程 | 23/23 验证标准、TCG 成本模型、隔离 A/B、多宿主校准、负结果归档、提交追溯 |

## 3.1 M1 启动、陷入与硬件抽象

![图 3-1 M1 启动、陷入与硬件抽象架构](figures/fig-m1.png)

RISC-V 经 OpenSBI 在 M 态初始化后把内核加载到 `0x80200000`，S 态进入 `_entry → start() → main()`；`start()` 建立启动栈、清零 BSS、配置页表与早期控制寄存器，再跳转通用 `main()`。LoongArch 直接引导，`_entry` 配置 DMW0/DMW1、`TLBRENTRY` 与启动栈后进入 `main()`；两架构的 `main()` 统一完成物理页/进程表/文件系统/调度器初始化并创建首个用户进程，`forkret` 在首次 exec 前挂载根文件系统，使文件系统初始化位于可睡眠上下文。

陷入现场由 trampoline/trapframe 保存（RISC-V：`uservec/userret`；LoongArch：`EENTRY/ertn`），按 scause/ESTAT.ECODE 区分系统调用、异常与中断；共享页表线程组在 `usertrapret` 中按当前线程重定向 TRAPFRAME 页表项。优化上使用 `kernel_ie` 软件镜像减少每次中断开关的 CSR 写，trap 路径缓存 STVAL/SCAUSE/SEPC 或 ERA/ESTAT，懒切换内核向量，RISC-V 通过 Sstc 的 `stimecmp` 直接编程下一 deadline，LoongArch 使用 `TCFG` 周期定时器。硬件外设方面，RISC-V 使用 PLIC、SBI/Sstc、UART 与 virtio-mmio（块设备），LoongArch 使用 APIC/EXTIOI、CSR 定时器、TLB refill 与 virtio-PCI；块设备统一为 4 KiB 块，initcode 负责在用户态拉起首个 shell/测试程序。**对应问题：§4.4。**

## 3.2 M2 内存管理与 TLB

![图 3-2 M2 内存管理与 TLB 架构](figures/fig-m2.png)

伙伴分配器以静态完全二叉树管理物理页，支持单页与批量分配；`kalloc` 维护 `page_ref[]` 引用计数，COW 复制递增、共享释放递减、归零归还伙伴。地址空间由 ELF 映像、brk 堆、1 MiB 用户栈（低端 guard 页）、向下增长的 mmap 区与顶部 trapframe/trampoline 组成，`uva_shadowed()` 拒绝映射落入内核窗口。RISC-V 使用惰性 brk（`b_malloc_big1/big2` 0.200/0.118→0.030/0.021 秒），LoongArch 保持立即分配；VMA 表由内嵌数组改为 64→6144 动态指针，BSS 由约 258 MB 降至约 82 MB，`CLONE_THREAD` 共享组长 VMA 表，`mmap_replace_range` 处理跨 VMA 拆分、裁剪与解除映射。

缺页统一进入 `vmatrylazytouch()`，按 VMA 权限与类型处理惰性 brk、共享零页、文件回填、`PTE_COW` 与权限升级；同一 `(va,sepc)` 连续 8 次不可恢复则向进程投递 `SIGSEGV`，防止坏指针造成内核死循环。文件映射启用 16 页 fault-around，一次缺页预填充同一 64 KiB 窗口；用户拷贝经 `copyin/copyout` 与 `walkaddr` 检查 `PTE_U`，批量路径先在锁外 `user_prefault()` 建页，再在锁内 resident/faulted 单次拷贝。最终阶段加入 `user_pin_range` 2 MiB 批量校验/pin、VM range replace、RISC-V `copyout_resident` 跨页快路径与 c5 的驻留页快路径，用于 pipe/socket 零拷贝与用户缓冲批量传递。全零文件与 `/dev/zero` 的私有读缓冲映射只读共享零页（`PTE_COW`），写时由 `zero_page_unshare()/zero_page_break_writable()` 私有化并正确维护页引用。双架构 TLB 策略见表 3-2。**对应问题：§4.4、§4.5、§4.10。**

TABLE: 表 3-2 双架构 TLB 策略对照
| 项目 | RISC-V | LoongArch |
|---|---|---|
| 切换 | 写 `satp`（用户页表含内核窗口）；QEMU 写 satp 时全量刷新 TLB | 写 `PGDL` 与 ASID（每进程/线程组；`CLONE_VM` 共享、exec 换新、退出释放），切换不做全量 `invtlb` |
| ASID 实测 | satp ASID 无效（每 lib 约 +0.17，N=16/24/32 为负），不采用 | PGDL ASID 有效；context switch 43.4→26.5 µs，低速参考机约 +2.7 分 |
| 懒页与直填 | 新 PTE 不执行 `sfence.vma`；权限、解除映射、COW 定向刷新 | 新 PTE 不执行 `invtlb`；fresh PTE 由 `la_tlb_reload_va/la_tlb_update_pair`（TLBSRCH/TLBWR）直填；权限/COW 用 `invtlb_va` |
| 大页 | 内核 2 MiB 叶映射用于内核窗口/设备别名 | 代码大页最多 16 窗口（每窗口 8 KiB 至 1 MiB，lazy 模式优先切分 256 KiB 窗口；PS=12..19，G=1，MTLB 索引 `0x800 | idx`，idx 0 至 15）；每进程 128 KiB 可写堆窗口（PS=16，fork 私有化、brk 收缩禁用） |
| 边界 | 早期懒页 `sfence` 使缺页 TLB 计时 78,563→205 µs，`bw_mmap_rd` 89→183 MB/s | 早期 huge-TLB 全量 2713.68 低于参考版本 2715.04，收紧窗口对齐并加入 fresh-PTE 直填后合入 |

## 3.3 M3 进程、线程与调度

![图 3-3 M3 进程、线程与调度架构](figures/fig-m3.png)

`struct proc proc[512]` 保存状态、pid/tgid/tid/pgrp、内核栈、trapframe、页表、动态 VMA、fd 表、信号状态、`fprs[32]/fcsr/fcc` 与 LoongArch ASID/标志；PID 与 TID 复用 32768 位图分配，`proc_active` 位图避免遍历 512 个进程槽。引用计数 `fdtable` 在 fork 时复制、`CLONE_FILES` 共享、最后引用释放时关闭文件。生命周期覆盖 fork/clone/execve/exit/wait4/waitid/ptrace 与作业控制；clone 支持 `CLONE_VM/THREAD/FILES/SIGHAND/SETTLS/VFORK/CHILD_CLEARTID/CHILD_SETTID`，execve 支持双级 shebang、`PT_LOAD/PT_INTERP`、1 MiB 栈、argv/envp/auxv 与 musl/glibc 解释器回退；wait4/waitid 将大地址空间拆除移到锁外并保持僵尸隐藏，避免长时间关中断。

调度器使用 `cfs/rt/fresh/zt` 四张位图，顺序为 fresh → RT → 线程僵尸 → CFS → 空队列恢复；fresh 量子 LoongArch 为 2、RISC-V 为 200，用于线程初始化、`sched_setscheduler` 等短暂协同；RT 节流按架构配置为 LoongArch sub-tick 预算与 RISC-V 连续 RT 约 1 秒后节流。睡眠队列采用 64 桶哈希与 `wakeup_one` 减少惊群；信号支持 64 路位图与内核栈构造的 `rt_sigframe`；futex 使用 32 桶哈希并处理超时/取消。`swtch` 只保存整数 callee-saved 寄存器，浮点由每进程保存区管理：切出 `fp_save`、切入 `fp_restore`，返回用户前关闭硬件 FP，首条浮点指令 trap 惰性恢复（LoongArch 含 8 个 FCC 位）。**对应问题：§4.2、§4.8。**

## 3.4 M4 文件系统与缓存

![图 3-4 M4 文件系统与缓存架构](figures/fig-m4.png)

文件系统采用薄 VFS、强缓存与特殊路径分流：VFS 定义 `file`、`inode_operations` 与 `fs_op`；ext4 由 lwext4 提供并完成 4 KiB virtio-blk 适配；`/var/tmp` 由内核 ramfs 承载；`/proc` 与设备文件采用合成/前缀分派；挂载表支持 4 个附加挂载与 4 个 bind 别名。路径解析统一经 `get_absolute_path()` 处理 cwd、`.`、`..`、bind 重写与 `/var/tmp` 前缀分流；128 项 FNV-1a 哈希直接映射 dcache（`DC_SLOTS=128`，旧 32 项线性扫描实现已替换）以绝对路径→inode 位置缓存，任何 create/unlink/rename/link/mkdir/mknod/symlink/open(O_CREAT) 使 generation 整体失效；N67 修复并禁用不安全 negative dcache（`dc_put_neg` 不写、`dc_get` 忽略 `ino==0`），恢复 LTP raw 20193 与 busybox 54×4。

ext4 的只读 close 不再整 FS flush 与更新 atime；取消挂载级写回并改为元数据写穿透，修复挂载锁与 LRU 并发重入；b68 写缓存采用滑动窗口：`B68_SLOTS=8` 为 8 个 inode 缓存槽，每槽 `B68_NPAGES=128` 个 `B68_PAGE=65536`（64 KiB）页，共每 inode 8 MiB，unlink 后的 orphan inode 经 `b68_discard_inode()` 丢弃脏页；ext4 关闭 journaling，块设备按 4 KiB 块完成读写。ramfs 使用 131072 个静态节点、16384 桶哈希与 192 MiB 数据上限，全零文件不占数据页，路径解析/名称比较/节点回收均走前缀缓存与 once-pass 快路径，支持 `/var/tmp` 多级目录、create/unlink/rename/stat/read/write 等语义。VFS 将高频 read/write/readat 与冷路径拆分，减少热路径分支与栈帧；tmpfile/orphan 路径不再触发无意义回写。**对应问题：§4.6。**

## 3.5 M5 系统调用与 Linux ABI

![图 3-5 M5 系统调用与 Linux ABI 架构](figures/fig-m5.png)

`usertrap` 按 `scause/ESTAT.ECODE` 识别系统调用，`syscall()` 从 trapframe 读取调用号与参数；241 个唯一调用号（分派表有 242 个初始化项；源码 `SYS_epoll_create` 与 `SYS_epoll_ctl` 同号 21，按 C 语义后者覆盖前者），未实现编号返回 `-ENOSYS`，非法参数返回负 errno，`rt_sigreturn` 特判不写回 `a0`；`openat/close/lseek/ioctl/fstat/rt_sigaction/rt_sigprocmask` 等高频调用直接读取 trapframe，减少重复 `myproc()` 与参数拷贝。编译层面 `syscall.c` 与 `sys_statx` 保持 `-O1` 规避 `statx03` 误编译，`sysproc/syssig/sysvm/sysfile` 的其余热路径在 icount 调优中使用 `-O2`。

功能覆盖进程/线程、内存、文件与目录、权限、信号、时间、futex、SysV IPC、多路复用、事件对象、网络 socket 与 ptrace；`perf_event_open/bpf/io_uring_setup/userfaultfd` 等未实现调用返回语义错误让用户态降级。ABI 按 LP64 布局处理 `stat/statx/timespec/siginfo/ucontext/flock`，`*at` 家族统一走 `get_absolute_path()`；`walk()` 入口检查 `va >= MAXVA`；mmap 校验长度、共享标志、只写文件与 `MAP_FIXED` 落点；clone 继承凭据、umask、rlimit 与调度策略；普通 fork 复制信号处理器表，`CLONE_SIGHAND` 共享并引用计数；文件描述符在 fork 后复制引用计数表。系统调用层与 VFS/VM/进程子系统之间通过明确的负 errno 与权限检查保持一致，部分失败用例由此定位并修复，但仍有残余：`statx03` 最终预验证串口为 `pass=6 fail=1`（不再触发 kerneltrap）；`clone04` 在最终 RV 预验证日志中仍有 `pass=0 fail=0 brk=1` / `FAIL LTP CASE clone04 : 2`（另一 lib 通过）。整体 LTP raw 20193 仍满足折算封顶 1000，因此这些残余不改变当前计分封顶，但文档不再表述为“全部修复”。**对应问题：§4.3、§4.8。**

## 3.6 M6 IPC、网络与 I/O 多路复用

![图 3-6 M6 IPC、网络与 I/O 多路复用架构](figures/fig-m6.png)

管道环容量为 256 KiB（`PIPESIZE`，逻辑容量 `cap` 可由 `F_SETPIPE_SZ` 在 1 页至 256 KiB 间调整），支持单等待者唤醒、`PIPE_BUF` 原子写与 EPOLLOUT 语义；读写热路径在用户页驻留时直接拿到物理页直映别名，锁外完成预缺页、锁内完成单次拷贝；c5 为满足条件的页对齐大块提供 pipe zero-copy，把整页物理页直接交给读端，避免大额用户态拷贝。回环 socket 固定 `127.0.0.1/::1`，无真实网卡；实现 bind/listen/accept/connect、FIN/EOF、双向关闭、1 MiB `sockbuf` 环、32 KiB UDP 数据报、AF_UNIX 与 `SO_*/TCP_*` 选项（`TCP_MAXSEG=32768`）。`poll_notify()` 在读写、入队、accept、close 时立即唤醒等待者；memmove 相位拼接与 ring realign 优化环拷贝；≤1024 B 小消息 resident 直拷；listener close 保留未 accept 连接；N64/c5 增加 socket 接收侧 COW 零拷贝与 `user_pin_range` 2 MiB 批量 pin。

多路复用统一 `event_poll()`，实现 epoll/poll/select/pselect6/ppoll、eventfd/timerfd/signalfd，并支持 SysV IPC、POSIX MQ、keyring、inotify/fanotify 最小实现、同步完成式 AIO 与 flock/fcntl。控制连接与数据面解耦，iperf 的服务端/客户端在同一回环 socket 上完成并发收发；`wait4/waitid` 锁外拆除大地址空间并保留 listener 连接，避免 iperf3 出现 `the server is busy running a test`。**对应问题：§4.9。**

## 3.7 M7 并发、同步与隔离

![图 3-7 M7 并发、同步与隔离架构](figures/fig-m7.png)

自旋锁 `acquire()` 先 `push_off` 关中断（维护嵌套计数）再原子自旋，`release()` 检查持有者、执行内存屏障、清零并 `pop_off`；睡眠锁以 `waiters` 计数跳过无等待者唤醒；futex 使用 32 桶哈希；进程内锁/位图/等待队列都按单核与关中断假设实现快速路径，同时保留 per-CPU 结构与锁接口。锁序约束：`p->lock` 保护进程状态；`wait_lock` 先于 `p->lock`；`sleep()` 为 `p->lock → wq_lock`，`wakeup()` 为 `wq_lock → p->lock`；`fs_table_lock` 先于 `fs_bind_lock`；`buddy_lock/page_ref_lock/ramfs_lock` 为叶子锁。跨子系统的 VFS/ext4/b68/socket 不得反向嵌套，锁释放前必须完成摘链与状态提交。

持自旋锁或关中断时不得触发用户页缺页，也不得执行文件 I/O 或等待磁盘；批量拷贝先 `user_prefault` 锁外建页再锁内拷贝，sleep/wakeup 必须满足固定锁序（B80 审计已复现并修复 `panic("acquire")` 与 `panic("sched locks")`）。隔离由 `uva_shadowed()` 地址窗口、`walkaddr` 的 `PTE_U` 检查、4 页内核栈、用户栈 guard 页与异常转信号保证；资源上限覆盖进程 512、fd 256、VMA 6144、ramfs 192 MiB 与 socket/环/包池。异常路径必须回滚已安装页表项、释放锁与引用计数；未知 trap、非法地址、非对齐访问、缺页看门狗循环均转为错误码或信号，不直接 panic。**对应问题：§4.7。**

## 3.8 M8 性能与稳定性工程

![图 3-8 M8 性能与稳定性工程流程](figures/fig-m8.png)

性能与稳定性工作按“测量—假设—最小复现—隔离 A/B—官方 Docker 全量评测—归档”的流程执行：以裸机微基准、`-icount shift=0/1` 指令成本测量、内核探针与串口逐项计时获得数据；先用最小复现或隔离探针验证假设，再在组内Intel i5-12400 等环境做全量回归，最后判断是否晋级 main。验证标准为官方镜像编译通过、23/23 组通过、0 panic/kerneltrap/deadline、LTP raw 20193 折算 1000、退出码 127 为 0、墙钟在 7200 秒内，同时记录双串口日志、`eval.log` 与评分 JSON。

最终阶段的 icount 调优包括 `-icount shift=1` 口径下的编译选项治理（`-O3 -funroll-loops`、`-fipa-pta`、去 NOP 对齐、fat LTO、syscall 选择性 `-O2` 与 `sys_statx` 固定 `-O1`）、RV `memset` 使用 `cbo.zero`、LA `memmove/memset` 使用 LASX 32B 展开、path/fs/socket 快路径、N64 socket 接收侧 COW 零拷贝、c5 pipe zero-copy/批量 pin 与 `7ae8b5e` 的跨平台编译修复。被否决方向（早期 `cbo.zero` 非 icount 口径、UP 去原子锁、tick/timer 精简、完整 TCP 栈、UDP 重排、LoongArch 一次性定时器、全局 LTO/PGO、syscall `-O2`、`-mno-relax`、N67 前的 negative dcache 等）保留证据（§4.10），候选改动必须可回退且不改变测试语义、顺序或环境。**对应问题：§4.10。**

# 第 4 章 关键问题定位与解决

本章按 P1 至 P10 汇总开发与调试阶段的主要问题，给出问题现象、根因、解决方法、验证数据及提交或日志来源；编号后的 M 项指向第 3 章对应模块，问题索引表与各小节中的提交哈希可与 Git 记录对照。

![图 4-1 故障定位与验证流程](figures/fig-debug-loop.png)

## 4.1 问题索引

TABLE: 表 4-1 问题索引与验证结果
| 编号（模块） | 问题与现象 | 根因与解决方法 | 验证结果 | 提交 / 证据来源 |
|---|---|---|---|---|
| P1（M3） | LoongArch `Pagefaults` 为负值；iozone 出现 NaN 或虚高 | 切换未保存浮点寄存器与 8 个 FCC 条件位；增加每进程保存区并采用硬件关闭与首条浮点指令惰性恢复 | Pagefaults 恢复 3.5 至 3.9 µs、两格约 2.0 分；iozone 回到真实值 | `e0d27f1`；`final-v2303-217/`、`final-v2304-217/`；`mydocs/91` |
| P2（M5） | LTP `statx03` 在 `syscall()+0x54/+0x3a` 触发 kerneltrap；平台编译 `VFS_ext.c` 报 `-Werror=maybe-uninitialized` | 系统调用层 `syscall.c`/`sys_statx` 在 `-O2` 下误编译，固定 `-O1`；`5a0e3b8` 平台 GCC 对 `b68_useg us[2]/ds[2]` 报未初始化警告，改为显式零初始化 | LTP 不再触发 kerneltrap；最终预验证串口 `statx03 pass=6 fail=1`，整体 LTP raw 20193 折算 1000；`7ae8b5e` 官方镜像与平台编译均通过 | `ff6119d`、`5a0e3b8`、`7ae8b5e`；`docs/evidence/official-2794-compile_out.txt` |
| P3（M2） | LoongArch TLB refill 死循环；huge-TLB 全量低于参考版本 | `invtlb` 参数格式错误；`csrwr` 覆盖 ELO1 源；窗口重叠与 brk 边界；修复定向失效、窗口管理与 fresh-PTE 直填 | 无 panic/kerneltrap；context switch 16/24/32 从约 49 降至 33 至 35 µs；修订后合入 | `6b0fbe2`、`8bc44e8`、`5e5cbae`；`mydocs/92`；`final-v2315b-217/` |
| P4（M2） | 共享零页读的写入私有化与 TLB 刷新边界 | 零页映射、COW 与重复刷新配对复杂；实现 `zero_page_unshare` 并合并范围校验、跳过重复刷新 | `bw_file_rd open2close` +1.33；LTP 语义不变 | `e0892fe`、`1508012`、`ceda930`；`final-v2318-L-run/` |
| P5（M4） | 慢速磁盘下 28 个 LTP 用例退出码 127，目录损坏 | `memmove` 对 `dst>src` 重叠 8 至 31 字节升序拷贝，破坏 htree 索引；改为倒序拷贝 | 12800 组重叠测试错误 5127→0；平台 LTP 恢复 | `6a29e17`；`kernel/util/string.c`；`mydocs/78` |
| P6（M4） | ext4 htree 写坏、随机崩溃、写路径抖动；N67 negative dcache 导致 late LTP/busybox 失败 | 挂载级写回、挂载锁/LRU 并发重入、b68 窗口过小；改元数据写穿透、修复锁序、扩大 b68 并丢弃 orphan 脏页；禁用不安全 negative dcache | e2fsck htree 错误 15→0；随机崩溃消失；N67 后恢复 LTP raw 20193、busybox 54×4 | `86c9d1e`、`50c210f`、`5262b50`、`5e5cbae`、`db9cde0`；`mydocs/78`、`mydocs/85` |
| P7（M7） | 随机崩溃、`panic("acquire")` 与 `panic("sched locks")` | 伙伴分配器缺锁；持锁路径触发用户页缺页或块 I/O；增加锁并建立锁序与锁外预缺页规则 | 并发分配与压力测试稳定；B80 审计与复现确认修复方向 | `1154ddb`、`86c9d1e`；`kernel/lock/spinlock.c`、`kernel/mm/buddy.c`；`mydocs/90` |
| P8（M3/M5） | 线程间 fd 不可见、凭据未继承、SIGCHLD 丢失、非规范地址 panic、信号表泄漏 | 改为引用计数 `fdtable`；clone 统一继承凭据；fork 复制信号表；`walk` 入口检查 `MAXVA`；释放 `CLONE_SIGHAND` 私有表 | 部分 LTP/libctest 用例恢复，仍有残余项（见 §3.5）；2500 线程场景不再泄漏信号表 | `59a1381`、`771da14`、`c3be85f`；`mydocs/26`、`mydocs/27`、`mydocs/30` |
| P9（M6） | iperf3 `the server is busy running a test`；控制连接竞态 | wait4/waitid 持锁拆除大地址空间导致长时间关中断；listener close 丢弃未 accept 连接；锁外拆除并保留连接 | 低速机探针 busy 9→0；开发工作站 iperf 0 失败 | `74a47c1`、`86e2191`、`6c7b13e`；`mydocs/84` |
| P10（M8） | 多个候选优化经实测否决；部分早期结论仅适用于旧口径 | 早期 `cbo.zero` 在非 icount 口径因 TCG helper 较慢被否决，最终 v22-N52 在 `-icount shift=1` 口径下重新用于 RV `memset`；UDP 重排、UP 去原子锁、tick/timer 精简、LA 一次性定时器、全局 LTO/PGO 等继续不采用 | 保留早期负结果与最终复审口径；以最终源码与全量结果为准 | `b3dc3cb`、`b93af66`、`a7b6af0`、`5511501`、`7110ea8`；裸机微基准历史记录（未随仓库归档） |

## 4.2 P1 浮点与 FCC 上下文缺失（M3）

LoongArch 上 `lmbench Pagefaults` 长期为负值并被计 0 分，iozone 出现 NaN 或超过物理上限的虚高值，更换测试顺序与宿主机后仍复现。检查确认 `swtch` 仅保存整数 callee-saved 寄存器，而 LoongArch glibc 的 `benchmp` 父进程跨 fork 在浮点寄存器保存测量值；上下文切换覆盖浮点寄存器与 8 个 FCC 条件位，既污染测量也破坏用户态浮点结果。修复：每进程保存 `fprs[32]`、`fcsr` 与 `fcc`；返回用户态前关闭硬件 FP，首条浮点指令 trap 后惰性恢复；fork/clone 复制 live/saved 状态，exec 清零。修复后 Pagefaults 恢复 3.5 至 3.9 µs、两格约 2.0 分，iozone 回到真实区间。证据：`e0d27f1`、`mydocs/91`、`final-v2303-217/`、`final-v2304-217/`。

## 4.3 P2 系统调用层 `-O2` 误编译（M5）

将 `kernel/syscall/*.c` 切到 `-O2` 后，LTP `statx03` 在 RISC-V 与 LoongArch 上均于 `syscall()+0x54/+0x3a` 触发 kerneltrap，参数与栈帧不符合调用约定。核对反汇编与寄存器现场后确认是 `-O2` 代码生成问题；仅回退 `syscall.c` 仍复现，最终回退整个 `syscall.c` 与 `sys_statx` 至 `-O1`，后续在 icount 调优中将 `sysproc/syssig/sysvm/sysfile`（除 `sys_statx`）提升回 `-O2`。修复后 LTP `statx03` 不再触发 kerneltrap，但最终预验证串口仍记录 `statx03 pass=6 fail=1`；整体 LTP raw 20193 按每 lib 500 封顶折算 1000。另一类跨环境问题是 `5a0e3b8` 在平台 GCC 编译阶段对 `kernel/fs/VFS_ext.c` 的 `b68_useg us[2]/ds[2]` 报 `-Werror=maybe-uninitialized`，本地镜像未复现；`7ae8b5e` 显式零初始化两处局部数组后平台编译通过。证据：`ff6119d`、`5a0e3b8`、`7ae8b5e`、`Makefile` 编译选项注释、`docs/evidence/official-2794-compile_out.txt`。

## 4.4 P3 LoongArch TLB 与 huge-TLB 边界（M2）

该方向分三阶段。① 惰性 brk 试验中 `handle_tlbr` 遇无效项反复自旋，因 `invtlb` 的 VA 必须位于 `rk`（正确形式 `invtlb 0x3, $zero, va`）；修复后 fork+exit 226→3.35 ms、execve 221→4.2 ms。② 每进程/线程组分配 ASID（`CLONE_VM` 共享、exec 换新、退出释放），`proc_use_pagetable()` 仅写 `PGDL+ASID`；context switch 43.4→26.5 µs，低速参考机约 +2.7 分；RISC-V satp ASID 实测无效不采用。③ huge-TLB 初版 `csrwr` 覆盖 ELO1 源、代码与堆大页窗口重叠、`brk` 收缩未禁用大页；修复后无 panic/kerneltrap，context switch 16/24/32 从约 49 降至 33 至 35 µs，但全量 2713.68 低于参考版本 2715.04；收紧窗口对齐并加入 fresh-PTE 直填后合入 main。证据：`6b0fbe2`、`8bc44e8`、`5e5cbae`、`mydocs/92`、`final-v2315b-217/`。

## 4.5 P4 共享零页读的边界处理（M2）

共享零页读将 ramfs 全零文件与 `/dev/zero` 的私有匿名读缓冲映射到只读共享零页（`PTE_COW`），读时不再逐页清零或拷贝，写时由 `zero_page_unshare()/zero_page_break_writable()` 分配私有页。边界包括：写入前正确 break COW；`munmap/exit` 递减零页引用；避免对已全量刷新的 TLB 重复刷新。后续提交合并范围校验并跳过重复零页刷新，使共享映射、COW 与定向失效一致；隔离 A/B 与全量评测确认 `bw_file_rd open2close` +1.33，LTP 语义不变。证据：`e0892fe`、`1508012`、`ceda930`、`final-v2318-L-run/`。

## 4.6 P5/P6 ext4 稳定性：`memmove` 与写回/锁序（M4）

P5：慢速磁盘下平台 LTP-musl 出现 28 个退出码 127、`e2fsck` 报告 htree 错误。追踪到 `kernel/util/string.c` 的 `memmove` 在 `dst>src` 且重叠 8 至 31 字节时按 32 字节块升序拷贝，覆盖未读尾部；`ext4_dir_dx_insert_entry` 正好按 8 字节移动 htree 索引。改倒序拷贝后，12800 组重叠测试错误数 5127→0，平台 LTP-musl 恢复。P6：挂载级写回使脏元数据长期不落盘、htree 损坏；改元数据写穿透后 e2fsck 错误 15→0。偶发崩溃源自 ext4 挂载锁缺失使 VFS/ext4 并发重入，破坏块缓存 LRU 与缓存项状态；补齐挂载锁与 VFS 锁序、释放前先摘链后消失。后续以滑动写窗口、b68 8 MiB 与 orphan 脏页丢弃降低写开销。证据：`6a29e17`、`86c9d1e`、`50c210f`、`5262b50`、`5e5cbae`、`mydocs/78`、`mydocs/85`。

## 4.7 P7 锁与缺页、I/O 规则（M7）

伙伴分配器未加锁时，定时器中断中的 `yield()` 与块 I/O 睡眠会使两个进程并发进入 `buddy_alloc/free`，破坏树结构并随机触发 `freeing unused block` 或毒化崩溃；加锁后消失。B80 审计在干净内核复现：持锁访问用户页触发缺页致 `panic: acquire`，管道持锁执行 I/O 致 `panic: sched locks`。由此确立两条规则（§3.7）：持锁/关中断不得触发用户页缺页或执行文件 I/O；批量拷贝先 `user_prefault` 锁外建页再锁内拷贝，I/O 移至锁外或使用睡眠锁。证据：`1154ddb`、`86c9d1e`、`mydocs/90`。

## 4.8 P8 兼容性故障群（M3/M5）

- **线程间 fd 可见性**：每进程 `ofile[]` 被 `CLONE_FILES` 共享后对同组线程不可见；改为引用计数 `fdtable`，fork 复制、`CLONE_FILES` 共享、最后引用关闭。
- **凭据继承**：musl/glibc 的 `fork()` 调用 `clone(SIGCHLD)`，早期未继承 uid/euid/gid 导致 `setreuid03` 子进程恢复为 root；统一 clone 路径继承凭据、umask、rlimit 与调度策略。
- **SIGCHLD 与信号表**：普通 fork 复制信号处理器表，否则 `kill12` 子进程收不到 `SIGCHLD`；`CLONE_SIGHAND` 共享并引用计数，同时释放预分配私有表，避免 2500 线程场景泄漏。
- **非规范地址与 mmap 校验**：针对 `clone04/fstatfs02` 等传入超过 `MAXVA` 指针触发 `walk()` 内核缺页的情况补充入口检查，使其转为 `SIGSEGV/-EFAULT`；mmap 校验长度 0、共享标志、只写文件与 `MAP_FIXED` 落点。最终预验证中仍存在个别残余失败/broken 项（如 `clone04` 在 RV 日志中的 `pass=0 fail=0 brk=1`，见 §3.5），不再表述为全部恢复。

证据：`59a1381`、`771da14`、`c3be85f`、`mydocs/26`、`mydocs/27`、`mydocs/30`。

## 4.9 P9 iperf 控制连接竞态（M6）

iperf3 偶发 `the server is busy running a test`，PARALLEL/UDP 子项整组计 0。定位发现 `wait4/waitid` 在持有 `wait_lock` 与 `pp->lock` 时调用 `freeproc()` 拆除整个地址空间；iperf3 客户端约 20 MB，LoongArch 上关中断约 18 ms，100 Hz tick 停摆，服务端 select 唤醒延迟，下一轮连接被拒。修复为 `wait_lock` 下隐藏僵尸后释放锁，开中断状态拆除地址空间，最后用 `pp->lock` 清槽位；低速机探针 busy 9→0、>3 ms 关中断 37→0。随后修复 listener close 丢弃未 `accept()` 连接的竞态，开发工作站 iperf 0 失败。证据：`74a47c1`、`6c7b13e`、`86e2191`、`mydocs/84`。

## 4.10 P10 负结果记录（M8）

TABLE: 表 4-2 经实测否决的优化方向
| 方向 | 现象或原因 | 结论 |
|---|---|---|
| `cbo.zero` 清零 | 早期 v2251/v2252 在非 icount 口径裸机微基准中 8 条 `sd` 循环 49 ms、`cbo.zero` 66 至 68 ms，TCG 将其实现为 helper | 当时否决；最终 v22-N52（`7110ea8`）在 `-icount shift=1` 口径下重新用于 RV `memset` 清零，按最终源码为准 |
| 全局或扩展 `-O3`、LTO、PGO、`-finline-functions`、`-mno-relax` | 无正收益；`-mno-relax` 破坏早期布局并触发 `panic: init exiting`；PGO 得分下降约 7.6 | 回退，仅保留白名单 `-O3` |
| 系统调用层 `-O2` | RISC-V 与 LoongArch 均误编译 `statx03` | 整个系统调用层固定 `-O1` |
| UP 去原子锁、tick/timer 精简 | 开发工作站与低速参考机全量评测均为负向 | 不采用 |
| LoongArch 惰性 brk、一次性定时器 | 惰性缺页使 `malloc_sparse/bubble` 由 0.18 增至 0.41 秒；一次性定时器全量下降约 4.4 分 | LoongArch 保持立即分配；弃用 |
| UDP 数据报重排 | 低速 RISC-V 接收端出现 8 次 `PF loop ... SIGSEGV`，iperf 6 项失败 | 永久回退，保持原布局 |
| RISC-V satp ASID、完整 TCP 栈、修改测试工作目录 | satp ASID 无效；完整 TCP 按 16 KiB 窗口限流后净负约 0.5 至 0.7 分；修改测试环境不符合要求 | 仅 LoongArch 使用 ASID；采用回环 socket；不改变测试语义 |

证据：`b3dc3cb`、`b93af66`、`a7b6af0`、`5511501`，裸机微基准历史记录（未随仓库归档），`mydocs/90-all-work-record-2026-12-18.md`、`mydocs/92-la-tlb-huge-experiment-2026-12-19.md`。

# 第 5 章 评测结果与性能分析

## 5.1 评分机制与指标构成

官方评测包含 23 个测试组，覆盖 RISC-V 与 LoongArch 两套架构（部分组分 glibc 与 musl），底层约 392 个逐格指标。每个性能格按实测值与基线比值 `ratio` 计分：`ratio >= 1` 时 `score = 2 - 1/ratio`，`ratio < 1` 记 1.0，结果非正记 0；该公式在 ratio 刚超过 1 时边际收益最大，接近 2 后趋于饱和。LTP 以原始通过数为输入，每 lib 折算公式为 `min(500, 500 * log10(1 + 9 * raw / 10000))`，两 lib 封顶合计 1000。

评测结果由两部分组成：

- **功能与兼容性测试（固定 2094 分）**：basic 408、busybox 216、libctest 434、lua 36、LTP 折算 1000。该部分不随宿主 CPU 速度变化。
- **性能测试（满分 784 分）**：lmbench 288、libcbench 216、iozone 160、iperf 48、netperf 40、cyclictest 32。总分 = 固定部分 + 六项性能测试之和，满分 2878。

平台最终提交 `7ae8b5e`（v22-c5p1）于 2026-12-24 12:39:00 提交，平台评测开始时间 2026-12-24 12:40:29.598006+08:00，结束时间 2026-12-24 13:20:15.693719+08:00，结果 Accpted，总分 2794.12609742246。其中 nonLTP 为 1794.1261，LTP raw 为 20193（glibc 10151、musl 10042），LTP 折算 1000；固定通过型 2094 + 性能 700.126097 = 2794.126097。官网评测完成页面的四列得分与总分如下表所示：

官网评测完成页面的原始截图如下，图中同时给出评测开始/结束时间、总分 2794.12609742246 以及 glibc-la、glibc-rv、musl-la、musl-rv 四列得分明细；为避免二次转写误差，此处直接保留截图原图。

![表 5-0 平台最终评测得分详情（官网评测完成页面截图原图，7ae8b5e）](figures/fig-score-detail.png)

## 5.2 性能测试结果与优化对应

![图 5-1 平台最终六族性能测试得分率对比（7ae8b5e，2794.1261）](figures/fig-families.png)

TABLE: 表 5-1 平台最终（7ae8b5e）与组内Intel i5-12400 with shift=1 预验证分项得分
| 测试分项（满分） | 平台最终 2794.1261（7ae8b5e） | 组内Intel i5-12400 with shift=1（7ae8b5e） |
|---|---|---|
| lmbench（288） | 272.6536 | 272.66 |
| libcbench（216） | 149.8807 | 149.89 |
| iozone（160） | 158.8901 | 158.89 |
| iperf（48） | 47.4396 | 47.44 |
| netperf（40） | 39.5528 | 39.56 |
| cyclictest（32） | 31.7094 | 31.52 |
| 固定通过型（2094） | 2094.00 | 2094.00 |
| 合计（2878） | 2794.1261 | 2793.9607 |

平台最终六族合计 700.1261 分，得分率 89.3%；固定通过型 2094 满分。其中 libcbench（149.88/216，69.4%）仍是最大剩余空间，lmbench 94.7%、iozone 99.3%、iperf 98.8%、netperf 98.9%、cyclictest 99.1% 均已接近各自上限；最终阶段优化把 cyclictest 从历史低分窗口提升到约 31.71 分。

**lmbench（平台最终 272.65/288）**：覆盖 context switch、pipe、fs latency、pagefault、mmap、select 与 simple syscall。主要优化包括：非 KPTI 单页表与懒页免 `sfence`；256 KiB 管道与 `wakeup_one`；ramfs 承载 `/var/tmp`；LoongArch ASID、fresh 量子、RISC-V 惰性 brk；FP/FCC 修复使 Pagefaults 恢复约 2.0 分；最终 c5/c5p1 的 zero-copy、批量 pin、RV `copyout_resident` 跨页快路径与 asm 快路径进一步稳住 Simple syscall/fs remove/pipe 等格。剩余空间主要来自 bw_mmap_rd 等用户态带宽格和宿主敏感的测量项。

**libcbench（平台最终 149.88/216）**：大量格子为纯用户态 string、regex、stdio、utf8 与 pthread 操作；内核可影响的主要是 stdio、malloc 大块缺页/brk、pthread clone/mmap/信号帧与临时文件路径。最终阶段的相关工作包括动态 VMA 表与引用计数 fd 表、信号帧内核栈缓冲、PID 位图、FP/FCC 惰性保存、b68 8 MiB 与 orphan 丢弃、N52/N62 指令路径削减。剩余约 66 分主要受用户态固定开销与宿主性能影响，内核侧理论可提升空间有限。

**iozone（平台最终 158.89/160）**：已接近饱和（99.3%）。优化包括读路径 `FD_REG` 快路径、`b68_flush_inode` 与 pread flush 移出热路径、`copyout_faulted`、目录 O(1) 查找、写窗口滑动、b68 8 MiB 与 orphan 丢弃；最终阶段 socket/pipe 零拷贝与 pin 批量路径减少锁与页表走查。

**iperf 与 netperf（平台最终 47.44/48、39.55/40）**：围绕回环 socket。iperf 重构包含 1 MiB 环、32 KiB UDP、`poll_notify` 边沿唤醒、无中转预缺页拷贝、memmove 相位与 realign、小消息驻留直拷、listener close 语义；N64 起加入接收侧 COW 零拷贝，c5 加入 pipe zero-copy 与 `user_pin_range` 2 MiB 批量 pin，最终达到 47.44/48 与 39.55/40。

**cyclictest（平台最终 31.71/32）**：16 格测试 RT 线程唤醒延迟与 Max 抖动，对宿主暂停敏感。内核工作包括 100 Hz tick 与 sub-tick deadline 队列、RISC-V Sstc、LoongArch fresh 量子调整、`LA_RT_CFS_SLICE` 与 RISC-V 连续 RT 1 秒后节流；平台最终窗口运行正常，达到 31.71/32（99.1%）。

## 5.3 功能与兼容性测试结果

功能与兼容性测试是成绩的基础，任何 panic、kerneltrap、deadline 或 LTP 大量失败都会影响总分与交付资格。最终 `7ae8b5e` 平台全量结果为：23/23 组通过，panic、kerneltrap、deadline、KALLOC 失败与退出码 127 均为 0，LTP raw 20193（glibc 10151，musl 10042）、折算 1000，固定通过型 2094。各组作用如下：basic（408）覆盖启动、基础系统调用、shell 与设备；busybox（216）覆盖命令行工具与文件、进程、管道、权限；libctest（434）覆盖 glibc/musl ABI、信号、线程、futex 与 pthread 取消；lua（36）覆盖解释器运行与长路径稳定性；LTP 覆盖进程与线程组、信号帧、futex、SysV IPC、mmap/COW、`*at` 与 statx 等。对 `perf_event_open`、`bpf`、`io_uring_setup`、`userfaultfd` 等实现语义桩，返回错误以使用户态降级。LTP 同时暴露了 P1、P2、P5、P8、P9 等问题；可获得的全量串口、`eval.log`、评分页面或逐格结果均按可获得性归档，最终 `7ae8b5e` 预验证归档保留双串口并可由 `docs/evidence/gen_user_kernel_336.py` 或 `partial_score.py` 复算。

## 5.4 评测环境对得分的影响

为了区分代码版本、icount 参数与宿主硬件三类变量，下表按三组环境对照展示六个条目：平台最终与组内Intel i5-12400 with shift=1 对照；历史 c5（`5a0e3b8`）`shift=3` 下 i5-12400 与 E5-2420 v2 对照；历史 v2318（`1508012`）无 `shift` 下 i5-12400 与 i9-14900HX 对照。图 5-2 同步按这三组重绘。表中包含最终 `7ae8b5e`、历史 c5 与 v2318 三个代码版本，不能把六行当作同一版本。

![图 5-2 平台最终与三组环境对照（3×2 个条目）](figures/fig-host-scores.png)

TABLE: 表 5-2 测试环境配置、负载与得分
| 测试环境 | 硬件配置 | 评测时负载 | 官方全量得分 |
|---|---|---|---:|
| 平台最终 | 平台调度，宿主可能变化（7ae8b5e） | 随队列与时段变化 | 2794.1261（Accpted，7ae8b5e） |
| 组内Intel i5-12400 with shift=1 | Intel Core i5-12400，6 核 12 线程，最高 4.4 GHz；官方镜像 QEMU 10.0.2，`-icount shift=1`（7ae8b5e） | 组内独占（历史记录未保存精确负载） | 2793.9607 |
| 组内Intel i5-12400 with shift=3 | Intel Core i5-12400，6 核 12 线程，最高 4.4 GHz；官方镜像 QEMU 10.0.2，`-icount shift=3`（历史 c5/5a0e3b8） | 组内独占（历史记录未保存精确负载） | 2747.72 |
| 组内E5-2420 v2 with shift=3 | Intel Xeon E5-2420 v2，6 核 12 线程，2.20 GHz；官方镜像 QEMU 10.0.2，`-icount shift=3`（历史 c5/5a0e3b8） | 组内独占（历史记录未保存精确负载） | 2749.18 |
| 组内Intel i5-12400 without shift | Intel Core i5-12400，6 核 12 线程，最高 4.4 GHz；官方镜像 QEMU 10.0.2，未启用 `-icount`（历史 v2318/1508012） | 组内独占（历史记录未保存精确负载） | 2806.76 |
| 组内Intel i9-14900HX without shift | Intel Core i9-14900HX，24 核 32 线程，最高 5.8 GHz；官方镜像 QEMU 10.0.2，未启用 `-icount`（历史 v2318/1508012） | 历史低负载记录（未保存精确负载） | 2800.03 |

三组对照的结论如下：

1. **平台最终与组内Intel i5-12400 with shift=1**：两者均对应最终 `7ae8b5e`，平台最终 2794.1261、组内 2793.9607，单次结果相差约 0.17 分。该结果说明组内 Intel i5-12400 在官方镜像与 `-icount shift=1` 口径下能够接近平台评分；但单对点值不足以证明严格可复现，仍需多次重复采样估算波动。两侧均通过 23/23 组、LTP raw 20193 与 0 panic 验证。
2. **历史 c5（5a0e3b8）shift=3 下 i5-12400 与 E5-2420 v2**：组内 i5-12400 为 2747.72，E5-2420 v2 为 2749.18，两者相差约 1.46 分；`shift=3` 把虚拟时间推进单位放大为 8 ns/指令，明显压低依赖时间的性能分，但不同宿主之间的差异被压缩，说明 `-icount` 让 guest 虚拟时间相对独立于宿主频率，适合做代码级回归对照。
3. **历史 v2318（1508012）无 shift 下 i5-12400 与 i9-14900HX**：组内 i5-12400（2806.76）与 i9-14900HX（2800.03）来自历史 v2318 代码，二者相差约 6.73 分；未启用 `-icount` 时 guest 时钟与宿主真实时间相关，宿主单线程性能、并发负载与热状态会整体缩放吞吐/延迟类成绩，因此历史无 shift 数据仅用于环境对照，不能与最终 `7ae8b5e` 平台分数直接混用或横向排名。

综合来看，平台最终与组内 i5 `shift=1` 是同代码、同 `shift=1` 口径的近似对照；`shift=3` 与 without shift 数据分别反映“指令数口径的跨宿主稳定性”和“真实时间口径的宿主敏感性”，三者不能混写为同一平台成绩。历史无 shift 的两个高值与 v2318 代码、宿主状态相关，平台最终分数以 2026-12-24 的 Accpted 2794.12609742246 为准。

## 5.5 评测记录与证据索引

平台提交历史完整记录见 `mydocs/97-platform-submission-history-2026-12-24.csv`（共 43 条记录，含提交时间、状态、总分、nonLTP、LTP raw、版本/commit 与备注）。下表按关键里程碑节选：

TABLE: 表 5-3 平台提交历史关键节点（节选自 mydocs/97-platform-submission-history-2026-12-24.csv）
| 提交时间 | 评测状态 | 总分 | 版本/commit | 关键说明 |
|---|---|---:|---|---|
| 2026-12-08 00:09:10 | Accpted | 2631.8981 | 早期版本（commit 未记录） | 早期平台记录，版本归属无法从现有记录确认 |
| 2026-12-09 02:54:06 | Accpted | 2649.2917 | v21.31 (13a580a) | 排名 18 |
| 2026-12-11 04:26:54 | Accpted | 2671.0747 | v21.45 (74c1598) | 空队列窗口低负载提交 |
| 2026-12-13 03:43:28 | Accpted | 2674.29 | v21.69 (28a03c9) | 对齐加载移位拷贝提升 |
| 2026-12-16 00:58:59 | Accpted | 2712.4059 | v21.81 (83893b7) | 排名升到 12 |
| 2026-12-16 23:47:04 | Accpted | 2720.7396 | v21.83 (a4b4d3f) | 突破 2720 |
| 2026-12-20 02:25:01 | Accpted | 2740.0622 | v2318 (1508012) | 历史最高节点，后续进入 v22 阶段 |
| 2026-12-23 13:11:39 | Accpted | 2768.2949 | N62 (3d0d780) | v22 阶段旧平台最高（LTP raw 18930） |
| 2026-12-23 19:16:09 | Compile Error | - | c5 (5a0e3b8) | 平台编译 `kernel/fs/VFS_ext.c` 触发 `-Werror=maybe-uninitialized` |
| 2026-12-24 12:39:00 | Accpted | 2794.1261 | 7ae8b5e (v22-c5p1) | 平台最终最高；12:40:29 至 13:20:15 评测；14:10:46 快照 rank 2/3，21:33:11 快照 rank 6/7 |

补充说明：2026-12-21 至 2026-12-22 期间多次提交记录在 2689.10 至 2689.21 附近，属于同一代码在不同宿主/窗口的波动；2026-12-23 的 `5a0e3b8` 平台编译失败后，`7ae8b5e` 显式零初始化 `struct b68_useg us[2]/ds[2]` 修复并通过平台编译，随后取得最终 Accpted 2794.12609742246。平台评测页面与编译输出已归档到 `docs/evidence/official-2794-page.txt`、`docs/evidence/official-2794-compile_out.txt`；排名快照见 `docs/evidence/rank_20261224-213311.json`（2026-12-24 21:33:11，真实 rank 6 / 官方 rank 7）与历史快照 `docs/evidence/rank_20261224-141046.json`（14:10:46）；组内Intel i5-12400 with shift=1 预验证双串口位于 `docs/evidence/final-c5p1f-111-run/`，历史 v2318 环境记录位于 `/tmp/opencode/final-v2318-*-run/`（本地历史归档）。

## 5.6 以测试集为单位的 shift=1 理论上限分析

为回答“如果所有内核指令都不再消耗时间，各测试集最多还能涨多少分”，对最终 `7ae8b5e` 在 `-icount shift=1` 口径下的 336 个非死格逐格统计用户态指令数与基线转换后指令数，并按评分公式计算每格理论上限：`2 - 用户态指令数 / 基线指令数`（即把该格内核指令降为 0）。表中“公式计算得分理论上限（分别计算后求和）”是对每个非死格先算 `2 - 用户态/基线`，再按测试集求和；未纳入逐格表的 56 个 floor 格（lmbench 8 个、libcbench 48 个）当前已处于 1.0 分地板，理论上限按 1.0 计入，因此测试集满分仍为 lmbench 288、libcbench 216、iozone 160、iperf 48、netperf 40、cyclictest 32。“我们的得分”采用平台最终六族分数；两列 gap 分别表示“满分gap（满分-理论上限）”与“满分gap（满分-当前得分）”。这里的“非死格”指 392 格中当前得分高于 1.0 地板的 336 格；“floor 格”指 56 个当前已处于 1.0 地板的格子（lmbench 8 个、libcbench 48 个），在理论上限中按 1.0 计入。逐格明细与计算数据归档于仓库内 `docs/evidence/user_kernel_336.md` 与 `docs/evidence/user_kernel_336.xlsx`。

TABLE: 表 5-4 以测试集为单位的 shift=1 理论得分上限（7ae8b5e，336 个非死格）
| 测试集 | 用户态指令数总和 | 基线转换后指令数总和 | 公式计算得分理论上限（分别计算后求和） | 满分gap（满分-理论上限） | 我们的得分 | 满分gap（满分-当前得分） |
|---|---:|---:|---:|---:|---:|---:|
| lmbench | 6,772,480 | 1,918,376,000 | 274.5201 | 13.4799 | 272.6536 | 15.3464 |
| libcbench | 1,913,355,916 | 11,986,734,412 | 151.4377 | 64.5623 | 149.8807 | 66.1193 |
| iozone | 4,858 | 7,070,100 | 159.9384 | 0.0616 | 158.8901 | 1.1099 |
| iperf | 134,237 | 21,426,988 | 47.8744 | 0.1256 | 47.4396 | 0.5604 |
| netperf | 545,803 | 104,883,872 | 39.9079 | 0.0921 | 39.5528 | 0.4472 |
| cyclictest | 19,004 | 37,145,748 | 31.9836 | 0.0164 | 31.7094 | 0.2906 |
| 合计 | 1,920,832,298 | 14,075,637,120 | 705.6621 | 78.3379 | 700.1261 | 83.8739 |

> 零用户态钳位说明：336 个非死格中有 21 行（均为 iozone musl 4 线程格）在极小基准区间内仪表化内核态占比被截断到 100%，按 `用户态 = 总指令 - 内核指令` 记为 0，公式将上限钳位到 2.000000；这 21 行贡献的理论提升空间合计约 0.3421 分，占 iozone 理论上限提升空间约 32.6%。若对这 21 行采取保守口径（不计额外提升，按当前得分计），合计理论上限由 705.6621 降至 705.3200，满分gap由 78.3379 增至 78.6800，相对平台最终的可提升空间由 5.5360 降至 5.1939，iozone 理论上限由 159.9384 降至 159.5963。表 5-4 主值保留逐格原始公式结果，实际可兑现空间位于主值与保守值之间。
>
> 舍入与 floor 证据：表 5-4 的家族项按逐格原始全精度求和后四舍五入到 4 位，合计行按同口径汇总；最后一列合计 gap 83.8739 由 `784 - 700.12609742246 = 83.87390257754` 四舍五入得到，按表中各项四位小数相加为 83.8738，差异属于末位舍入。56 个 floor 格（lmbench 8 个、libcbench 48 个）的完整不可达清单已归档于 `docs/evidence/floor_removed_remaining.md`；336 个非死格逐行明细与生成脚本见 `docs/evidence/user_kernel_336.md/.xlsx` 与 `docs/evidence/gen_user_kernel_336.py`（配套 `docs/evidence/judge-icount/`、`docs/evidence/final-c5p1f-111-run/`、`docs/evidence/final-ic-prof-111-run/`、`docs/evidence/partial_score.py`）。

从表中可以看到，理论上将全部内核指令降为 0 时，六族性能分上限为 705.6621（按表中四位小数分项求和），较平台最终六族得分 700.1261 高 5.5360 分；折算到平台总分，上限为 2094 + 705.6621 = 2799.6621，距离总满分 2878 仍有 78.3379 分。若以逐格指令表对应的组内Intel i5-12400 with shift=1 性能分 699.9607 为基准，逐格可提升空间约 5.70 分，与平台最终的 5.5360 分差约 0.17 分来自平台与组内窗口的测量差异。

分测试集看，lmbench（理论上限 274.5201，较当前 +1.8665）和 libcbench（理论上限 151.4377，较当前 +1.5570）是仅有较大理论上限的两项；iozone、iperf、netperf、cyclictest 的理论上限与当前得分差距分别只有约 1.05、0.43、0.36、0.27 分。即使把内核指令全部消除，剩余 78.3379 分满分 gap 仍主要由用户态固定指令、floor 格地板以及无法再压缩的测量基线占据；这说明后续若只做内核侧微优化，理论收益上限已被限制在约 5.5 分，而实际可兑现比例还会进一步低于该理论上限。

模型假设与边界：该上限沿用 `-icount shift=1` 下“每指令 2 ns”的线性等价口径，假设只消除内核指令、不改变用户态指令与基线；未单独刻画 TCG helper（如 CSR、TLB 刷新、`cbo.zero`）的非线性宿主时间、设备 I/O 与中断等待。因此表中数值用于衡量指令级理论上限与优先级，不等价于实际可达分数；平台最终得分与组内Intel i5-12400 的 0.17 分窗口差异会对理论上限提升空间产生同量级敏感性。

# 第 6 章 稳定性与性能工程

## 6.1 稳定性与验证流程

稳定性通过可重复的交付标准保证。构建侧统一在官方镜像 `zhouzhouyi/os-contest:20260510` 中执行 `make all -j12`，要求返回 0 且生成双架构 ELF；LoongArch 检查内核代码无未保存的向量指令；手写 LASX 路径在关中断区间保存/恢复所用内核临时向量寄存器，进程切换只保存标量 fprs/fcsr/fcc，不提供用户态 LASX 上下文。平台编译暴露的 `-Werror=maybe-uninitialized` 问题（`5a0e3b8` 的 `VFS_ext.c` 局部数组）说明本地镜像与平台 GCC 诊断不完全一致，最终 `7ae8b5e` 通过对 `b68_useg us[2]/ds[2]` 显式零初始化修复，并将“局部数组显式初始化”作为跨环境编译检查项。

运行侧验证标准为：23/23 组通过，panic、kerneltrap、deadline、KALLOC 失败与退出码 127 均为 0，LTP raw 20193 折算 1000（两 lib 各封顶 500），busybox 54×4，双串口出现 `all_done`，固定通过型 2094，墙钟在 7200 秒内。每次正式/可归档评测保存可获得的 `eval.log`、RISC-V/LoongArch 双串口、评分页面/JSON 或逐格对比结果；最终 `7ae8b5e` 预验证历史目录仅保留双串口日志，评分由 `partial_score.py` 复算并在 `docs/evidence/` 归档。看门狗按串口文件 mtime 判断进程是否卡死，避免长时间无输出占用评测窗口。性能改动必须先经隔离 A/B，再经官方镜像全量回归；候选改动在提交平台前禁止在 main 上继续修改，避免平台按 latest 拉取到未验证版本。

锁与并发红线同样属于稳定性验证范围：自旋锁/关中断临界区不得触发用户页缺页、文件 I/O 或睡眠；固定锁序（`wait_lock → p->lock`、`p->lock → wq_lock`、`wq_lock → p->lock`、`fs_table_lock → fs_bind_lock`，`buddy_lock/page_ref_lock/ramfs_lock` 为叶子锁）在注释和复核中逐项确认；B80 审计复现的 `panic("acquire")` 与 `panic("sched locks")` 以及后续 wait4/waitid 锁外拆除地址空间修复均保留为回归检查项。异常路径、失败回滚、资源上限与看门狗循环须在改动评审中检查。

## 6.2 性能工程方法

性能工作遵循“测量—假设—最小复现—隔离 A/B—官方 Docker 全量评测—归档”的闭环。除常规串口计时外，主要使用两道工具：其一是裸机/内核微基准，直接测量 QEMU TCG 的指令成本，确认 CSR 访问约 90 ns、QEMU 写 `satp` 全刷 TLB、`cbo.zero` 在普通宿主时间下 128 MiB 清零 66 至 68 ms 而 `sd` 循环 49 ms 等现象；其二是 `-icount shift=0/1/3` 指令与虚拟时间测量，把 guest 时间折算为执行指令数，避免共享宿主负载影响逐格比较。最终阶段在 `-icount shift=1` 口径下分析 336 个非死格的总指令、用户态固定指令、内核实际指令与基线指令，发现约三分之二 GAP 位于内核占比低于 20% 的格子，剩余内核可优化上限约 5.7 分，从而避免继续在用户态固定开销或已饱和格上投入。

实验设计上，每个候选改动记录版本/commit、改动文件、微探针或隔离 A/B 数据、全量串口与评分结果、环境和证据路径；对不同宿主（组内Intel i5-12400、E5-2420 v2、历史开发工作站等）分别标注 `shift` 参数与环境，不混写平台分与本地分。负结果与正结果同等归档：`cbo.zero` 早期在宿主时间口径被否决、最终在 icount 口径重新采用；LTO、PGO、syscall `-O2`、`-mno-relax`、UDP 重排、LoongArch 惰性 brk 等均有完整失败记录。统计上关注六族得分率与 392 格比例曲线，优先处理“ratio 刚过 1、权重高且内核占比高”的格子，而非只看单点吞吐。

## 6.3 负结果与取舍原则

负结果与正结果同样进入文档与决策记录（§4.10）。项目执行三条原则：不改变测试语义、执行顺序或环境；不为单轮分数引入未验证改动；候选改动必须可回退。典型负结果包括：早期非 icount 口径下 `cbo.zero` 由 TCG helper 实现而慢 35% 至 38%（最终 `7110ea8` 在 icount 口径下重新采用于 RV `memset`）；UP 去原子锁与 tick/timer 精简在开发工作站和低速参考机全量均为负向；完整 TCP 栈按 16 KiB 窗口限流后净负约 0.5 至 0.7 分；UDP 数据报重排导致 RISC-V 接收端 `PF loop ... SIGSEGV`；LoongArch 惰性 brk 使用户态 `malloc_sparse/bubble` 变慢；一次性定时器全量下降约 4.4 分；全局/扩展 `-O3`、PGO、`-finline-functions`、`-mno-relax` 与 syscall 层 `-O2` 均有误编译或负向记录；N67 前的 negative dcache 导致 LTP/busybox 失败，修复后恢复 20193 与 54×4。取舍原则是：正确性与通过型分数优先于性能风险，跨环境编译与 23/23 全量门槛优先于单轮高分，模糊信号保留为候选而不覆盖稳定基线。

## 6.4 AI 工具使用说明

本项目仅在研发辅助环节使用 AI 工具，内核运行时不包含任何 AI 推理、外部 API 或在线模型依赖。完整说明（更详细的提示词、案例与人工验证流程）见独立文档《OSuperBeauty AI 工具使用说明》。AI 主要承担代码走读、故障假设整理、实验数据汇总、文档审校与交付检查；所有代码修改和提交由团队成员复核，所有数字回到串口日志、平台页面或证据目录核对。

TABLE: 表 6-1 AI 工具、版本与使用环节
| 工具与版本 | 模型 / 配置 | 使用目的与环节 | 交互方式与验证 |
|---|---|---|---|
| OpenAI Codex CLI v0.169.0 | `deepseek-v4-flash`（provider: deepseek），approval: never | 2026-12-14 对性能优化工作树进行独立审阅，输出可验证优化方向 | 非交互只读命令行，输出 Markdown 建议；人工对照源码、隔离 A/B 与全量评测后决定是否采用 |
| Aider v0.86.2 | 主模型 `deepseek/deepseek-chat`，弱模型 `deepseek/deepseek-v4-flash` | 2026-11-30 审查 lmbench 慢速与超时回归风险（调度器扫描、RT 节流、page_ref 锁、COW、页表释放、trap/exec） | `--chat-mode ask --no-auto-commits --yes --message "..."`，仅输出审计建议；人工用源码、串口日志与 A/B 结果复核 |
| OpenCode v2.2.7 | DeepSeek V4.1 Flash | 2026-12 代码走读、实验数据核对、平台与不同宿主分数对比、设计文档审校、交付材料与规范检查、平台最终编译错误与 2794 结果核对、文档生成与一致性检查 | 多轮对话并配合读/写/shell 工具；遵循“复现与对照源码 → 假设或修改 → 编译验证 → 全量回归或人工复核”的流程 |

最终阶段的 AI 协作案例包括：协助核对 `5a0e3b8` 平台编译失败日志并定位 `VFS_ext.c` 局部数组未初始化，`7ae8b5e` 显式零初始化后平台编译通过；汇总平台最终 Accpted 2794.12609742246、nonLTP 1794.1261、LTP raw 20193、六族分数，以及按时间戳标注的排名快照（14:10:46 快照 rank 2/3，21:33:11 快照 rank 6/7）；按 `mydocs/96`、`mydocs/97` 审校交付文档并同步生成 md/docx/pdf。人工验证以平台页面、编译输出、排名快照和全量串口为准，不编造平台编译器版本或测试结果。

人工把关：所有 AI 输出均返回源码、日志与实测数据核对；涉及共享状态、锁、页表、异常路径的修改由人工逐行审查并通过官方镜像编译与全量回归；AI 不代替测试验证，也不直接决定提交。

## 6.5 交付与文档治理

交付材料采用“设计文档 + 软件工程规范与代码注释说明 + AI 工具使用说明 + 评测记录 + README/NOTICE/许可证”的统一体系。设计文档按摘要、概述、代码组织与构建、M1 至 M8 模块架构、P1 至 P10 问题定位、最终评测与性能分析、稳定性与性能工程、总结与展望、附录和参考文献组织；软件工程规范覆盖目录/命名/注释/锁红线/构建测试与合规检查；AI 文档记录工具版本、使用环节、提示词与人工闭环；评测记录维护平台最终、组内复现与历史版本的单一口径。

文档修订遵循版本与证据可追溯原则：所有成绩标注代码 commit、日期、环境和 `shift` 参数；平台最终、组内Intel i5-12400、历史环境分别列示；旧版本材料保留并标注历史。最终版本已对 `README.md`、设计文档、软件工程规范、AI 工具说明与评测记录完成统一审校，生成同名 Markdown、DOCX、PDF 三格式并校验关键事实、页码、目录与一致性；开源参考与许可证在 `NOTICE.md`、设计文档参考文献与源文件头中重复声明，避免交付材料之间产生口径冲突。

# 第 7 章 总结与展望

## 7.1 工作总结

本内核以 xv6 为骨架，完成了一个能够运行真实 Linux 用户态程序的双架构宏内核：完成双入口、非 KPTI 单页表与直映内核栈、PLIC/APIC/EXTIOI 与 virtio 驱动；实现伙伴分配、COW、fault-around、动态 VMA、共享零页与双架构 TLB/ASID/huge-TLB；实现 512 进程表、完整 fork/clone/exec/wait、线程组、共享 fd 表、信号帧、futex、O(1) 位图调度与惰性 FP/FCC；实现薄 VFS、ext4/ramfs、256 KiB 管道、零拷贝 socket/pipe、epoll/eventfd/timerfd/signalfd 与 SysV IPC；实现 241 个唯一系统调用号（分派表 242 个初始化项）、负 errno、`*at`/statx/结构体布局与语义桩；配置了官方镜像、锁红线、23/23 全量验证与证据归档流程。

最终代码 `7ae8b5e`（v22-c5p1）在平台取得 Accpted 2794.12609742246（2026-12-24 12:39:00 提交，12:40:29 至 13:20:15 评测），nonLTP 1794.1261，LTP raw 20193、折算 1000，固定通过型 2094；六族性能分为 lmbench 272.6536、libcbench 149.8807、iozone 158.8901、iperf 47.4396、netperf 39.5528、cyclictest 31.7094。组内Intel i5-12400 `shift=1` 预验证为 2793.9607（23/23、0 panic、LTP raw 20193），与平台最终仅差约 0.17 分；2026-12-24 14:10:46 快照曾为真实排名第 2、官方排名第 3（与当时有效第一差距 0.7112），21:33:11 快照为真实排名第 6、官方排名第 7（有效第一 2798.7906，差距 4.6645）；排名为动态快照，平台最终成绩以 2794.12609742246 为固定事实。最终阶段通过 N52 至 N67 的 icount 调优、LTO/对齐/选择性编译、socket/pipe 零拷贝与批量 pin、以及 `5a0e3b8` 到 `7ae8b5e` 的平台编译修复，完成了从 2740 区间到 2794 区间的跨越。

## 7.2 软件工程规范与代码注释的落实

概述中对软件工程规范与代码注释作了简述，本节进一步总结（完整内容与统计见独立文档《OSuperBeauty 软件工程规范与代码注释说明》）：

- **分层与边界**：`boot/`、`kernel/`（proc/mm/trap/syscall/fs/net/lock/drive/util）、`include/`、`user/` 职责清晰；架构差异隔离在 `*/rv/`、`*/la/` 与构建过滤规则中，历史 `*_la_legacy.c` 不参与构建，避免双架构代码分叉。
- **规范与静态约束**：`snake_case` 函数与变量、`UPPER_SNAKE_CASE` 常量、`sys_*` 系统调用入口、`rv_/la_` 架构前缀；4 空格缩进、`-Wall -Werror`；固定宽度类型与显式地址转换宏；负 errno 约定；用户指针统一经 `copyin/copyout/copyinstr/walkaddr` 检查。
- **注释质量**：当前工作树 183 个 C/头文件/汇编文件、约 92,408 行源码，注释行约 15,068 行（约占总行数 16.3%）。注释重点解释设计原因与不变量，包括调度与 FP/FCC、锁序与并发规则、QEMU TLB 行为、b68 窗口与 orphan 丢弃、共享零页/COW 配对、N67 negative dcache 边界、socket/pipe 零拷贝与历史故障原因等；`proc.c`、`VFS_ext.c`、`vm.c`、`socket.c` 等文件具有模块级与函数级说明。
- **锁、并发与内核规则**：自旋锁与关中断临界区禁止触发用户页缺页与文件 I/O；固定锁序；共享页表、VMA、fd 表、信号表、页引用计数由统一入口维护，异常路径回滚；B80 审计与后续 panic 均有对应注释和文档记录，防止回归。
- **构建与验证流程**：官方镜像编译、`-O3` 基线与 syscall 选择性 `-O2`（`sys_statx` 固定 `-O1`）、两架构 fat LTO、热点白名单、LoongArch 手写 LASX 临时寄存器保存/恢复检查（非用户向量上下文）、23/23 全量验证、日志与证据归档、提交信息与 `AGENTS.md`/`mydocs/` 追溯；文档与代码注释术语一致（英文标识符加中文解释）。
- **交付文档与合规**：仓库 `docs/` 统一存放设计文档、软件工程规范说明、AI 工具说明与评测记录；`Dockerfile` 复现编译环境；`NOTICE.md`、`LICENSE-GPL-2.0`、`LICENSE` 与源码头声明第三方组件与许可证；README 提供构建、运行、文档与视频入口。对照区域赛技术方案逐项检查：代码与注释、编译文件、Dockerfile、设计文档、问题与解决方法、AI 工具说明、第三方声明均已完成，演示视频链接待用户上传后填入。

后续可改进事项：清理早期调试打印、补充新增快速路径的边界注释、统一 `mydocs/` 中个别旧数字口径、继续完善可复现隔离测试脚本与运行期 tracepoint。

## 7.3 经验与展望

经验总结：先保证正确性再优化性能；以隔离 A/B 与全量评测区分代码收益和宿主噪声；识别不可达或自相矛盾的基线；将架构差异限制在少数边界；关注错误路径；保存负结果记录；在 QEMU TCG 环境下同时用宿主时间与 icount 指令数两种视角验证优化，避免把宿主时间下降或指令数下降混为一谈；对跨环境编译警告、锁序、用户指针和异常路径保持保守。

已知限制：评测配置为单 hart，跨核负载均衡与 IPI 尚未实现；网络为回环 socket 层，无真实网卡驱动与完整 TCP/IP 栈；ext4 关闭 journaling；`sigaltstack` 仅做校验，futex 优先级继承未实现；部分扩展调用为语义桩；`kvminithart` 仍保留早期调试打印。后续工作包括多核 per-CPU runqueue 与 IPI、virtio-net 与最小网络栈、轻量日志与崩溃一致性测试、补齐 `sigaltstack` 递送与 futex 优先级继承、将编译期探针整理为运行期 tracepoint，以及继续压缩用户态固定开销与平台测量噪声。

# 附录 A 构建与运行

工具链：RISC-V `riscv64-linux-gnu-gcc` 13.3.0、LoongArch `loongarch64-linux-gnu-gcc` 13.2.0、QEMU 10.0.2，均来自官方镜像 `zhouzhouyi/os-contest:20260510`。编译命令为 `docker run --rm -v "$(pwd)":/w -w /w --entrypoint sh zhouzhouyi/os-contest:20260510 -c 'make all -j12'`，生成 `kernel-rv` 与 `kernel-la`；官方评测时使用提交的源码在镜像内重新执行该构建步骤，不额外提交预编译内核。仓库根目录 `Dockerfile` 可复现编译环境。运行与评测使用 `make test`（RISC-V）、`make test-la`（LoongArch）；完整 QEMU 命令、平台与开发工作站全量记录、分组数据及复现步骤见 `README.md` 与 `docs/评测记录.md`。

# 附录 B 关键常量与证据索引

TABLE: 表 B-1 内核关键常量
| 常量 | 值 | 说明 |
|---|---|---|
| `NPROC` / `NCPU` | 512 / 8 | 进程槽位 / per-CPU 结构上限 |
| `NOFILE` / `NFILE` | 256 / 512 | 每进程 fd 上限 / 全局文件上限 |
| `NVMA` | 6144 | 动态 VMA 表最大容量（初始 64） |
| `PIPESIZE` | 256 KiB | 管道环容量（`cap` 可由 F_SETPIPE_SZ 调整） |
| `SOCKBUF_SIZE` / `UDPQ_DATA` | 1 MiB / 32 KiB | 网络环容量 / UDP 数据报大小 |
| `RAMFS_MAX_NODES` / `RAMFS_DATA_LIMIT` | 131072 / 192 MiB | ramfs 节点数与数据上限 |
| `LA_DBLOCK_SIZE` / `LA_MAX_CODE_WIN` | 128 KiB / 16 | LoongArch 堆大页窗口 / 代码大页窗口数（索引 0 至 15） |
| `B68_SLOTS` / `B68_NPAGES` / `B68_PAGE` | 8 / 128 / 64 KiB | ext4 b68 缓存参数（每 inode 8 MiB 窗口） |
| `MAX_SIGNALS` / `FUTEX_HASHSIZE` | 64 / 32 | 信号数量 / futex 桶数 |

证据归档：平台最终页文本与编译输出归档于 `docs/evidence/official-2794-page.txt`、`docs/evidence/official-2794-compile_out.txt`；排名快照归档于 `docs/evidence/rank_20261224-213311.json` 与 `docs/evidence/rank_20261224-141046.json`；组内Intel i5-12400 with shift=1 预验证双串口归档于 `docs/evidence/final-c5p1f-111-run/`，336 格分析与理论上限数据归档于 `docs/evidence/user_kernel_336.md`、`docs/evidence/user_kernel_336.xlsx` 与 `docs/evidence/gen_user_kernel_336.py`；历史跨宿主记录位于 `/tmp/opencode/final-v2318-*-run/` 与 `/tmp/opencode/official-2740/`（本地历史归档）；开发与实验记录见 `mydocs/90`、`mydocs/92`、`mydocs/93`、`mydocs/94`、`mydocs/95`、`mydocs/96`、`mydocs/97`，评测汇总见 `docs/评测记录.md`。

# 参考文献与开源项目

本项目在设计、实现与验证过程中参考、复用或借鉴了以下开源项目与往届参赛作品；具体文件头版权声明、许可证文本与修改说明见 `NOTICE.md`、`LICENSE`、`LICENSE-GPL-2.0` 与源码头部注释。本仓库整体按 **GPL-2.0** 分发，`LICENSE` 保留 xv6-riscv 的 MIT 许可文本，第三方组件继续遵守其上游许可证。

1. **xv6-riscv**（MIT License）：https://github.com/mit-pdos/xv6-riscv 。参考进程表、sleep/wakeup、自旋锁、trapframe 与 trampoline 骨架；本队重写为非 KPTI 单页表、内核栈直映、位图调度器、完整 fork/clone/信号/futex、Linux ABI 与双架构统一实现。
2. **xv6-loongarch-exp**：https://github.com/SKT-CPUOS/xv6-loongarch-exp 。参考 LoongArch 入口、DMW、页表与中断初始化；本队重写陷入/返回与定时器，加入 TLB refill、ASID、huge-TLB 与 fresh-PTE 直填。
3. **SpringOS**（2025 年参赛作品）：https://gitlab.eduxiji.net/educg-group-36002-2710490/T202510558995330-264 。参考模块化内核架构与部分实现基础；本队针对评测集进行性能、兼容性与稳定性重构。
4. **cabbageOS**（2024 年参赛作品）：https://gitlab.eduxiji.net/T202410487992456/cabbageos 。参考 VFS 抽象与 ext4 集成思路；本队重写 inode/file 操作表，加入 dcache、bind 挂载、ramfs、procfs 与 loop/memfd。
5. **xv6-vf2**：https://github.com/michaelengel/xv6-vf2 。参考 VisionFive2 启动与 PLIC 布局，作为编译期平台分支；本项目在 QEMU virt 上使用统一主体代码。
6. **network-for-xv6-riscv**：https://github.com/wusskk/network-for-xv6-riscv 。参考 socket 结构与缓冲区思路；本队重写回环 TCP/UDP/AF_UNIX、1 MiB 环、32 KiB UDP 队列、poll 边沿唤醒与零拷贝路径。
7. **lwext4**：https://github.com/gkostka/lwext4 。ext4 读写、目录索引与块缓存实现；源文件头保留原始 BSD 风格/GPL-2.0 声明，本队适配 4 KiB 块设备、关闭 journaling、加入写穿透、orphan 丢弃与 inode 生命周期修复。
8. **QEMU / 官方评测工具链**：QEMU 10.0.2、RISC-V `riscv64-linux-gnu-gcc` 13.3.0、LoongArch `loongarch64-linux-gnu-gcc` 13.2.0，均来自官方评测镜像 `zhouzhouyi/os-contest:20260510`；用于构建、QEMU 运行与评测复现，不属于本仓库源码分发范围。


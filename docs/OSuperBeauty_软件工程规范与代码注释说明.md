## 1. 文档目的与适用范围

本说明配合《OSuperBeauty 设计文档》（当前内核 Git 提交 `be2d1c1`，GitLab main，2026-12-27；历史平台版本 `7ae8b5e` 另行标注）提交，说明本队在“OS 内核实现”赛道中对文档撰写、代码组织、命名、注释、构建、测试与变更追溯所遵循的软件工程规范及自查结果。适用于 `kernel/`、`include/`、`boot/`、`user/`、`Makefile`、`tools/` 与 `mydocs/` 全部交付源码与文档。设计文档的概述与总结章节引用了本文档，本文件给出完整规范、示例、统计与合规检查。

## 2. 代码组织与模块边界

项目按职责分层，目录结构与构建规则一致：

TABLE: 表 1 代码目录与职责
| 目录 | 职责 | 关键文件 / 说明 |
|---|---|---|
| `boot/` | 双架构入口、`start()`、`main()`、内嵌 initcode | RISC-V 与 LoongArch 独立入口，通用初始化收敛到 `main()` |
| `kernel/proc/` | 进程/线程生命周期、调度、信号、exec、FP 上下文 | `proc.c`、`exec.c`、`signal.c`、`swtch.S` |
| `kernel/mm/` | 伙伴分配、页表、COW、缺页、用户拷贝、LA huge-TLB | `vm.c`、`buddy.c`、`kalloc.c` |
| `kernel/trap/` | 陷入/返回、时钟、中断、TLB refill、信号递送 | `rv/trap.c`、`la/trap.c`、`la/tlbrefill.S` |
| `kernel/syscall/` | 系统调用分派与按域实现 | `syscall.c` 与 `sysfile/sysproc/syssig/...` |
| `kernel/fs/` | VFS、ext4（lwext4）、ramfs、procfs/devfs、pipe、event | `VFS_ext.c`、`ramfs.c`、`pipe.c` |
| `kernel/net/` | 回环 TCP/UDP/AF_UNIX、socket 缓冲区 | `socket.c` |
| `kernel/lock/`、`kernel/util/`、`kernel/drive/` | 锁、字符串/打印、virtio/UART | 通用基础设施 |
| `include/` | 公共类型、结构体、函数原型、架构差异宏 | 头文件按模块镜像目录组织 |
| `user/` | 评测初始化与用户态辅助程序 | `init-rv.c`、`init-la.c` |

架构差异通过文件名后缀与目录隔离：RISC-V 专用实现位于 `*/rv/` 或 `*-rv.S`，LoongArch 位于 `*/la/` 或 `*-la.S`；`*_la_legacy.c` 为历史实现，已被 Makefile 排除，不参与构建。通用子系统只保留一份实现，架构相关逻辑收敛在启动、陷入、页表位定义、中断控制器与设备驱动边界。模块编号 M1 至 M8 与设计文档第 3 章一致。

## 3. 命名与编码风格

1. **命名**：函数与变量使用 `snake_case`；结构体使用 `struct proc`、`struct vma` 等小写前缀；常量与宏使用 `UPPER_SNAKE_CASE`（如 `PGSIZE`、`NPROC`、`SSTATUS_SIE`）；系统调用入口统一为 `sys_*`；架构专用函数带 `rv_*` / `la_*` 前缀。
2. **类型**：固定宽度类型统一使用 `uint64`、`uint32`、`uint8`、`int64` 等；物理/虚拟地址通过 `PA2PTE`、`PTE2PA`、`PGROUNDDOWN` 等宏显式转换，避免隐式截断。
3. **错误处理**：系统调用返回 Linux 约定的负 errno（`-EINVAL`、`-EFAULT`、`-ENOENT` 等）；内核内部资源失败时回退或返回错误，关键路径用 `panic` 断言保护不可恢复的状态不一致；异常路径必须在释放锁、标记子进程 VMA、刷新 TLB 后返回，禁止裸 `return` 泄漏资源。
4. **内存与边界**：禁止使用宿主 libc 与宿主分配器；内核使用 `-ffreestanding -nostdlib` 与逐函数 `-fno-builtin-*`（见 Makefile）。用户指针访问统一经 `copyin/copyout/copyinstr`、`walkaddr` 与 `user_prefault` 检查有效性与 `PTE_U`，非规范地址返回错误而不 panic。
5. **格式化**：4 空格缩进；函数左花括号不换行；控制流必须带花括号或严格单行；避免超长表达式；提交前使用 `make all`，工具链警告视为错误（`-Wall -Werror`）。

## 4. 代码注释规范

### 4.1 注释层次

- **文件/模块级注释**：说明模块职责、关键不变量、编译开关与架构差异。例如 `kernel/proc/proc.c` 中 FP/FCC 上下文、fresh 量子、进程槽位保留的说明；`kernel/trap/la/tlbrefill.S` 对 QEMU TLB 行为与 huge-TLB 槽位的说明；`kernel/mm/vm.c` 对共享零页、resident copy 与锁内不得缺页的说明。
- **不变量与并发注释**：对锁的持有条件、睡眠顺序、不能触发的路径给出明确注释。例如睡眠队列“先桶锁后进程锁”的顺序、`user_prefault` 在持锁前预建用户页的原因、`mappages_try` 的并发安装语义。
- **算法/常数来源注释**：对性能关键常数与取舍写明来源与适用边界，例如 `LA_DBLOCK_SIZE=128 KiB`、`B68_SLOTS=8`、b68 8 MiB 窗口、`LA_RT_CFS_SLICE`、`kernel_ie` 软件中断镜像、`fresh_ticks` 的 LA/RV 差异；被否决的方向（`cbo.zero`、LTO、UP 去原子锁等）保留在文档与注释中，避免重复出现同类问题。
- **历史故障注释**：对已修复的非显然 bug 保留原因与验证方法，例如 FP/FCC 缺失导致 Pagefaults 负值/iozone 污染、ext4 LRU/挂载锁缺失、`memmove` 重叠破坏 htree、共享页表 CLONE_VM trapframe 更新、syscall 层 `-O2` 误编译。

### 4.2 自查统计（当前工作树）

当前 `kernel/`、`include/`、`boot/` 共 184 个 C/头文件/汇编文件，约 96,526 行源码；其中注释行（文本行或块注释内）约 15,149 行，约占总行数 15.7%（统计口径：`kernel/`、`include/`、`boot/` 下 `.c/.h/.S`，2026-12-27 `be2d1c1` 工作树）。重点模块注释量示例：

TABLE: 表 2 重点文件注释行数（约）
| 文件 | 注释行数 | 重点说明 |
|---|---:|---|
| `kernel/proc/proc.c` | 871 | 调度、FP/FCC、fresh、锁序、进程槽位保留 |
| `kernel/fs/VFS_ext.c` | 778 | b68 缓存、orphan 丢弃、锁边界、读写热路径与编译修复 |
| `kernel/mm/vm.c` | 493 | 零页共享、resident copy、COW、batch pin、LA huge-TLB 边界 |
| `kernel/net/socket.c` | 359 | 环缓冲区、poll 唤醒、listener close 语义、接收侧零拷贝 |
| `include/proc/proc.h` | 245 | 进程字段、VMA 动态扩容、FP/ASID 元数据、cached_proc |
| `kernel/trap/la/tlbrefill.S` | 9（长注释块） | QEMU TLB 行为、huge-TLB 与 fresh-PTE 直填 |

注释原则：注释解释“为什么这样做/不变量是什么”，不重复代码字面含义；热路径只保留必要的不变量说明，性能数据与长推导放在 `mydocs/` 与设计文档中。设计文档中的问题案例（P1 至 P10）大部分在源码对应位置有注释或提交记录可查。

## 5. 锁、并发与内核红线

项目将以下规则作为代码审查与提交前检查的硬约束：

1. **自旋锁/关中断临界区禁止睡眠、禁止触发用户页缺页、禁止文件 I/O**。批量用户拷贝必须先 `user_prefault()` 建页，随后在锁内做 `memmove` 或 resident 拷贝；违反会在 `sched()` 或 `acquire()` 中触发 `panic("sched locks")` / `panic("acquire")`（B80 审计已复现并写入设计文档 P7）。
2. **固定锁序**：睡眠队列桶锁与进程锁遵守既有顺序；`p->lock` 与条件锁的释放/获取顺序在函数注释与设计文档中记录；跨子系统锁（VFS、ext4、b68、socket）不得反向嵌套。单 hart 且持锁关中断下的顺序假设已注明，多核化前需统一。
3. **并发状态一致性**：共享页表线程、fork/COW、页引用计数、VMA 拆分/合并、信号处理器表、共享 fd 表均由统一入口维护计数与失效；任何失败路径必须回滚已安装页/表项并释放引用。
4. **异常可恢复**：错误地址、非法参数、未知 trap、非对齐访问、缺页看门狗循环均转为错误码或信号，不直接 panic；资源池有上限（进程 512、fd 256、VMA 6144、ramfs 192 MiB、socket/环/包池）。

## 6. 构建、测试与验证流程

1. **官方镜像构建**：统一使用 `zhouzhouyi/os-contest:20260510` 中的交叉工具链（RISC-V gcc 13.3.0、LoongArch gcc 13.2.0、QEMU 10.0.2）；提交前在容器内执行 `make all -j12`，要求 RC=0 且生成 `kernel-rv`、`kernel-la`。平台编译错误 `-Werror=maybe-uninitialized`（`5a0e3b8` 的 `VFS_ext.c` 局部数组）说明平台 GCC 与本地镜像诊断不完全一致，历史 `7ae8b5e` 通过显式零初始化 `b68_useg us[2]/ds[2]` 修复；当前 `be2d1c1` 已在官方镜像重新编译通过（RV/LA 内核生成，LA 内核无未保存向量指令）；新增局部数组必须显式初始化。
2. **编译选项治理**：全局基线为 `-Wall -Werror -O3 -funroll-loops -fno-strict-aliasing -fomit-frame-pointer -ggdb -gdwarf-2`，并启用 `-fipa-pta -falign-functions=1 -falign-loops=1 -falign-jumps=1`；两架构均使用 fat LTO（`-flto -ffat-lto-objects`），RISC-V 保留 `-mno-relax`，LoongArch 使用 `-flto=8` 且 `string-la.o` 固定 `-fno-lto`；`sysproc/syssig/sysvm/sysfile` 使用 `-O2`（`sys_statx` 固定 `-O1`），其余 syscall 文件保持 `-O1`；热点文件按架构白名单开启 `-O3`；LoongArch 检查内核代码无未保存向量指令（手写 LASX 路径除外）。
3. **全量验证标准**：完整 21 个测试组 / 42 个架构分项、`panic=0`、`kerneltrap=0`、`deadline=0`、LTP 折算 1000、退出码 127 为 0、`rc=0`、墙钟在限制内，方允许将改动晋级 main 或提交平台。
4. **证据留存**：每个候选版本记录源码 commit、编译镜像、全量串口/评分日志与结果路径；性能改动先隔离 A/B，再全量回归；异常噪声与代码退化分开记录；看门狗按串口文件 mtime 判活。
5. **可追溯性**：`AGENTS.md` 与 `mydocs/` 记录每次实验的日期、版本、改动、结果、证据路径与否决原因；提交信息第一行包含核心改动与关键结果（如历史 `7ae8b5e` 注明平台 2794.1261、组内Intel i5-12400 `shift=1` 2793.9607；当前 `be2d1c1` 注明 v2309 移植已学优化到 37c9d1e+opt6 基线、局部热路径优化与官方评测 2795.2799）。
6. **区域赛交付与复现**：根目录 `Dockerfile` 基于官方评测镜像复现构建；`docs/` 集中存放设计文档、软件工程规范说明、AI 工具使用说明和评测记录；`README.md` 提供构建/运行/文档索引/演示视频入口；`NOTICE.md`、`LICENSE-GPL-2.0` 与 `LICENSE` 明确第三方组件、许可证与源码头声明。

## 7. 文档规范与版本对应

- 设计文档按“摘要—概述—代码组织与构建—模块完成情况（M1 至 M8）—关键问题定位与解决（P1 至 P10）—评测结果与性能分析—稳定性与性能工程—总结与展望—附录”组织；模块与问题双向互链，关键提交信息取自 Git 记录。
- 本说明与设计文档的分工：设计文档 §1.6 仅简述规范体系，§7.2 总结落实效果；本文件给出完整规范、注释统计、红线清单、验证流程与合规检查。AI 工具使用说明同样采用“设计文档 §6.4 概述 + 独立文档详细版”的方式。
- 所有性能数据标注版本、宿主/环境与统计口径；平台分与本地分不混写；被否决方向保留证据，避免只报喜不报忧。
- 设计变更同步更新设计文档与复核报告（如 `mydocs/93-design-doc-review-v2318-2026-12-21.md` 中的逐章复核与口径统一记录）。
- 文档与代码注释保持中英文技术术语一致：架构/寄存器/系统调用使用原英文名，解释使用中文；代码标识符与文档路径使用等宽格式。

## 8. 区域赛技术方案符合性检查

TABLE: 表 3 区域赛要求与交付物核对
| 要求 | 对应交付物 | 状态 |
|---|---|---|
| 完整工程文件、全部源代码（含注释）、辅助编译文件 | 仓库 `boot/`、`kernel/`、`include/`、`user/`、`Makefile` 等；注释统计见 4.2 | 已完成 |
| 可正确编译 OS Kernel 的 Docker 文件 | 根目录 `Dockerfile`、`.dockerignore`，基于官方镜像构建 `make all` | 已完成 |
| 自动测试平台完整通过记录与有效成绩 | `docs/评测记录.md`：当前版本 `be2d1c1` 平台 Accpted 2795.2799446436284（LTP raw 20190）；历史 `7ae8b5e` 平台 Accpted 2794.12609742246（LTP raw 20193）另行标注；历史组内Intel i5-12400 with shift=1 2793.9607 等 | 已完成 |
| 设计与分析文档（设计思路、实现重点、问题与解决方法、AI 工具说明） | `docs/OSuperBeauty_设计文档.pdf`：第 1 至 7 章（第 4 章关键问题定位与解决、第 6.4 节 AI 工具使用说明） | 已完成 |
| 软件工程规范与代码注释说明 | 本文件 `OSuperBeauty_软件工程规范与代码注释说明.*`，并在设计文档 §1.6、§7.2 呼应 | 已完成 |
| AI 工具名称与版本、使用目的和环节、主要提示词或交互方式 | `OSuperBeauty_AI工具使用说明.*` 及设计文档 §6.4 | 已完成 |
| 演示视频写入仓库 README | `README.md`“演示视频”章节（含百度网盘链接与提取码） | 已完成 |
| 第三方组件/借鉴源码在文档与源码头明确说明 | 设计文档 §1.6、`NOTICE.md`、`LICENSE-GPL-2.0`、`LICENSE` 及关键源文件头注释 | 已完成 |

## 9. 自查结论

- 目录分层清晰，架构差异隔离在 boot/trap/mm 位定义/drive 边界，通用子系统无重复实现。
- 关键路径（进程/调度/内存/文件/网络/锁）具备模块、不变量与并发注释，注释总量与重点文件覆盖良好；新增的问题案例与底层规则在源码/提交记录中可追溯。
- 构建、测试、锁红线与证据留存均形成可复用流程；当前版本 `be2d1c1` 已完成官方镜像编译、提交前本地全量门禁与官方平台评测（Accpted 2795.2799）；历史 `7ae8b5e` 平台 2794.1261 与组内Intel i5-12400 预验证记录按历史版本标注。文档体系（设计文档、软件工程规范、AI 工具说明、评测记录）已同步到 `be2d1c1` 最终口径。
- 仍需持续改进项：清理早期 bring-up 调试打印、继续补齐新增 fast path 的边界注释、统一 `mydocs/` 中个别旧数字口径、扩充可复现隔离测试脚本。

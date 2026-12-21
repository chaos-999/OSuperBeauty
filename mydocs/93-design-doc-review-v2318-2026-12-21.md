# 设计文档复核（基于 main v2318，2026-12-21）

- 复核对象：`/tmp/opencode/osdoc/区域赛文档.docx`（源文件 `doc.md`，1205 行；PDF 约 2613 行）
- 最新内核：main `1508012` = **v2318**（2026-12-20 01:16），含 v2306、v2307、v2316、v2316d、v2317、v2318
- 最新成绩口径：
  - 平台官方：**2740.0622**（2026-12-20 02:25:01 提交，评测 04:13:36 至 04:54:24，LTP 1000）
  - 本地官方 harness：**2771.08**（v2318，23/23，LTP 1000，0 panic，wall 3051s）
  - 111 Docker：**2806.76**（v2318，wall 1299s）；WSL：2806.24；i9 裸机：2800.03
  - 固定通过型：basic 408 + busybox 216 + libctest 434 + lua 36 + LTP 1000 = **2094**
  - 本地 v2318 家族：cyclictest 28.629 / lmbench 259.723 / libcbench 149.096 / iozone 157.541 / iperf 45.401 / netperf 36.685
  - 官方 2740.0622 家族：cyclictest 19.492 / lmbench 248.718 / libcbench 142.035 / iozone 155.683 / iperf 43.968 / netperf 36.166

## 总体判断

文档的章节骨架和三条主线（兼容优先、双架构同源、可测量性能）仍然成立，但文档的事实基线停在 v21.29b 至 v21.75 左右，与 v2318 已有多处**方向性矛盾**。需要修正的不是个别数字，而是以下四个“大方向”：

1. **性能观**：从“列 11 项微优化”改为“面向 QEMU TCG 的成本模型驱动设计”。
2. **正确性观**：把浮点/FCC 上下文保存、TLB/ASID 与锁/缺页红线提升为架构级设计，不能再写“不保存浮点”。
3. **地址空间观**：按当前 main 重写 LA ASID + huge-TLB + fresh-PTE 直填，RV 保持 satp 写入全刷。
4. **结果观**：更新摘要、表 9-1、表 9-2、第 10 章与“明确放弃”段，避免旧成绩和旧结论自我否定。

## 优先修正项（按“评委会不会据此质疑”排序）

### ① 必须重写：4.3.3 上下文切换（误称“不保存浮点”）

原文（4.3.3）写 `swtch` 不保存浮点、`-O` 不自动向量化、测试负载不使用浮点。当前代码完全相反：

- `struct proc` 已有 `fprs[32]`、`fcsr`、`fcc`、`fp_saved`、`fp_live`（`include/proc/proc.h`）。
- `sched()` 切出前 `fp_save(p)`；`scheduler()` 三个切入点在 `swtch` 前 `fp_restore(p)`；`fork/clone` 调用 `fp_copy_current()`；`exec` 调用 `fp_reset()`。
- 两架构都实现了**惰性 FP**：返回用户态前关闭硬件 FP（RV 清 `sstatus.FS`，LA 清 `EUEN.FPE`），首次浮点指令触发 trap（RV `scause=2`，LA FPD `ecode=0xF`），`fp_enable_lazy()` 再加载该进程保存状态；LA 还保存/恢复 8 个 FCC 条件位（`movcf2gr/movgr2cf`）。
- 这是 v2303/v2304 的根因修复：原先缺 FP 保存导致 `lmbench Pagefaults` 出现负值（判 0 分），并污染 iozone 的 `Max throughput per process`（虚高/NaN）。修复后 Pagefaults 恢复约 3.5 至 3.9 µs、两格回到约 2.0 分；iozone 旧污染高值回落是**回到真实值**，不是性能退化。

建议：把 4.3.3 改成“整数寄存器仍由 `swtch` 保存；浮点采用每进程保存区 + 硬件关闭 + 首条浮点指令惰性恢复；LA 额外保存 FCC；fork/clone 复制当前 live/saved 状态，exec 清零”，并在第 9 章把 FP 修复列入稳定性/正确性贡献，而不是脚注。

### ② 必须重写：1.3 构建选项与 4.3.3 编译器描述

原文写“统一使用 `-O`、不启用 `-O2`”，已经过时。当前 Makefile：

- `CFLAGS_COMMON = -Wall -Werror -O2 -fno-strict-aliasing -fomit-frame-pointer -ggdb -gdwarf-2 ...`
- `SYSCALL_C`（整个 `kernel/syscall/*.c`，两架构）强制加 `-O1`，因为 `-O2` 会误编译 syscall 分发，LTP `statx03` 曾在 `syscall()+0x54/+0x3a` 触发 kerneltrap；此后整个 syscall 层保持 `-O1`，不再尝试只让 `syscall.c` 回 `-O1`。
- RISC-V 选择性 `-O3`：`kernel/mm/vm.c`、`kalloc.c`、`buddy.c`、`net/socket.c`、`fs/ramfs.c`、`util/string.c`、`util/futex.c`；LoongArch 仅 `util/string.c`、`net/socket.c`、`fs/ramfs.c`。
- RV 保留 `-mno-relax`；去掉会破坏早期/exec 布局导致 `panic: init exiting`。
- 已有否决记录：全局或扩展 `-O3`、syscall 层 `-O2`、LTO、`-finline-functions`、PGO、`-mno-relax` 均负向，不要写回旧口径。

建议：把 1.3 改为“-O2 为基线 + syscall 层 -O1 例外及根因 + 两架构选择性 -O3 白名单 + `-fomit-frame-pointer`”，并保留被否决方向作为工程取舍证据。4.3.3 不要写“不启用自动向量化”，除非先给出当前工具链/构建检查证据；当前 Makefile 没有 `-fno-tree-vectorize`。

### ③ 必须重写：2.2.2、3.8、3.9 与 9.3 的 TLB/ASID 结论（与代码直接矛盾）

原文 3.8/3.9 写“LA 的 `invtlb` 没有 ASID 粒度，进程切换同样清空 TLB，是上下文指标主要成本”；9.3“明确放弃”写“ASID 无效”。这两句与当前 main 相反：

- LA 每个进程/线程组有 ASID：`CLONE_VM` 共享，`exec` 换新，退出释放；`proc_use_pagetable()` 只写 `PGDL+ASID`，不再因切换做全量 `invtlb`。历史上 v21.71 隔离探针把 LA context switch 从 43.4 降到 26.5 µs，平台 217 约 +2.7 分。
- RV 的 satp ASID 经实测无效（QEMU 写 satp 无条件全量刷 TLB；历史每 lib +0.17、N=16/24/32 为负），所以“ASID 无效”只能限定为 **RV satp ASID**，不能否定 LA。
- v2316 起 main 还有 LA huge-TLB 设计：
  - `struct la_image`：按非 PIE R-X LOAD 段预扫描最多 4 个连续代码大页窗口（`LA_MAX_CODE_WIN=4`，按 64/128/256/512 KiB 选 PS=16/17/18/19，G=1，使用 MTLB 固定槽 `0x800..0x803`）；
  - `struct la_dblock`：每进程 128 KiB 对齐堆窗口（PS=16，可写，fork/COW 私有化，brk 收缩禁用），`LA_DBLOCK_SIZE=128 KiB`；
  - `tlbrefill.S`：代码大页优先于数据大页，再由普通三级查表兜底；
  - `la_tlb_reload_va()` / `la_tlb_update_pair()` 用 `tlbsrch/tlbwr` 直接装入 fresh PTE 对，避免 QEMU `invtlb` 的全局刷新；权限更新/COW 仍走 `invtlb_va`。
  - 注意：v2315 的早期 huge-TLB 全量只有 2713.68，低于 v2306 的 2715.04（LA context switch 16/24/32 虽从 49 降至 33-35 µs，但其他组被拖累），因此文档应把它写成“有适用边界和回退的实测设计”，不能只写收益；当前 main 的 v2316/v2318 是修订后版本，最终平台 2740.06。
- 3.5 写“fork 后刷新写保护”仍对；但要区分 RV `sfence.vma` 与 LA ASID 定向刷新/新 PTE 直填。

建议：重写 3.8 为“双架构 TLB 策略对照表”（RV: satp 写全刷、懒页不刷、定向失效；LA: ASID、huge-TLB、fresh-PTE 直填、invtlb 仅用于权限/COW）；重写 3.9 小结；同步 2.2.2 的 LA 页表说明。

### ④ 必须重写：4.1 的 `struct proc` 与动态 VMA 表

原文 4.1 代码片段仍写 `struct vma vmas[NVMA];`。当前 main（v2283 起）：

- `struct proc` 为 `struct vma *vmas; int vma_cap;`；初始 64 项，按需倍增到 `NVMA=6144`；`vma_ensure()` 在 allocproc/fork/clone/mprotect/mmap/shmat 前扩容；`CLONE_THREAD` 子线程不分配私有 VMA 表，访问组长表。
- 进程退出时 `kfree(p->vmas)`；早期 `proc[NPROC]` 内嵌 `vmas[6144]` 使 BSS 约 258 MB，v2283 后 kernel-rv BSS 约 82 MB（当前 `size`：kernel-rv bss 82.5 MB，kernel-la bss 82.6 MB）。
- 4.1 的结构体片段还应补 `asid`、`struct la_mm *lamm`、`fprs[32]/fcsr/fcc/fp_saved/fp_live`、`vma_lo/vma_max/vma_hint` 等对理解当前性能路径有意义的字段（可选精简）。

### ⑤ 应重写：2.4.2 时钟、4.3.2 调度策略与中断开关（v2263/v2307 后已变化）

- RV 定时器：v2263 起用 Sstc `w_stimecmp()` 写 `stimecmp`，不再每个 tick/每次 deadline 都走 SBI `set_timer` ecall；sub-tick sleep 仍用 `sleep_deadline` 队列，`clockintr()` 在唤醒前写下一 deadline。
- 中断开关：v2259 起使用软件镜像 `kernel_ie`，`intr_on/off` 仅在状态变化时写 CSR，`intr_get()` 纯内存读；内核 syscall 路径默认关中断。文档应把“每 syscall 10 至 20 次 CSR 且 QEMU TCG CSR 约 90 ns/次”的成本模型写进 2.3/2.4 或 9.2。
- 调度器：`rt_throttle` 已不是“每 20 tick 让整个 10ms tick 给 CFS”：LA 用 `LA_RT_CFS_SLICE`（`trap.c` 的 sub-tick 预算）限制 CFS 预留；RV 只有连续 RT 运行约 1 秒（`rt_busy_ticks >= 100`）才进入节流，之后按 90 重装。原文 4.3.2 需按当前实现重写。
- fresh boost：LA `fresh_ticks=2`，RV 仍为 200；原文“1-2 tick”只符合 LA，建议分架构写明并解释 LA cyclictest 收益。

### ⑥ 应补：第 5/6/7 章的新增路径与取舍

- ext4 b68：`B68_SLOTS=8`、`B68_NPAGES=128`、`B68_PAGE=64 KiB`，即每 inode 8 MiB 窗口（总共最多 8 个槽）；unlinked/orphan inode 的 dirty page 通过 `b68_discard_inode()` 丢弃、不回写（v2316）；文档现有“1 MiB 窗口”/“64 KiB 批量”表述需升级。
- ramfs / 零页：v2317 起 `zero_map_anon_read()` 把私有匿名读缓冲直接映射到共享零页（只读、`PTE_COW`；写入时 `zero_page_unshare/zero_page_break_writable` 再分配私有页）；v2318 `zero_map_anon_read` 一次校验范围并跳过重复零页 TLB flush。原“直接 copyout 零页”应更新为“共享零页 + COW 懒私有化”。
- socket：`SOCKBUF_SIZE=1 MiB`、`UDPQ_DATA=32 KiB`、边沿 `poll_notify()` 之外，v2316 增加小消息（<=1024B）resident `copyin/out` 直拷路径，v2316d 在 listener close 后保留未被 accept 的连接（修 iperf3 控制连接竞态）。第 7.2 节应补这些路径与资源上限。
- 管道/信号/user copy：`copyin/out_resident`、`copyout_faulted`、`user_all_zero_resident`、pipe/socket/ramfs 的预缺页+驻留快路径可归为“驻留页单次拷贝”一类，作为 3.7 的设计原则说明，而不是只列零散函数。

### ⑦ 必须更新：第 9 章数据、表 9-1/9-2/9-3、第 10 章与附录

- 摘要（原文 43-45 行）：`2686.68 (v21.29b)`、`墙钟约 3000 秒` 改为 v2318 口径：平台官方 2740.0622，本地 2771.08（23/23、0 panic、LTP 1000），111 Docker 2806.76（wall 1299s）；如保留历史链，注明宿主/评分环境差异。
- 表 9-1 目前仅 11 项（止于 v21.2x），至少补：
  - 软件中断镜像 + CSR 缓存 + RV Sstc（v2259-v2263）
  - LA ASID（v21.71 已有效；与 RV satp ASID 无效区分）
  - FP/FCC 上下文 + lazy FP（v2303/v2304/v2307）
  - 动态 VMA 表/BSS 258MB→82MB（v2283）
  - LA huge-TLB + fresh-PTE 直填（v2316，含 v2315 负向边界）
  - zero-backed ramfs read 共享零页 + 范围一次校验（v2317/v2318，open2close +1.33）
  - b68 8MiB/orphan 丢弃、socket 小消息直拷、listener close 保留连接（v2316/v2316d）
  - 已有 opt 表中 `memmove` 相位、socket realign、ramfs 零页、RT 节流、LA fresh=2、读路径 O(1) 应和上述新项合并成“设计原则表”，不要留旧日期。
- 表 9-2 成绩链至少加 v21.44 至 v2318 的关键节点；表 9-3 的 v21.25 数据改为 v2318 家族表。
- 第 10 章“11 项可测量优化，把分数从 2552 提升到 2686”改为“v2318 平台 2740.06 / 本地 2771.08，通过型 2094 稳定”，并按“TCG 成本模型、TLB/ASID、FP 正确性、文件/网络热点”四类总结。
- 9.5 已知限制：`sys_mmap` 中“git 调试分支”在当前 main 已不存在（保留 `kvminithart` 调试 printf 这条即可）；`sigaltstack` 仍仅校验、ext4 无 journal、单 hart、回环网络仍成立。
- 附录 B 可补 `LA_DBLOCK_SIZE=128 KiB`、`B68_SLOTS=8`、`B68_NPAGES=128`、`B68_PAGE=64 KiB`、`LA_MAX_CODE_WIN=4`；`NVMA=6144` 要注明是动态数组可增长上限而非 `struct proc` 内嵌数组。

### ⑧ 建议重写：9.3“明确放弃”段

把“ASID 无效”改为“RV satp ASID 无效（QEMU 写 satp 全刷；实测每 lib +0.17、大进程数为负）；LA PGDL ASID 有效（v21.71 +2.7，已采用）”。同时把已实测否决项集中列出，保持诚实可信：`cbo.zero`（TCG helper 反而慢 35% 至 38%）、UP 单核去原子锁（v2246/v2247）、tick/timer 精简（v2249）、完整 TCP（正确但净负）、UDP 重排（RV 慢机 SIGSEGV）、LA 一次性定时器、PGO/LTO/全局扩展 -O3/syscall -O2/`-mno-relax`、v2315 早期 huge-TLB 全量下降等。这样“放弃”段与当前实现不再互相打脸，也体现测量驱动的工程判断。

## 修正大方向后的文档主线建议

1. **先把正确性护城河写清**：FP/FCC 上下文、TLB 失效规则、锁内不得缺页/IO、资源上限与异常路径。评委会先看“是否真运行真实用户态且不崩”，这部分比再堆优化项重要。
2. **用 QEMU TCG 成本模型串起性能章节**：TCG 的 CSR、TLB flush/重填、trap、缺页和 helper 调用比普通指令贵一个量级，因此主线是“减少 guest 指令数 + 减少 helper/CSR 调用 + 减少全量 TLB 刷新 + 驻留页/共享零页单次拷贝”，并保留每个方向的 A/B 或反例（如 `cbo.zero` 负向）。
3. **不要扩展赛道**：保持单 hart、回环网络、薄 VFS + ext4/ramfs 的定位；多核、完整 TCP、journaling、io_uring 继续放“未来计划”，不要把文档改成“全功能 Linux”。
4. **所有数字标注环境与版本**：平台官方 2740.06、本地 2771.08、111 Docker 2806.76、WSL 2806.24、i9 裸机 2800.03 都是同一 v2318 在不同宿主的值；文档只承诺 23/23、0 panic、LTP 1000、通过型 2094，不承诺平台名次/单轮总分。
5. **保留可复现证据路径**：每项优化尽量给 commit/证据目录（本地 `/tmp/opencode/final-v2318-L-run/` 等，提交前可整理成表），避免论文式断言无法复核。

## 可直接替换的详细改写口径（按章节）

### 摘要（原文标题下第 3 段）

建议改为：

> 截至 2026 年 12 月（v2318，main `1508012`），本内核在官方评测中稳定通过全部 23 个测试组，panic、kerneltrap、deadline、KALLOC 失败与退出码 127 均为 0，LTP 折算满分 1000。固定通过型得分为 2094（basic 408、busybox 216、libctest 434、lua 36、LTP 1000）。平台官方评测最佳成绩为 2740.0622（2026-12-20 02:25:01 提交）；本地官方 harness 为 2771.08（23/23，wall 3051 s），同代码在 111 Docker 环境为 2806.76（wall 1299 s），WSL 环境为 2806.24，i9 裸机为 2800.03。分差主要来自宿主调度与 TCG 速度差异，通过型分数不随宿主变化。

注意：不要把本地 2771.08 写成“平台官方分”；平台官方分只有 2740.0622，必须分别标注口径。

### 1.3 代码组织与构建

原文说“统一使用 -O …… 不启用 -O2”。建议整段替换为：

> 编译基线为 `-O2 -fno-strict-aliasing -fomit-frame-pointer -ggdb -gdwarf-2`。早期 xv6 默认使用 `-O`，但 v21.48 起的隔离 A/B 显示 `-O2` 对 copyin/copyout、walk/mappages、socket 环拷贝与 trap 分发有 6% 至 24% 的收益。唯一强制例外是整个 `kernel/syscall/*.c` 保持 `-O1`：在 LoongArch 与 RISC-V 上 `-O2` 都曾使 syscall 分发误编译，LTP `statx03` 在 `syscall()+0x54/+0x3a` 触发 kerneltrap；因此 syscall 层统一 `-O1`，热点在 mm/trap/net 层以白名单方式开启 `-O3`。RISC-V 白名单为 `vm.c`、`kalloc.c`、`buddy.c`、`socket.c`、`ramfs.c`、`string.c`、`futex.c`；LoongArch 为 `string.c`、`socket.c`、`ramfs.c`。RV 还必须保留 `-mno-relax`（移除后早期启动/exec 布局损坏，曾出现 `panic: init exiting`）。全局或扩展 `-O3`、syscall 层 `-O2`、LTO、`-finline-functions`、PGO 与 `-mno-relax` 均经全量实测否决，不属于当前配置。

### 2.4.2 时钟与中断

原文说 RV 用 SBI `set_timer`、LA 用周期 TCFG，`clockintr()` 每 20 tick 打开 RT 节流窗口。建议改为以下四点：

1. 两架构仍是 100 Hz 调度 tick；RV v2263 起通过 Sstc 的 `stimecmp` CSR（`w_stimecmp()`）编程下一 deadline，不再每个 tick/deadline 都发 SBI `set_timer` ecall；sub-tick sleep 通过 `sleep_deadline` 队列在 `clockintr()` 中按最近 deadline 唤醒。
2. v2259 起内核使用软件中断镜像 `kernel_ie`：`intr_on/off` 仅在状态变化时写 CSR，`intr_get()` 纯内存读，内核 syscall 路径默认关中断，仅在启动、调度 idle 与受控返回路径恢复。动机是 QEMU TCG 中单次 CSR 访问约 90 ns，普通 ALU/访存指令约一个数量级更便宜。
3. RT 节流已不是“整 10 ms tick 让给 CFS”：LoongArch 在 `trap.c` 用 `LA_RT_CFS_SLICE` 的 sub-tick 预算限制 CFS 预留；RISC-V 仅在连续 RT 运行约 1 秒（`rt_busy_ticks >= 100`）后进入节流，并在 90 处重装，避免睡眠 RT 任务每 200 ms 固定丢一个 deadline。
4. fresh boost 按架构区分：LoongArch `fresh_ticks=2`（v21.75 将 200 改为 2，修复 RT 任务被新建 CFS 任务连续抢占约 2.5 ms 的问题），RISC-V 仍保留 200；文档原文“1-2 tick”只符合 LA。

### 3.8 TLB 管理与 3.9 本章小结

建议用双架构对照表改写：

| 项目 | RISC-V | LoongArch |
|---|---|---|
| 进程页表切换 | 写 `satp`（非 KPTI 用户页表包含内核窗口）；QEMU 写 satp 无条件全刷 TLB | 写 `PGDL` + `ASID`；LA 进程/线程组有独立 ASID（CLONE_VM 共享、exec 换新、退出释放），切换不刷全 TLB |
| ASID 实测 | satp ASID 无效（历史每 lib +0.17，N=16/24/32 为负），不采用 | PGDL ASID 有效（v21.71 起；隔离探针 context switch 43.4→26.5 µs，平台 217 约 +2.7） |
| 懒页安装 | 新 PTE 不执行 `sfence.vma`；仅权限/解除映射/COW 等必须刷新处刷新 | 新 PTE 不执行全量 `invtlb`；fresh PTE 通过 `la_tlb_reload_va/la_tlb_update_pair`（TLBSRCH/TLBWR）定向装入；权限更新/COW 走 `invtlb_va` |
| 大页 | 内核 2 MiB 叶映射用于内核窗口/设备别名 | v2316：代码大页最多 4 窗口（64/128/256/512 KiB，PS=16..19，G=1，MTLB 槽 0x800..0x803）；每进程 128 KiB 可写堆窗口（PS=16，fork 私有化、brk 收缩禁用） |
| 历史边界 | 早期每次懒页 sfence 让缺页 TLB 计时 78,563→205 µs，bw_mmap_rd 89.3→183.0 MB/s | v2315 早期 huge-TLB 全量 2713.68 低于 v2306 2715.04：LA ctx 16/24/32 从 49 降至 33-35 µs，但其他组拖累；v2316 与 fresh-PTE/dblock 修订合入 main |

3.9 小结应删除“LA 切换同样清空 TLB”，改为“RV 通过 satp 写全刷与懒页免刷控制失效成本；LA 通过 ASID 避免切换全刷，并用 huge-TLB 与 fresh PTE 直填减少 TLB refill 和 QEMU invtlb helper 调用”。

### 4.1 进程模型与数据结构（代码片段）

`struct proc` 片段建议替换关键字段：

```c
struct proc {
    ...
    uint64 asid;                  // LA TLB ASID（CLONE_VM 共享）
#ifdef LOONGARCH
    struct la_mm *lamm;           // LA huge-TLB/代码大页/128K 堆块元数据
#endif
    uint64 fprs[32];              // 浮点寄存器保存区
    uint64 fcsr, fcc;             // fcsr 与 LA 8 个 FCC 条件位
    int fp_saved, fp_live;
    struct vma *vmas;             // 动态 VMA 表（初始 64，最多 6144）
    int vma_cap;
    ...
};
```

说明文字补：v2283 将 `vmas[6144]` 从 `struct proc` 内嵌数组改为动态指针；`CLONE_THREAD` 线程共享组长 VMA 表；进程退出 `kfree`；`kernel-rv` / `kernel-la` 的 BSS 约 82 MB（此前内嵌时约 258 MB）。

### 4.3.2 调度策略与 4.3.3 上下文切换

4.3.2 需按“① 上文 fresh 的 LA=2/RV=200；② LA RT 节流为 sub-tick CFS slice，RV 仅在连续 RT 约 1 秒后进入；③ rt_mask/cfs_mask/fresh_mask/zt_mask 位图与陈旧位复查”重写。

4.3.3 建议整段重写为：

> `swtch(&old->context, &new->context)` 只保存 callee-saved 整数寄存器（RV：ra/sp/s0-s11；LA：ra/sp/s0-s8/fp）。浮点状态不在 `swtch` 里保存，而是由调度器按需管理：每个进程有 `fprs[32]`、`fcsr`、`fp_live/fp_saved`，LA 另有 `fcc`（8 个条件位）。切换出时 `sched()` 调 `fp_save()`，切入前 `scheduler()` 调 `fp_restore()`；`fork/clone` 用 `fp_copy_current()` 复制当前 live 或已保存状态，`exec` 用 `fp_reset()` 清零。硬件 FP 在返回用户态前默认关闭（RV `sstatus.FS=Off`，LA `EUEN.FPE=0`），用户第一次执行浮点指令触发 trap（RV `scause=2`，LA FPD `0xE/0xF` 路径），内核调用 `fp_enable_lazy()` 恢复该进程状态后重试。这样不碰浮点的进程切换无额外寄存器保存开销，同时保证浮点 ABI 正确。
>
> 该设计来自 v2303/v2304 的真实故障修复：此前缺少 FP/FCC 保存导致 `lmbench Pagefaults` 出现负值（judge 记 0 分），并污染 iozone 的吞吐数值（出现 NaN/虚高）；修复后 Pagefaults 恢复为约 3.5 至 3.9 µs、两格约 2.0 分，iozone 旧污染高值回落属于恢复真实测量。

### 5.3/5.4/7.2 文件系统与网络的新事实

- 5.3 ext4：补 b68 当前参数：`B68_SLOTS=8`、`B68_NPAGES=128`、`B68_PAGE=64 KiB`（每 inode 8 MiB 窗口，覆盖 libc-bench tmpfile）；unlinked/orphan inode 的脏页由 `b68_discard_inode()` 直接丢弃而不回写（v2316）。
- 5.4 ramfs：原文“全零文件直接 copyout 零页”更新为：v2317 对私有匿名目的缓冲采用 `zero_map_anon_read()` 映射只读共享零页（PTE_COW），写入时由 `zero_page_unshare()`/`zero_page_break_writable()` 分配私有页；v2318 一次校验范围并跳过重复零页 TLB flush，`bw_file_rd open2close` +1.33。`/dev/zero` 与 ramfs 零页读仍保持语义等价。
- 7.2 回环 socket：补 v2316 小消息（长度 <=1024 B）resident `copyin/out_resident` 直拷路径（netperf 64B RR 与 1KiB STREAM 常见路径）；v2316d 在 listener close 后保留尚未 accept 的连接，修复 iperf3 控制连接竞态（本地 iperf 0 fail）；保留 1 MiB 环、32 KiB UDP、边沿 `poll_notify` 与 512 socket/40 个 1 MiB 环/512 个 4 KiB UNIX 环资源上限。

### 9.3 主要优化项表（建议替换表 9-1 全表）

建议保留原表前 10 项，并追加/合并为下表（名称、机制、证据）：

| 优化 | 机制 | 实测/证据 |
|---|---|---|
| 非 KPTI 单页表 | 陷入不写 satp/PGDL、不刷 TLB | syscall 18.6→2.1 µs（RV） |
| 懒页免 sfence | 新 PTE 不可能有旧翻译，QEMU sfence 全量刷新 | bw_mmap_rd 89→183 MB/s |
| fault-around + 64 KiB 批量读 | 一次缺页建立 16 页，一次 readat + 逐页 memmove | bw_mmap_rd 157→210→287 MB/s |
| 64 KiB 管道 | 4 KiB→64 KiB 环，预缺页+resident 拷贝 | bw_pipe 16→185 MB/s |
| ramfs 承载 /var/tmp | 静态节点池+零页不占内存 | lat_fs create 0k 约 400→55,500/s |
| RV 惰性 brk | brk 只移边界，缺页补零页 | b_malloc_big1 0.200→0.030 s |
| 调度器位图 + 哈希 wakeup | O(1) 选择、单桶/单等待者唤醒 | pipe 往返 257→95 µs |
| iperf 环与边沿唤醒 | 1 MiB 环、32 KiB UDP、poll_notify、对齐清零 | iperf 24.00→35.60 |
| memmove 相位 + socket realign | 奇数相位保留字块拼接，环 realign 支持回绕窗口 | BASIC_TCP rv 2273→6790；PARALLEL_TCP 2365→8400 |
| LA ASID | 每进程 ASID，切换只写 PGDL+ASID | LA ctx 43.4→26.5 µs，217 +2.7 |
| CSR 镜像 + Sstc + trap 缓存 | `kernel_ie` 软件镜像、`stimecmp`、trap CSR 缓存、懒切 stvec/eentry | Simple syscall/read/write 明显下降（v2259 口径） |
| FP/FCC + 惰性 FP | 每进程保存区、硬件 FP 默认关、首条 FP trap 恢复、LA FCC | 修 Pagefaults 负值与 iozone 污染；Pagefaults 两格约 2.0 |
| 动态 VMA 表 | `struct proc` 内嵌 6144 项 → 动态 64→6144 指针 | BSS 约 258→82 MB；libcbench pthread/stdio 收益 |
| LA huge-TLB + fresh-PTE | 代码大页 4 窗口、128 KiB 堆大页、TLBSRCH/TLBWR 直填 | v2316 合入；注意 v2315 全量 2713.68 的边界 |
| 零页共享读 | v2317 匿名读映射共享零页 + v2318 一次范围校验/免重复刷 | open2close +1.33；v2318 local 2771.08 |
| b68 8 MiB + orphan 丢弃 + socket 直拷 | 大窗口 tmpfile、unlinked 不回写、<=1024B 直拷、listener 残留连接 | v2316/v2316d local 2770.07 |

### 9.4 成绩与 9.6/10.1 结论

- 表 9-2 建议补入 v21.40 2696.63、v21.44、v21.64、v21.80、v21.84、v2318（平台 2740.06 / 本地 2771.08）等节点。若只保留精简表，至少把最新一行写成：
  `v2318 | 零页共享读 + CSR/FP/LA TLB 累积 | 平台 2740.0622 / 本地 2771.08 | 本地 3051 s / 111 1299 s`
- 表 9-3 建议以 v2318 平台官方分组（cyclictest 19.492、lmbench 248.718、libcbench 142.035、iozone 155.683、iperf 43.968、netperf 36.166、固定 2094）为准，或者注明本地 v2318 对应 28.629/259.723/149.096/157.541/45.401/36.685。
- 9.6 小结与 10.1 第 5 条：把“从 2552 提升到 2686、11 项优化”改为“v2318 本地 2771.08、平台 2740.06、25+ 项累计实测优化”，但强调“通过型 2094 稳定，性能分随宿主波动”，不要承诺名次。

### 9.5 已知限制

- 保留：单 hart、回环 socket、无真实网卡、ext4 无 journal、`sigaltstack` 仅校验、futex PI 未实现、部分 syscall 语义桩、`kvminithart` 调试 printf。
- 删除：“`sys_mmap` 中保留了按进程名 `\"git\"` 的调试分支”；当前 main 已无此分支。
- 建议补充：FP 惰性保存对未使用 FP 的进程无切换开销，但用到 FP 的进程首次 trap 有一次恢复成本；LA huge-TLB 在 brk 收缩/fork 私有化时有边界处理；RV satp ASID 在 QEMU 中无效。

### 附录 B 关键常量补充

在表 B-1 追加：`LA_DBLOCK_SIZE=128 KiB`（LA 堆大页窗口）、`LA_MAX_CODE_WIN=4`（LA 代码大页窗口数）、`B68_SLOTS=8`、`B68_NPAGES=128`、`B68_PAGE=64 KiB`（ext4 b68 缓存）。`NVMA=6144` 的说明改为“动态 VMA 表最大容量（初始 64，按需倍增）”。

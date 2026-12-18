# 2026-12-18 LA TLB 慢机优化记录（v2308 至 v2315）

## 结论摘要

- 217 当前最佳仍是 **v2306 = 2715.04**，main 未改动，平台官方仍为 2720.74（v21.84/v2263），SSO 过期未提交。
- 结构性瓶颈确认：LoongArch QEMU 10.0.2 的普通 4KB STLB 是 **8 路组相联、256 组**（按 VA bits [20:13] 索引），另有 **64 项全相联 MTLB**（索引 0x800 至 0x83f）。当 16 个进程映射相同代码/堆/栈 VA 时，每组需要超过 8 个 ASID 项，上下文切换出现明显台阶。
- 慢机上的 `lmbench lat_ctx` 现象：2/4/8 进程约 30 至 31us，16/24/32 进程约 54 至 61us；N=16 时一次运行累计约 9200 次 TLBR，热页为 3 个代码页、6 个数据/堆页、1 个栈页。

## 已完成实验与证据

### 1. v2308：LA STLB 双拷贝到 MTLB（已弃用）

- 做法：每次 `tlbfill` 后额外 `tlbwr` 到 MTLB 64 项池。
- 首次全量因 invalid 路径漏 `tlbfill` 在 `pthread_cond_smasher` 卡死，修复后全量：
  - `score = 2711.64`（wall 3388s，rc=0，无 panic）。
  - 分组：io 151.98 / lm 233.87 / lc 129.43 / np 33.67 / ip 41.17 / cy 27.52。
  - LA context switch 16/24/32：49.3→52.8、51.4→54.7、51.8→55.0，无收益且略变慢。
- 结论：64 项池容量不足，且每次 TLBR 都镜像增加开销；弃用。

### 2. QEMU LoongArch TLB 机制确认

通过 QEMU 10.0.2 源码（`target/loongarch/cpu_helper.c`、`target/loongarch/tcg/tlb_helper.c`）与反汇编确认：

- STLB：8 ways × 256 sets，每项覆盖 8KB（ELO0/ELO1 各一个 4KB 页），组索引 `(VA >> 13) & 0xff`。
- MTLB：索引 0x800 至 0x83f，共 64 项，按顺序线性搜索；支持 PS 可变页大小（PS 存在 `tlb_misc[53:48]`）。
- TLB 项 G 位是 ELO0 bit 6；G=1 时忽略 ASID 匹配。
- `invtlb 0x2` 清除所有 G=1 项；`invtlb 0x4` 按 ASID 清除非 G 项；`invtlb 0x5` 按 ASID 清除指定 VA 的非 G 项；`invtlb 0x6` 按 ASID 或 G 清除指定 VA。
- `helper_tlbwr` 在 TLBR handler（`TLBRERA.ISTLBR=1`）内写入时，读取 `TLBREHI`、`TLBRELO0/1` 与 `TLBIDX` 的索引，并保留 ELO 标志位。

### 3. 短探针结果（217，glibc `lmbench_all lat_ctx -P 1 -s 32`）

- **v2309p 基线**（v2306 + 仅运行 lat_ctx）：
  - 2: 30.59us，4: 30.10us，8: 31.23us，16: 58.86us，24: 62.26us，32: 61.06us。
- **v2310p**（按 `(VPPN,ASID)` 哈希直接映射到 64 项 MTLB）：
  - 2: 30.48，4: 30.91，8: 31.58，16: 54.67，24: 63.20，32: 62.79。
  - 16 有小幅改善，但 24/32 无收益，说明热工作集远大于 64 项或哈希冲突严重；未采用。
- **v2313p**（TLBR/COW 统计探针）：
  - N=8：32.67us，TLBR total=1149，idx=1149，unique=546，maxsz=`0x120205000`，COW total=181。
  - N=16：59.21us，TLBR total=9198，idx=9198，unique=718，maxsz=`0x120205000`，COW total=331。
  - 热 VA（按 8KB 对归一化）：
    - 代码：`0x12000c000`、`0x120060000`、`0x1200be000`（均在首个 1MB 内，set 6、48、95）。
    - 数据/堆：`0x1201e2000`、`0x1201ec000`、`0x1201ee000`、`0x1201f0000`、`0x1201f2000`、`0x1201f4000`（set 241、246 至 250）。
    - 栈：`0x3fffdfffe000`（set 255）。
  - COW 日志显示栈与堆页（如 `0x1201ec000`）在 fork 后被多个子进程 COW 写坏，堆/数据页不能安全使用 G 位共享。
- **v2314p**（仅对 `[0x120000000, 0x120100000)` 代码页强制 G 位）：
  - 2: 30.56，4: 30.19，8: 31.40，16: 54.45，24: 56.76，32: 57.10。
  - N=16 相对基线节省约 4.4us，验证 G 位思路有效；但单独代码页 G 仍不足以跨过约 40.8us 的平台基线，需要同时压缩数据/堆热页。

## v2315 组合候选实现（已编译，短探针运行中）

树位置：`/mnt/data/opencode/agents/v2315`；217 短探针树：`/mnt/data/opencode/agents/v2315p`（复制 v2315 并用 v2309p 的 lat_ctx probe init）。

### 代码段大页

- 在 exec 时预扫描 ELF LOAD 段，选最大的对齐 R-X 前缀：
  - 支持窗口大小 1MB、512KB、256KB、128KB、64KB（对应 PS=19、18、17、16、15）。
  - 条件：非 PIE（load_bias=0）、p_flags 含 EXEC 且不含 WRITE、filesz >= 窗口、vaddr 对齐窗口。
  - 用 `kmalloc_nz` 分配连续块，建立 4KB PTE（保持原有可写语义）并加载 ELF 段；`loadseg` 直接写入连续块。
  - 在 image 元数据中记录 `code_va/size/mem/elo0/elo1/ps/code_ok`；ELO 带 G 位且 D=0，挂到 MTLB 固定槽 0x800。
- 进程切换时通过 `la_mm_sync` 检查 image generation，切换不同 image 前执行 `invtlb 0x2` 清 G 项。
- 若向代码窗口写入触发 PME，`la_code_disable` 关闭该 image 的代码大页并清 G，回退 4KB 路径。
- `mprotect/mmap/munmap` 触及代码窗口时同样禁用代码大页（`la_huge_touch_range`）。

### 数据/堆窗口大页

- 每个 LA 进程的 exec 记录 `dheap_va = heap_start & ~(128KB - 1)` 候选窗口；V2313p 测得 `maxsz=0x120205000`，覆盖完整 `[0x1201e0000, 0x120200000)` 窗口。
- 首次堆缺页时 `la_dblock_ensure` 分配 128KB 连续块（`kmalloc` 清零，page_ref 设置 sentinel 避免被逐页 `kfree`），并把窗口中已有 PTE（数据段尾部等）迁移进块。
- 当 `p->sz >= dblock->va + 128KB` 时启用 PS=16 的 MTLB 大页，ELO0/1 分别映射两个 64KB 页，D=1 可写；每进程固定槽 `0x810 + (asid & 0x1f)`。
- fork 时为子进程复制一份独立的 128KB 堆块并重映射子进程窗口 PTE，同时恢复父进程窗口 PTE 为可写，避免共享块被 COW 写坏；`la_mm`/`la_image`/`la_dblock` 带引用计数。
- CLONE_VM 线程共享 `la_mm` 并增加 mm 引用计数。
- `sys_brk`/`growproc`、`sys_mmap/munmap/mprotect`、`trap.c` 堆缺页与代码 PME 路径均已加 hook。

### 关键文件

- `include/asm.h`：补充 SAVE2/SAVE3、TLBRBADV、ASID、TLBIDX、TLBREHI 定义。
- `include/platform.h`：补充 `PTE_G`。
- `include/proc/proc.h`：`struct la_image`、`struct la_dblock`、`struct la_mm` 与 `proc->lamm`。
- `kernel/mm/vm.c`：大页/TLB 元数据、块分配/迁移、fork fixup、mm sync、窗口失效辅助函数。
- `kernel/trap/la/tlbrefill.S`：TLBR handler 先检查代码/数据窗口并安装 MTLB 大页，否则走原页表回填路径。
- `kernel/proc/proc.c`：allocproc/fork/clone/freeproc/growproc/proc_use_pagetable 适配。
- `kernel/proc/exec.c`：LA exec 预扫描、连续代码块映射、image/mm 元数据提交与失败清理。
- `kernel/trap/la/trap.c`：堆缺页进入 dblock、代码大页写故障禁用处理。
- `kernel/syscall/sysproc.c`：`mmap/munmap/mprotect` 窗口失效 hook。

### v2315p 首轮短探针结果（217，glibc lat_ctx）

首次运行结果：

- 2: 32.56us，4: 32.10us，8: 32.67us，16: **37.30us**（基线 v2309p 为 58.86us），24: 57.42us，32: 69.12us。
- 无 panic / kerneltrap / vma lazy touch failed，LATCTX st=0。
- 结论：
  - 代码大页 + 128KB 堆窗口大页在 N=16 上收益巨大，说明方向成立。
  - N=24/32 明显异常，怀疑 MTLB 槽位冲突：原实现使用 `0x810 + (asid & 0x1f)`，仅 32 个槽且不同 ASID 范围可能碰撞；已改为 `asid mod 63 + 1 + 0x800`（槽位 0x801 至 0x83f，代码大页占 0x800），正在重新编译并运行短探针复测。
  - N=2/4/8 比基线慢约 1 至 2us，与 MTLB 搜索路径替代原先 STLB 命中有关，后续若 N=16/24/32 收益稳定可接受。

### v2315p 第二轮短探针结果（槽位改为 asid mod 63）

- 2: 32.60us，4: 32.16us，8: 32.63us，16: **37.14us**，24: **37.63us**，32: **38.27us**。
- 对比基线 v2309p：16 58.86→37.14，24 62.26→37.63，32 61.06→38.27；N=16/24/32 全部稳定在约 37 至 38us，证实第一轮 N=24/32 异常是 MTLB 槽位碰撞导致。
- 无 panic / kerneltrap / vma lazy touch failed，LATCTX st=0。
- N=2/4/8 比基线慢约 1.5 至 2us，原因是热点页改为走 MTLB 搜索而非直接 STLB 命中，属小宿主开销。

### 当前状态与风险

- v2315 已通过本地官方镜像 `make all -j12` 编译（kernel-la 3780224 bytes，kernel-rv 3802208 bytes）。
- 已同步完整 v2315 到 217 并启动 23 组全量评测（`/srv/oscomp/archive/runs/v2315-217`），结果尚未返回。
- 若全量验证无 panic/hang 且分数高于 v2306 2715.04，再考虑晋级 main。

### v2315 首次 217 全量结果（失败，根因已定位并修复中）

- 结果：`rc=137`（看门狗 stall 600s 杀），wall 3367s，无 panic/kerneltrap；RV 全部完成，LA 卡在 `iozone-glibc`。
- LA 已完成组里有大量用户态内存损坏现象：
  - `libcbench-glibc` 启动即报 glibc `corrupted size vs. prev_size`、`free(): invalid next size` 等；
  - `lmbench-glibc` 的 `lat_proc shell` 对 `/tmp/hello` 持续报 `Exec format error`，`lat_fs`、`bw_mmap_rd` 等单元格大量失败；`lmbench_all` 还出现 glibc `malloc.c sysmalloc assertion failed`。
- 定位根因：**代码大页窗口与 128KB 堆大页窗口可能重叠**（小镜像如 libc-bench、iozone 的 R-X 前缀与 `align_down(heap_start, 128KB)` 重叠），导致同一 VA 同时被 MTLB 中的代码大页（G、只读）和堆大页（可写）覆盖；代码大页槽位 0x800 搜索优先，堆写入错误/读到旧块，破坏 malloc 元数据与用户程序。
- 修复：exec 预扫描先计算所有 LOAD 段的最大结束地址与 `dheap_est = align_down(PGROUNDUP(max_end), 128KB)`，代码大页候选窗口必须满足 `vaddr + code_size <= dheap_est`，禁止与堆窗口重叠；exec 最终计算实际 `dheap_va` 后再做一次重叠检查，若仍重叠则关闭 `code_ok`。
- 修复后已重新编译，正在用隔离 iozone 探针复测（v2315p3），待验证是否消除内存损坏与卡死。
- 另外，LA glibc context switch 验证改善显著：16/24/32 从 49.3/51.4/51.8us 降到 33.9/35.0/34.4us（64/96 也降到约 34.8/35.1us）；LA musl 尚未改善（53 至 58us），需后续确认 musl 代码/堆窗口覆盖范围。
- 待验证风险：
  - v2315p 是否出现 panic/卡死，尤其是 G 项切换、fork 堆窗口 PTE 重映射、`la_dblock_ensure` 迁移。
  - 128KB 堆块在 fork 时的复制开销是否影响 `lmbench` fork+exit/fork+execve 单元格。
  - `mprotect`/RELRO 是否会在 lmbench 启动阶段触发 `dheap_disabled`。
  - 动态链接二进制/PIE 不进入代码大页，只覆盖静态非 PIE 二进制；musl 首个 code 段若小于选中窗口需另行验证。
  - LTP 下的代码写保护、munmap/mprotect、线程 CLONE_VM 生命周期需要完整验证。
- 未晋级 main；只有 217 全量验证正向且无 panic/hang 后才考虑合并。

## 下一步

1. 读取 `v2315p` 探针串口日志，检查是否正常打印 2/4/8/16/24/32 结果以及有无 panic。
2. 与 v2309p/v2314p 对照，判断代码大页加堆窗口大页是否把 N=16/24/32 压到基线附近或以下。
3. 若探针正向且无崩溃，再同步 v2315 到 217 跑完整 23 组验证；若出现异常，先缩小到代码大页或堆窗口单线定位。
4. 保留 v2306 为 217 最佳基线，不自动更新 main。

## 2026-12-18 20:47 v2315 修正版 217 全量结果

- 修复真正根因：`csrwr $t2, TLBRELO0` 会把旧 CSR 写回 `$t2`，数据大页分支再用 `$t2 + 0x10000` 计算 ELO1，导致第二个 64KB 窗口映射到错误物理地址；已改为先算 ELO1 再执行 `csrwr`。同时保留此前的 brk 缩容块页清零修正与代码/堆窗口不重叠保护。
- 隔离探针 `v2315p7`（iozone + libc-bench）已无 `corrupted`/`invalid pointer` 报错，验证修复有效。
- 217 全量：`rc=0`，wall 4275s，无 panic/kerneltrap，LTP 27 条 `vma lazy touch failed` 与 v2306 一致。
- 总分 **2714.30**（v2306 为 2715.04，低 0.75）；io 152.01 / lm 233.50 / lc 130.83 / np 33.50 / ip 41.61 / cy 28.84，cyclictest +1.62。
- LA glibc context switch 改善确认：16/24/32 为 32.9/33.2/33.4us（v2306 49.3/51.4/51.8），64/96 约 33.9/34.4us；但 LA musl context switch 仍约 51 至 58us 未改善（musl 代码/堆窗口未覆盖热点），加上本轮其他组宿主抖动，净分未超过 v2306。
- 结论：v2315 不晋级 main；main 保持 v2306（2715.04）。后续若要继续，应优先探测 musl lmbench 热页并扩大其大页覆盖，同时减少非 LA 组噪声影响。

## 2026-12-18 22:19 v2315 多代码窗口 + brk 缩容禁用版全量

- 217 全量：rc=0，wall 3379s，无 panic/kerneltrap。
- 总分 **2713.68**（仍低于 v2306 2715.04）；io 151.60 / lm 232.97 / lc 131.44 / np 33.46 / ip 41.64 / cy 28.57（cyclictest +1.35）。
- LA glibc context switch 16/24/32 = 33.66/34.33/34.86us（v2306 49.33/51.37/51.78）；LA musl 16/24/32 = 48.23/51.99/52.01us（较 51 至 58us 改善但仍高于基线，不跨评分线）。
- 隔离探针确认 iozone、libc-bench 无内存损坏；main 保持 v2306，不晋级。

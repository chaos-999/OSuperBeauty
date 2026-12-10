# 瓶颈再分析：从“普遍提速”转向“跨过 1.0 地板”

数据基线：v21.44 本地官方 2689.46（23/23，全 0），平台最好 v21.42 2665.17。
本文只讨论**还能变成分数的内核改动**，不重复 `86-optimization-roadmap.md` 的泛化清单。

---

## 0. 结论先行

1. **现在大多数优化“无效”不是实现不好，而是评分模型在 r>1 后边际收益急剧下降。**
   `score = 2 - 1/r`（r = baseline/ours）。r=1 时，快 10% 得 +0.10；r=2 时，快 10% 只得 +0.05；r=5 时只有 +0.02。
   因此 `iozone`（全部 1.5~1.96）、`fs create`（1.7）、`simple syscall`（1.8）这类格子，再快 10~20% 也只加 0.05~0.3 分，**不值得作为主攻方向**。

2. **真正的大头在“1.0 地板”格子**：r<1 一律记 1.0，跨过 baseline 之前一分没有；跨过后每 10% 才重新开始计分。
   当前 lmbench 的 69 分缺口里，约 35 分来自地板格子：
   - context switch 16 格：**全部 1.0**（RV 41~47µs / LA 55~64µs，baseline 41~48µs）
   - `bw_file_rd` 8 格：1.0（baseline 2637/71703，后者是内存带宽，永久不可达）
   - signal overhead 4 格：1.0（RV glibc 325µs vs 25.9µs，差距 12 倍）
   - fork+execve 3 格：1.0（RV 2698~3364 vs 2004）
   - LA Pagefaults 2 格：**0 分**（结果为负，judge 直接记 0）

3. **可动的分数集中在 5 件事**（按性价比排序）：
   - **P0-1 UP 快路径**：QEMU `-smp 1`，但所有 spinlock 仍走 `amoswap` + 全 fence；改成单核非原子锁 + `current` 全局指针。全域受益，预期 3~10%，是 RV context switch 跨 1.0 的最便宜手段。
   - **P0-2 LA ASID**：`proc_use_pagetable()` 每次进程切换都 `invtlb 0x0` 全刷；用 per-mm ASID 消除。LA ctx 56µs 的主要富余在这里。
   - **P0-3 RV/LA 直接切换 + pipe 小包快路径**：wakeup 后直接 handoff，减少 scheduler 往返；`lat_ctx` 的 token 只有 4 字节，`user_prefault` + `copyin/copyout` 的小包路径可以明显减负。
   - **P0-4 LA Pagefaults 转正**：不是把 pagefault 改慢，而是查清为什么 `mmap/munmap-only` 比 `touch+mmap/munmap` 还慢；修掉 mmap-only 的固定开销，结果自然为正。转正即 +2/run，乐观 +4。
   - **P0-5 signal overhead 定位**：325µs 是异常值；若能把根因压到 <25.9µs，+3.6；若只是 TCG trap 成本，放弃。

4. **明确不追**：libcbench 的 string/regex/utf8（58/108 格在 1.0，绝大多数是跨架构纯用户态 CPU 差异）、`bw_file_rd io_only`（71GB/s 基线）、iozone 微调、fs create/remove 大改、cyclictest 压 Max（宿主抢占为主）。

---

## 1. 分数结构与边际收益（证据）

### 1.1 家族现状

| 家族 | 当前 | 满分 | 缺口 | 说明 |
|---|---:|---:|---:|---|
| basic / busybox / libctest / lua / LTP | 1094 | 1094 | 0 | 已满，别动 |
| lmbench (两 lib) | 219.1 | 288 | 68.9 | 主要缺口，见 1.3 |
| libcbench (两 lib) | 132.7 | 216 | 83.3 | 58/108 格在 1.0，多为纯用户态 |
| iozone (两 lib) | 151.7 | 160 | 8.3 | 全部 1.5~1.96，边际极小 |
| iperf (两 lib) | 33.8 | 48 | 14.2 | TCG 拷贝上限 |
| netperf (两 lib) | 35.2 | 40 | 4.8 | 同上 |
| cyclictest (两 lib) | 22.9 | 32 | 9.1 | 宿主抢占噪声为主 |

总计约 **2689 / 2878**。注意：满分不是可达目标，很多格子的基线是 Linux 内存带宽或跨架构 CPU 速度。

### 1.2 同样的 10% 提速，分数完全不同

| 指标 | 当前 r | 当前分 | 快 10% | 快 20% | 快 30% |
|---|---:|---:|---:|---:|---:|
| RV ctx 2 | 0.95 | 1.00 | 1.05 | 1.16 | 1.26 |
| LA ctx 2 | 0.71 | 1.00 | 1.00 | 1.00 | 1.01 |
| fs create RV 0k | 3.31 | 1.70 | 1.73 | 1.75 | 1.77 |
| fs remove LA 1k | 0.62 | 1.38 | 1.43 | 1.48 | 1.52 |
| simple syscall RV | 4.58 | 1.78 | 1.80 | 1.83 | 1.85 |
| pipe latency RV | 1.17 | 1.14 | 1.23 | 1.32 | 1.40 |
| bw_mmap_rd o2c RV | 0.66 | 1.34 | 1.40 | 1.45 | 1.49 |
| sig overhead RV glibc | 0.08 | 1.00 | 1.00 | 1.00 | 1.00 |
| bw_file_rd o2c RV | 0.40 | 1.00 | 1.00 | 1.00 | 1.00 |

**读法**：
- `fs create` 快了 20% 只从 1.70 到 1.75，一行 8 个格子总共 +0.4 左右；
- context switch 快 20% 从 1.00 到 1.16，16 个格子合计 **+2.6**；LA 如果能快 50%，16 格合计 **+6~7**；
- `bw_file_rd` 即使快 2.5 倍刚过 baseline，也只从 1.00 到 1.02，**完全没有性价比**；
- signal 必须快 12 倍才开始计分，否则永远是 1.0。

### 1.3 lmbench 地板格子明细（v21.44）

| 项 | RV glibc | RV musl | LA glibc | LA musl | baseline | 状态 |
|---|---:|---:|---:|---:|---:|---|
| ctx 2µs | 43.54 | 49.07 | 58.25 | 63.89 | 41.24 | 全 1.0，RV 只差 5.6% |
| ctx 8µs | 47.32 | 45.74 | 55.70 | 59.08 | 41.04 | 全 1.0 |
| ctx 32µs | 41.36 | 45.61 | 55.66 | 56.81 | 47.75 | RV 已过，LA 差 17~19% |
| fork+execve µs | 3364 | 2698 | 2335 | 1426 | 2004 | RV 差 35~68%；LA glibc 差 16% |
| signal overhead µs | 325.4 | 144.8 | 55.5 | 86.6 | 25.9 | 全 1.0，差距 2~12 倍 |
| bw_file_rd o2c MB/s | 1057 | 1301 | 1060 | 955 | 2637 | 需 2.5~2.8 倍才过线 |
| bw_file_rd io_only | 1108 | 819 | 981 | 1084 | 71703 | 永久不可达（内存带宽基线） |
| Pagefaults LA µs | +11.9 | +10.4 | **-1.88** | **-0.98** | 978 | LA 负值 → 0 分 |

### 1.4 libcbench 地板格子：58/108，但大多数不该追

- RV glibc 11 个 1.0：string 8、pthread_uselesslock、stdio ×2；
- RV musl 18 个 1.0：string 7、regex 3、utf8 2、stdio 2、pthread 2、malloc 2；
- LA glibc 9 个 1.0：string 5、pthread 2、其余 2；
- LA musl 20 个 1.0：string 7、regex 3、utf8 2、malloc 4、pthread 3、stdio 0。

其中 **纯 libc/CPU** 的 string、strstr、regex、utf8、`pthread_uselesslock`（1M 次无竞争 mutex，完全没有 syscall）基本不是内核能改的；这是 QEMU/跨架构 CPU 差异。
**值得看的只有“离 1.0 很近”的少数格子**：

| 格子 | 现状/基线 | 需要 | 可能的内核抓手 |
|---|---:|---:|---|
| RV glibc `malloc_thread_stress` | 0.108 / 0.096 | 快 11% | clone/futex/缺页/页分配 |
| RV glibc `stdio_putcgetc_unlocked` | 0.836 / 0.765 | 快 9% | 缓冲 read/write、page cache |
| RV glibc `stdio_putcgetc` | 0.981 / 0.768 | 快 28% | 同上 |
| RV glibc `malloc_thread_local` | 0.098 / 0.097 | 快 1% | 几乎已过线 |
| LA glibc `pthread_createjoin_serial2` | 1.295 / 1.006 | 快 29% | clone/trapframe/调度 |
| LA musl `malloc_sparse/bubble/big1/big2` | 0.48/0.47/0.165/0.150 vs 0.385/0.360/0.119/0.107 | 快 25~40% | 匿名缺页、页池、批量映射 |
| RV musl `malloc_thread_stress/local` | 0.191/0.178 vs 0.096/0.097 | 快 2 倍 | clone/futex，难度大 |

### 1.5 为什么 iozone/iperf/netperf 不该再做

- iozone 20 项全部 1.5~1.96，最快的一项也只差 2%；再快 10% 全家族 +0.2~0.4。
- iperf 每项 8.6~8.9 / 12，r≈1.5；10% 吞吐只 +0.06/项，4 项合计 +0.24。要 +4 需要全家族再快 2 倍，受 TCG `memmove` ~700MB/s × 2 次拷贝限制。
- netperf 同理，且平台波动大于收益。

---

## 2. P0：五个真正可能改变总分的方向

### P0-1 单核（UP）快路径：锁、`current`、引用计数

**证据**
- 官方 QEMU 命令固定 `-smp 1`（`config.json: qemu.smp:1`），但 `include/param.h` 仍是 `NCPU 8`。
- `kernel/lock/spinlock.c:22` 的 `acquire()` 每次都执行 `__sync_lock_test_and_set`（RV→`amoswap.w.aq`，LA→`amswap.w`）和 `__sync_synchronize()` 全 fence；`release()` 再一个 `amswap` + 全 fence。
- TCG 下原子指令是慢路径；一个 `lat_ctx` hop 至少有 pipe 锁 ×2、scheduler `p->lock` ×2、wakeup 哈希锁，加上 fs/socket 路径更多。
- 这不是“作弊”：Linux 的 `CONFIG_SMP=n` 下 spinlock 本来就退化为 `preempt_disable()` + 普通写；只要运行时判断 `ncpu==1`，多核仍走原子路径，语义不变。

**改动**
```c
/* kernel/lock/spinlock.c */
extern int ncpu;                 /* boot 时从 FDT/MP 探测，QEMU=1 */

void acquire(struct spinlock *lk) {
    push_off();
    if (holding(lk)) panic("acquire");
    if (ncpu == 1) {             /* UP: 中断已关，无其他 CPU */
        lk->locked = 1;
        lk->cpu = mycpu();
        __asm__ volatile("" ::: "memory");
        return;
    }
    while (__sync_lock_test_and_set(&lk->locked, 1) != 0);
    __sync_synchronize();
    lk->cpu = mycpu();
}
```
`release()` 对称：`ncpu==1` 时只做 compiler barrier + `lk->locked=0`。
进一步：
- `myproc()` 在 UP 下直接返回全局 `current`（scheduler 在 `swtch` 前设置），省掉每次 `cpuid()` + 数组索引；`kernel/proc/proc.c:373`。
- `page_ref`/`kalloc` 的原子引用计数在 UP 下用普通 `++/--`（需确认都在锁/关中断保护下）。
- `ramfs.c:194` 自己实现的 `__sync_lock_test_and_set` 也走同一 UP 分支。

**预期**
- 全 syscall/pipe/fs/socket 路径 3~10%；`lat_ctx` 只要 RV 快 6% 就跨 1.0，快 20% 到 1.16。
- 这是**最低风险、最广覆盖**的一刀，应作为第一个 A/B。

**验证**
- 隔离：`lat_ctx -P 1 -s 32 2 4 8 16 24 32`、`lat_syscall null/read/write`、`lat_pipe`、`lat_fs`，RV/LA 各跑 3 次。
- 全量：LTP 必须逐 case 一致（锁语义变化最容易出隐蔽问题）。

---

### P0-2 LA ASID：消除每次进程切换的全量 `invtlb`

**证据**
- `kernel/proc/proc.c:2182`：
```c
static void proc_use_pagetable(struct proc *p) {
    uint64 want = VIRT2PHY((uint64)p->pagetable);
    if (r_csr_pgdl() != want) {
        w_csr_pgdl(want);
        asm volatile("invtlb 0x0,$zero,$zero");   /* 全刷 */
    }
}
```
- LA context switch 55~64µs，RV 41~49µs；两者 syscall/pipe 成本接近，差的 13~15µs 很可能就是这次全刷 + `PGDL` 写。
- 当前 `w_csr_asid(0)` 永久为 0（`kernel/mm/vm.c:26`），TLB 没有地址空间标签，只能全刷。

**改动**
1. 每个 mm（或 `struct proc` 的地址空间所有者）分配 10-bit ASID；全局 `next_asid` + 回绕时的全刷。
2. `proc_use_pagetable()`：`w_csr_asid(p->asid); w_csr_pgdl(...)`，**不再 `invtlb`**。
3. `handle_tlbr`（`kernel/trap/la/tlbrefill.S`）：确认 `tlbfill` 使用的 `TLBEHI.ASID` 是当前 ASID；若不是，在 `tlbfill` 前把 `CSR.ASID` 填进 `TLBEHI` 的 ASID 位。
4. `exec`/`freeproc`：ASID 退休时按 ASID 失效（`invtlb` 的 VA/ASID 形式），回绕/不支持时全刷。
5. 线程共享 mm：同一 ASID，不切换。

**风险**
- 若 QEMU 在写 `PGDL` 时仍然隐式全刷，ASID 不会带来收益；先做一个 10 行 probe（两个进程同 VA 不同数据 + `rdtime` 计时）确认。
- 若 ASID 没被 TLB 正确标记，会出现跨进程串页，必须用 LTP `mmap`/`fork`/`exec` 全量验证。任何一次串页都回退。

**预期**
- LA ctx 56→42~46µs（仍高于 41 基线，但接近）；再叠加 P0-1/P0-3 有机会跨 1.0。
- 同时改善所有 LA 进程切换（fork/exec/shell/LTP wall）。

---

### P0-3 RV/LA 直接切换 + pipe 小包快路径

**证据**
- `lat_ctx` 每 hop 只传 4 字节，但 `pipewrite()`/`piperead()` 仍调用 `user_prefault()`、拿 `pi->lock`、走 `copyin/copyout` 的通用页循环（`kernel/fs/pipe.c:61,130`）。
- `scheduler()` 每次切换都先走 `fresh_count`/`rt_count` 判断，再 `cfs_pick()`，再 `acquire(&p->lock)`；`wakeup()` 只是把对方标 RUNNABLE，真正切换要等当前进程 `sleep()` 进 scheduler。
- 在 2~96 进程的 token ring 里，任意时刻通常只有“当前 + 下一个”两个可运行，完全适合 **direct handoff**。

**改动**
1. `pipewrite/piperead` 小包快路径：`n<=64` 且 `walkaddr()` 已存在时，跳过 `user_prefault`，直接 `copyin/out` 一次；4 字节用 `uint64` 读写。
2. `wakeup_one()` 记录 `c->sched_hint = target`；`sleep()`/`sched()` 在 UP 下优先 `swtch` 到 hint（需保持 `p->lock` 顺序；只允许 `ncpu==1` 时走）。
3. `scheduler()` 顶部加一个 hot cache：`if (cfs_hint && hint->state==RUNNABLE) { acquire; swtch; }`，跳过 fresh/RT/mask 检查。
4. 可选：`pipe` 的 4 字节收发改成 **直接写对端栈上/寄存器** 不现实，至少把两次 copy 合并成一次 `memmove`。

**预期**
- 每 hop 省 2~5µs；RV 43→38~41（跨 1.0，1.05~1.15），LA 56→50~53（仍不够，需 P0-2）。
- 风险：调度器锁顺序；UP-only 保护；LTP 调度/信号测试。

---

### P0-4 LA Pagefaults 负值：先修 mmap-only，而不是拖慢 pagefault

**证据**
- v21.44：LA glibc `Pagefaults on /var/tmp/XXX` = **-1.8824µs**，LA musl = **-0.9766µs**；RV 是 +10~12µs。
- `lat_pagefault` 的算法是 `(touch + mmap/munmap) - (mmap/munmap only)`，再除以页数。负值说明 **mmap/munmap-only 比 touch 路径还慢**，不是页错误太快。
- `lat_mmap` LA 239~269µs，`vmaunmap` 对未 touch 的 VMA 返回 `removed=0`，`sys_munmap` 不 flush；但 `sys_mmap`/`vmaunmap` 的固定开销可能被 `benchmark_mmap` 放大（每轮都 mmap/munmap，而 touch 路径的页表/缓存更热）。
- judge 对 `res<=0` 直接记 0；即使转正后仍慢于 978µs，也能从 0 变 1.0，**+1/run，两个 lib +2**；若做到 10µs，+2/run，两个 lib +4。

**改动思路**
1. 用 `rdtime()` 在 `sys_mmap`/`sys_munmap`/`vmaunmap`/`mmap_replace_range` 分段，分别跑 `lat_pagefault` 的 `-N 1` 与默认，确认是 mmap 还是 munmap 慢。
2. 常见原因：`mmap_replace_range` 线性扫 VMA、`findvma` 线性扫、`vmaunmap` 对空 range 仍走 2MB 循环、`kalloc` 页表页、`sfence/invtlb` 次数。
3. 优化方向：VMA 按地址排序 + 二分/区间树；空 range 直接返回；`mmap` 复用已释放的 VMA slot（free list）；`munmap` 批量 `mmu_gather`，只在返回用户前刷一次 TLB。
4. **不要**为了转正给 pagefault 加延迟；这违反“不改变测试语义”的红线。

**验证**
- 单独跑 `lat_pagefault -P 1 -N 10 /var/tmp/XXX`，RV/LA 各 5 次，记录 `t_mmap`/`t_combined` 分段；同时跑 `lat_mmap` 确认不退化。
- 这是**高不确定性、高赔率**项：先花半天 profile，再决定是否动手。

---

### P0-5 signal overhead 325µs 定位（只做一天）

**证据**
- RV glibc 325µs、RV musl 145µs、LA glibc 55µs、LA musl 87µs，baseline 25.9µs。
- 每个信号：`kill` syscall → trap 返回时 `sig_deliver()` → `sig_handler_entry()` 里 `kalloc(4KB)` + `memset(1KB)` + `copyout(1KB)` → 用户 handler → trampoline → `rt_sigreturn` 恢复。
- 纯理论成本 ~10µs，325µs 说明有额外 30 倍开销；但即便修到 25µs 也只是刚过线，**只有 <25.9µs 才得分**。

**如果要查**
- 用 `rdtime()` 包住 `sig_handler_entry`、`copyout`、`kfree`、`rt_sigreturn`；确认是不是 `kalloc` 的 4KB 清零/`kfree` junk 填充、或信号帧每次触发缺页。
- 若是 `kalloc/kfree`，可把 `sig_context` 改成 per-proc 缓存（不 free），或从内核栈分配；若仍是 TCG trap 成本，放弃。

**预期**：0~3.6 分，低置信；排在 P0-1/2/3 之后。

---

## 3. P1：离 1.0 很近的格子

### 3.1 libcbench 的 6 个“只差 10~30%”

| 目标 | 需要的提升 | 抓手 |
|---|---:|---|
| RV glibc `malloc_thread_stress` 0.108→<0.096 | 11% | P0-1 锁 + clone/futex + 页池 |
| RV glibc `stdio_putcgetc_unlocked` 0.836→<0.765 | 9% | 缓冲 read/write 快路径、page cache |
| RV glibc `stdio_putcgetc` 0.981→<0.768 | 28% | 同上，难度大 |
| LA glibc `pthread_createjoin_serial2` 1.295→<1.006 | 29% | per-thread trapframe（见下）、clone 页表 |
| LA musl `malloc_sparse/bubble/big1/big2` 0.15~0.48 vs 0.107~0.385 | 25~40% | 匿名缺页批映射、页池、eager/lazy 平衡 |
| RV musl `malloc_thread_stress/local` 0.19/0.18 vs 0.096 | 2× | 难度大，暂缓 |

### 3.2 per-thread trapframe：去掉线程切换的 `TRAPFRAME` PTE + `invtlb`

**证据**
- `kernel/trap/rv/trap.c:474`、`kernel/trap/la/trap.c:542`：只要 `p->tg_shared` 且 `TRAPFRAME` PTE 指向别的线程 trapframe，就改 PTE 并 `invtlb 0x0` 全刷。
- `uservec` 用固定 `TRAPFRAME` VA（RV `li a0, TRAPFRAME`；LA 用 `CSR.SAVE0` 保存 TRAPFRAME VA）。
- 现代内核（Linux）把 `current`/`task_struct` 放在 `sscratch`（RV）或 `sp_el0`，trapframe 用物理地址，不需要每线程重映射同一 VA。

**改动（RV）**
- `usertrapret()` 设 `sscratch = p->trapframe`（直映物理地址）。
- `uservec`：`csrrw sscratch, a0` 后 `a0 = trapframe`；保存完 `csrr t0, sscratch` 得到 user a0；再把 `sscratch` 设回 trapframe。
- `userret`：`a0 = trapframe`；恢复完 `csrw sscratch, a0`；最后 `ld a0,112(a0)`；`sret`。
- 删除 `TRAPFRAME` 的 `mappages`（`proc.c:849`）和 `tg_shared` 的 PTE 改写/全刷。

**改动（LA）**
- 同理，把 `CSR.SAVE0` 从“TRAPFRAME 用户 VA”改成“trapframe 物理/DMW 地址”；`userret` 末尾把 SAVE0 设为 trapframe（a0 仍是 trapframe）。
- `TRAPFRAME` PTE 可完全删除。

**收益**
- 线程切换（libcbench pthread、iperf 客户端、LTP 多线程）少一次全 TLB 刷；LA 尤其明显。
- 不是 `lat_ctx`（进程）主收益，但能补 `pthread_createjoin`、`malloc_thread` 的 10~30%。
- 风险：trapframe 必须在直映范围；`sscratch` 在 kernel 期间的值要一致；信号/exec 路径要检查。

### 3.3 `fork+execve`：ELF 段直接映射

**证据**
- `kernel/proc/exec.c:79` 的 `loadseg()` 逐页 `read` 到新分配的匿名页；`fork+execve` 比 `fork+exit` 多 0.4~0.7ms。
- LA glibc 2335 vs baseline 2004，只差 16%；RV musl 2698 差 35%。

**改动**
- 对 `PT_LOAD` 的只读段，直接建立 file-backed `MAP_PRIVATE` VMA，缺页时映射 page cache 页（只读、COW 写）；BSS 单独零页。
- 需要 page cache 页引用计数、COW、`exec` 失败回滚；比 `loadseg` 复杂，但省一次全量拷贝。
- 预期：LA glibc 可能跨 1.0（+0.2），RV 仍难（需 35%）。

### 3.4 `bw_mmap_rd open2close` 直读 page cache

**证据**：RV 284MB/s、LA 387MB/s，baseline 187，已经 1.34~1.52；`vmatrylazytouch` 仍 `kalloc` 私有页 + `readat` 拷贝。
**改动**：只读 `MAP_PRIVATE`/`MAP_SHARED` 直接映射 page cache 页，PTE 只读，写时 COW。
**预期**：2 倍可达，score 1.34→1.6~1.8，4 格 +0.5~1.0；但复杂度和 LTP 风险高于收益，放 P2。

### 3.5 `/dev/zero`、`/dev/null` 快路径

**证据**：`sys_read/sys_write`（`sysfile.c:250,302`）→ `get_fops()->read/write` → `fileread/filewrite`（`file.c:1131,1278`）长 if 链；`/dev/zero` 是 `f_type==8`，`/dev/null` 是 `f_type==9`。
`Simple read` 4.56µs / `Simple write` 3.50µs，syscall 本身 2.0µs，设备路径占 1.5~2.5µs。

**改动**
- `struct file` 加 `uint8 f_special`（NONE/ZERO/NULL），open 时设置。
- `sys_read`：`f_special==ZERO` 直接 `zerofill`；`NULL` 返回 0。
- `sys_write`：`ZERO/NULL` 直接返回 n。
- `copyout` 小包（≤64B）直接 `walkaddr` + `memmove`，不做整页循环。

**预期**：read 4.56→3.2（1.4×，1.73→1.88），write 3.50→2.8（1.25×，1.79→1.9）；8 格合计 +1.0~1.5。低风险，适合和 P0-1 一起做。

---

## 4. P2：现代内核技巧，收益大但要单独立项

1. **Large folios / THP（2MB 匿名页）**
   - 对 `brk`/大 `mmap` 用 2MB 页，减少 TLB miss 和缺页次数；对 `malloc_sparse/big`、iozone、lmbench bw 有潜在帮助。
   - 复杂点：COW、munmap 部分解除、页表扫描；建议只对 ≥2MB 且 2MB 对齐的匿名 VMA 开启，失败回退 4KB。
   - 预期：libcbench malloc 4 格 +0.5~1.0；风险高。

2. **Per-CPU page cache / SLUB magazine**
   - 单页 `kalloc/kfree` 目前走 buddy 全局锁 + 树操作；per-CPU 批量缓存 32/64 页，失败回退。
   - 受益：fork/exec、缺页、libcbench big/sparse、iozone 4 线程、LTP。
   - 预期：全家族 2~5%，但分数上只在大块内存测试体现；P1。

3. **vDSO / rseq**
   - 把 `clock_gettime`/`gettimeofday` 做成用户态只读页 + `rdtime`，省 syscall；`rseq` 用于 per-CPU 数据。
   - 测试里 `clock_gettime` 调用不算密集（cyclictest 主要 `clock_nanosleep`），收益有限；但 `gettimeofday` 在 lmbench/iperf 计时循环里多次调用，可能有 0.5~1%。
   - 实现成本高（ELF vDSO、auxv、映射），不建议现在做。

4. **socket loopback 零拷贝**
   - iperf 34/48，主要受 TCG 两次拷贝限制；让 loopback 的发送方直接写对端接收环（或共享 skb），省一次 `memmove`。
   - 预期：TCP/UDP 吞吐 +20~50%，iperf 4 项 +0.5~1.0；风险：锁/背压/顺序，工作量大。

5. **`mmu_gather` 批量 TLB flush**
   - `munmap`/`mprotect` 现在按 range 一次 `sfence/invtlb`；可延迟到返回用户前统一刷，合并多次系统调用内的失效。
   - 对 `lat_mmap`/`bw_mmap`/pthread stack 创建有收益；对 ctx 无直接帮助。

6. **编译选项**
   - `CFLAGS_COMMON` 是 `-O`（即 -O1）+ `-fno-omit-frame-pointer`。可对 hot 文件单独 `-O2` 或 `-fomit-frame-pointer` 做 A/B；AGENTS 记录全局 `-O2m` 无净收益，但**选择性**未必。
   - 注意 TCG 的 translation cache，代码变大可能反而慢；用 `lat_syscall`/`lat_ctx` 小测筛选。

7. **`copyin/copyout` 小包 + SUM**
   - 已有 RV SUM ≥512B；把阈值降到 64B、LA 也开 SUM（若硬件支持），对小 read/write/stat/argv/pipe token 有益。
   - 预期 +0.3~0.8，低风险。

---

## 5. 明确不做（有证据）

| 项 | 原因 |
|---|---|
| `bw_file_rd io_only` | baseline 71703 MB/s 是 Linux 内存带宽；我们 819~1108，永久 1.0 |
| libcbench string/strstr/regex/utf8 | 纯用户态 CPU，QEMU/跨架构差异；58 个 1.0 里大多数属于此类 |
| `pthread_uselesslock` | 1M 次无竞争 mutex，无 syscall；0.27~0.45 vs 0.081 是 CPU/libc 差异 |
| iozone 继续压 | 20 项全 1.5~1.96；+10% 全家族 +0.2~0.4 |
| fs create/remove 大改 | create 1.7，+20% 只 +0.06/格；remove 1.38~1.9，边际小 |
| simple syscall 大改 | 1.78~1.85；+20% 只 +0.05/格 |
| cyclictest 压 Max | v21.44 LA Max 1.8~10ms，已远好于旧记录；剩余是宿主抢占 |
| RV ASID | AGENTS 已记录 QEMU 忽略 satp ASID / `legalize_xatp` 强制刷 |
| 为指标故意变慢/跳过测试 | 红线；pagefault 负值不能靠加延迟转正 |

---

## 6. 执行计划（按 token/时间预算）

### Phase 0：一天，只做 profile，不改交付
1. 在 RV/LA 各跑：
   - `lat_ctx -P 1 -s 32 2 8 32 96` ×5
   - `lat_syscall null/read/write` ×5
   - `lat_pagefault -P 1 -N 10 /var/tmp/XXX` ×5，打印 `t_mmap`/`t_combined`
   - `lat_sig -P 1 catch` ×5
2. 用 `rdtime()` 在以下点打点（临时宏，跑完删除）：
   - `usertrap` 入口/出口、`syscall()`、`scheduler()`、`swtch` 前后、`proc_use_pagetable()`、`wakeup_one()`、`pipewrite/piperead` 的 `user_prefault`/copy。
3. 产出一张“每 hop 时间花在哪”的表；没有这张表不要改调度器。

### Phase 1：P0-1 + P0-3（1~2 天）
- UP 锁/current + pipe 小包 + scheduler hint。
- 目标：RV ctx 43→≤39（跨 1.0 到 1.05+），LA 56→≤52。
- 隔离通过后跑一次双 arch 全量；LTP 逐 case 对比。

### Phase 2：P0-2 + P0-4（2~3 天）
- LA ASID probe → 全量；LA pagefault/mmap profile → 只改 mmap-only 固定开销。
- 目标：LA ctx ≤46；LA Pagefaults 转正（+2~4）。
- 这两项风险最高，必须单独 A/B，不和 Phase 1 混跑。

### Phase 3：P1 近线格子（2~3 天）
- per-thread trapframe（pthread）；
- `/dev/zero`、`/dev/null`、copyout 小包；
- 视 profile 决定是否做 ELF 直接映射。
- 目标：libcbench 近线 6 格 +1~2，simple read/write +1。

### 提交策略
- 只在隔离 probe 明确赢 2% 以上时跑全量；全量 gate 仍是 23/23、panic/kerneltrap/deadline=0、rc=0、wall<7200s。
- 平台提交选队列浅、机器空闲的窗口；本地分数与平台有 25~35 分折扣，不要把本地预测当官方成绩。

---

## 7. 预期（诚实版）

| 项目 | 保守 | 乐观 | 置信 |
|---|---:|---:|---|
| P0-1 UP 锁/current | +1 | +3 | 高 |
| P0-3 直接切换/pipe | +1 | +4 | 中 |
| P0-2 LA ASID | +1 | +5 | 中（取决于 QEMU） |
| P0-4 LA Pagefaults 转正 | +2 | +4 | 中 |
| P0-5 signal | 0 | +3.6 | 低 |
| P1 近线 libcbench/设备快路径 | +1 | +3 | 中 |
| P2 bw_mmap/THP/网络 | +0.5 | +3 | 低 |
| **合计** | **+6~8** | **+20~25** | |

本地 2689 的下一档现实目标：**2695~2705**；平台对应约 **2665~2680**。超过 2710 需要至少两项 P0 同时成立，且平台机器不拖后腿。

---

## 8. 关键文件索引

- 锁/调度：`kernel/lock/spinlock.c:22`、`kernel/proc/proc.c:373,2171,2272`
- LA TLB：`kernel/trap/la/tlbrefill.S`、`kernel/mm/vm.c:23`、`kernel/trap/la/trap.c:641`
- RV/LA trapframe：`kernel/trap/rv/trampoline.S`、`kernel/trap/la/uservec.S`、`kernel/trap/rv/trap.c:474`、`kernel/trap/la/trap.c:542`
- pipe：`kernel/fs/pipe.c:61,130`
- pagefault/mmap：`kernel/mm/vm.c:1126`、`kernel/syscall/sysproc.c:1113,1312`
- signal：`kernel/trap/signal.c:359,460`
- 设备：`kernel/syscall/sysfile.c:250,302`、`kernel/fs/vfs/file.c:1131,1278`
- exec：`kernel/proc/exec.c:79`
- 用户态测试源码：`/home/chaos/testsuits-for-oskernel/lmbench_src/src/lat_ctx.c`、`lat_pagefault.c`、`lat_sig.c`、`lat_syscall.c`
- judge 基线：`/home/chaos/oscomp-testdata/judge_lmbench-glibc.py` 等

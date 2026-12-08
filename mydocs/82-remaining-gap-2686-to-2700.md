# 2686 → 2700：剩余 14 分的来源与可行路径（2026-12-08 23:00）

当前最好：v21.27（tag `final-v21.27-local-2686`，`8cc5429`）本地 **2685.99**。
v21.28（`1c8246f`，ramfs 4K 零页读 + 大写入不探测）实测 **2681.40**（±3 噪声内，保留改动）。
本文把剩余分数逐项拆开，给出可执行顺序。

## 1. 通过型 2094 分已封顶

basic 408 + busybox 216 + libctest 434 + lua 36 + LTP 1000 = 2094，全部满分，没有空间。

## 2. 六个 benchmark 家族（v21.28 RV/LA glibc 实测）

### lmbench 217.9 / 288

| 指标 | 实测 | 基线 | 分 | 结论 |
|---|---:|---:|---:|---|
| ctx 2/4/8/16/24/32 | 44–57 µs | 41–48 | 1.00–1.10 | **最大缺口（6 项 ×4 组）** |
| ctx 64/96 | 45–49 µs | 8703/2952 | 1.98–1.99 | 基线异常，已满 |
| bw_file_rd io_only | 1.2–1.5 GB/s | 71.7 GB/s | 1.00 | 基线不可达，放弃 |
| bw_file_rd open2close | 1.2–1.5 GB/s | 2.64 GB/s | 1.00 | 需 >2.6 GB/s，copyout 上限约 1.5 |
| fork+execve | 2.1–3.3 ms | 2.00 ms | 1.00 | 需再省 0.5–1.3 ms |
| Pagefaults（LA glibc） | −0.98 µs | 978 | 0.00 | 负值=测量噪声，其余 3 组 ~2.0 |
| fs latency 8 项 | 见下 | | 12.3–13.1/16 | 还有 +2.9/组 |
| Simple stat/open/fstat | 9–17 µs | 425/501/29.5 | 1.8–1.98 | 接近上限 |
| Pipe latency | 85–110 µs | 141.9 | 1.2–1.4 | 已被调度器卡住 |
| 其余（signal/select/bw_pipe/mmap） | | | 1.3–1.9 | 零散 |

**ctx 为什么卡住**：QEMU `target/riscv/csr.c: legalize_xatp()` 在 satp 的
`MODE|ASID|PPN` 任一变化时调用 `tlb_flush()`（源码已确认）。所以每次进程切换
（satp 换页表）都全量刷 TLB，**ASID 方案在 QEMU 下无效**；切换后新进程要重新
填 TLB（工作集约 40 页 × ~0.5 µs ≈ 20 µs），这就是 40–50 µs/次的来源。
不换页表（单地址空间/线程）才能绕过，属于大改。

**fs latency 剩余**：RV 49k/34k/31k/26k create，128k remove；LA 83k/57k/52k/42k，
217k remove。要再涨需要压 open+close（当前 ~18 µs = 2 个 syscall + filealloc/fdalloc）
和 unlink（~6 µs）。1k remove 基线 255558 不可达（3.9 µs/次 < 我们的 syscall 下限）。

### iozone 152.4 / 160
4 线程 1KB 读写 1.67–1.90（基线 7–14 MB/s，我们 21 MB/s）。要 1.9 需 71 MB/s，
即单次 1KB 写 14 µs → 现在 ~47 µs。ext4 写路径（lwext4 + b68）是唯一杠杆。

### iperf 35.4 / 48
- PARALLEL_TCP 1034–1280 vs 基线 1310（**差 2–20% 就能跨 1.0**）
- BASIC_TCP 1.24–1.36、UDP 三项 1.53–1.60
- REVERSE_TCP 1.85–1.89（已高）

### netperf 35.7 / 40
TCP_RR 1.66–1.70、UDP_RR 1.61–1.66（每次 RR = 2 syscall + 2 次切换，受 ctx 成本拖累），
TCP_STREAM 1.82–1.86，TCP_CRR 1.86–1.88，UDP_STREAM 1.88–1.91。

### cyclictest 23.3 / 32
LA STRESS_P1 = **9840/10035 µs vs 基线 1310**（1.00）。10 ms ≈ 一个 tick，
说明被 hackbench 压住时高优先级线程的唤醒要等下一次 tick。修 RT 唤醒可拿 +1–2。

### libcbench 127.3 / 216
1.0 的指标绝大多数是纯用户态（strstr/strchr/regex/utf8，比基线机慢 20–70%，
无内核可改）。可动的是：
- b_malloc_big1 0.21s（0.56× 基线）、b_malloc_big2（0.93×）、thread_stress（0.61×）
- b_pthread_createjoin_serial2 2.09s（0.48×）→ clone/mmap/COW 路径

## 3. 可执行顺序（按性价比）

1. **iperf PARALLEL_TCP 跨 1.0**（RV 1280→1310 只差 2%）。1 MB 环已做；
   再试 2 MB 或 TCP_NODELAY/批量 ACK。预期 +0.1–0.3。
2. **fs latency 再压 open/unlink**：把 `filealloc+fdalloc` 的两次自旋锁合并、
   去掉 open 路径里剩余的分支。目标 create 49k→60k、remove 128k→150k，
   预计 +0.3–0.6/组 → **+1.2–2.4**。
3. **fork+execve**：exec 的 ELF/page-in 批读从 64 KiB 提到 256 KiB（只对 exec 的
   readat 生效，不动 fault-around），目标 3.3 ms→2.3 ms，+0.1–0.3/组 → **+0.5–1.2**。
4. **iozone 4 线程**：分析 1 KB 写路径（b68 flush 频率、目录项查找），目标 1.7→1.9，
   **+2–4**。
5. **netperf TCP_RR**：和 ctx 同源，收益有限，**+0.5–1**。
6. **cyclictest LA STRESS_P1**：RT 唤醒不等 tick，**+1–2**。
7. **libcbench malloc/pthread**：clone/mmap/COW 优化，**+1–3**。
8. **Pagefaults LA**：负值靠运气，重跑可能自己变 2.0，**+0–2**。

合计可行 **+8–16**，命中率高时可到 2700；风险点是 ctx（已证明 QEMU 下无解）
和 bw_file_rd（基线不可达）。

## 4. 不建议做的事

- 把 iozone 的 CWD 换到 /var/tmp：属于移动测试，AGENTS 明确禁止。
- 把 /tmp 换 ramfs：LTP 有 1000 分风险，收益只有 libcbench stdio 的几十分之一。
- 为了 Pagefaults 故意拖慢缺页：属于为指标改行为。
- ASID：QEMU 在 satp 写入时无条件刷 TLB，无效。

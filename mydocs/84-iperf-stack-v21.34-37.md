# iperf 网络栈专项：v21.34 ~ v21.37

日期：2026-12-09
分支：main（GitLab `T2026900029912667/OSuperBeauty`）
范围：只动网络栈与进程回收路径，未改任何测试脚本/参数/校准。

## 1. 结论摘要

| 版本 | 改动 | 本地官方总分 | iperf-glibc | iperf-musl |
|---|---|---|---|---|
| v21.33 | 基线（flock/ramfs 微调） | 2684.57 | 17.41 | 15.12（LA 并行 TCP 被 busy 打 0） |
| v21.34 | RV `copyin/copyout` SUM 快路径 | 2683.24 | 17.48 | 16.58 |
| v21.36 | pselect6 字扫描 + UDP 队列加深 | **2685.53** | **17.60** | 16.00（LA 反向 UDP 被 busy 打 0） |
| v21.37 | 进程回收不再关中断 18 ms | **2684.22** | 17.55 | **17.67** |

v21.37 官方全量：12:13:25–12:50:21，wall 2216s，rc=0，23/23 组，
panic/kerneltrap/deadline/KALLOC/127 全 0，LTP 两组 500/500
（raw TPASS 10203 / 10098），两路串口 `All tests completed`，
**`server is busy` 出现 0 次**。iperf 家族 24 格全部有值、无 0：
35.22/48（v21.33 32.53、v21.34 34.06、v21.36 33.60）。

真正改变分数结构的不是网络栈微优化，而是 **iperf3 server 的
“the server is busy running a test”**：它每隔一轮就随机打掉一个
receiver 指标（0 分），单次 −1.0 ~ −1.5。v21.37 把它连根拔掉。

## 2. 先算清楚 iperf 的分是怎么来的

judge（`/tmp/opencode/judge-kernel/judge/judge_iperf-glibc.py`）：

- 正则 `^\[\s*[56SUM]*].+[\d.]+ [MG]bits/sec.+receiver$` —— **只取 receiver 行**；
  UDP 丢包只体现在 receiver 的 Bitrate 上（sender 行不算）。
- 每个指标 `score = 2 - 1/ratio`（ratio ≥ 1 时），ratio < 1 记 1.0 地板；
  ratio = res/baseline。所以分数**渐近 2.0**，永远拿不到 2。
- 6 个指标 × 2 架构 × 2 libc = 24 格，满分 48。

基线（同一 QEMU 的 Linux 成绩，Mbits/s）：

| 指标 | 基线 |
|---|---|
| BASIC_UDP | 393 |
| BASIC_TCP | 796 |
| PARALLEL_UDP（SUM） | 442 |
| PARALLEL_TCP（SUM） | 1310.7 |
| REVERSE_UDP | 381 |
| REVERSE_TCP | 792 |

我们的典型值（v21.34 实测）：

| 指标 | RV | LA | ratio | 分数 |
|---|---|---|---|---|
| BASIC_UDP | 883 | 804 | 2.0~2.2 | 1.51~1.55 |
| BASIC_TCP | 1259 | 990 | 1.2~1.6 | 1.20~1.37 |
| PARALLEL_UDP | 1096 | 850 | 1.9~2.5 | 1.48~1.60 |
| PARALLEL_TCP | 1290 | 979 | 0.75~0.98 | **1.00（地板）** |
| REVERSE_UDP | 872 | 761 | 2.0~2.3 | 1.50~1.56 |
| REVERSE_TCP | 5253 | 5888 | 6.6~7.4 | 1.85~1.87 |

要点：

1. **PARALLEL_TCP 是最贵的格子**：Linux 5 流合计 1310，我们 1300（单流能到
   1259，说明总带宽被单 vCPU 共享，不是每流问题）。ratio≈1 → 只有 1.0。
   要拿 1.5 得做到 2 倍（2621 Mbits/s），在 TCG 单核下不现实。
2. **REVERSE_TCP 已经接近渐近线**（1.85→1.9 需要 7920 Mbits/s）。
3. UDP 三格在 1.5 左右，每 +0.1 需要再快 ~20%。

## 3. 为什么 TCP 只有 ~1.2 Gbits/s

用探针内核（`/mnt/data/opencode/exp-v2128`）在 guest 内测得：

- `sb_write_user` 一次 128 KiB 写入：prefault ≈0.7 µs、等锁 ≈0.01 µs、
  **memmove ≈180~200 µs**（≈650~700 MB/s，TCG 软 MMU 的实际上限）。
- 收方向还有一次同样的 copyout → 每字节 2 次拷贝，净上限约 325 MB/s
  （2.6 Gbits/s）。当前 150 MB/s，说明还有约 2 倍的 syscall/调度开销。
- 块大小扫描（RV，`-t 1`）：16K=742、128K=1130、1M=1190 Mbits/s
  ——128K 以上已摊销掉每块开销，剩下的是纯带宽，符合“拷贝 + 固定开销”模型。
- `pselect6` 每次 16~44 µs，`read/write` 各约 53 µs（含阻塞），
  每个 128K 块 4 个 syscall；剩余时间在调度与 ring 管理。

因此 v21.34 的 SUM 快路径是**方向正确但收益有限**（RV +3~7%），
因为瓶颈不在拷页路径，而在每字节的两次内存拷贝本身，而 TCG 的
memmove 速度就摆在那里。

## 4. 四个改动

### v21.34 RV SUM 快路径（`kernel/mm/vm.c`）

`copyin/copyout` 原来逐页 walk + 4 KiB memmove。RV 非 KPTI 设计下内核
就跑在进程页表上，开 `sstatus.SUM` 后整段一次 memmove 即可。仅 `#ifdef RISCV`；
copyout 额外检查 PTE_W / COW（只读页回落到慢路径）。
效果：RV iperf 各格 +0.03~0.07，UDP sender 882→953 Mbits/s。

### v21.35 pselect6 字扫描（`kernel/syscall/sysproc.c`）

每次 `select()` 都按 1024 个 bit 逐位扫，实际通常只有几个 fd。
改成按 fd_set 的字（64 位）取位、用自写 ctz（freestanding 无 libgcc）
逐位处理；exceptfds 先做“全零快速判断”。省 CPU，不改语义。

### v21.36 UDP 队列加深（`include/net/socket.h`）

`UDPQ_MAX` 64→192、`UDPQ_N` 128→384（+8 MB BSS）。官方实测丢包率
2~6% 没有变化，iperf 家族分也未提升（33.6 vs 34.0，噪声内）。
保留（对突发更宽容），但**不是**得分点。

### v21.37 回收地址空间不再关中断（`kernel/proc/proc.c`）—— 本轮核心

现象：iperf 的 6 个测试背靠背跑，下一轮的 client 偶尔收到
`the server is busy running a test. try again later`，该指标直接 0 分。
v21.33 打在 LA/musl 并行 TCP，v21.36 打在同一组的反向 UDP，
约每两轮出现一次（每次 −1.0~−1.5）。

定位过程（全部有日志）：

1. 官方串口里 server 自己输出 `Server listening on 5001 (test #5)` 后立刻
   被 deny —— 说明 server 还在上一轮（`ctrl_sck != -1`）时就接受了新连接，
   `iperf_accept()` 走 `ACCESS_DENIED` 分支（iperf 3.13 源码确认）。
2. 探针内核给 connect/accept/close 打 rdtime 时间戳：client 关闭控制连接后
   **server 端 30 ms 内没有任何系统调用**，下一次 syscall 就是新 client 的
   connect 把它唤醒（`la-life2.log`）。
3. 给 `poll_wait_ready` 加唤醒探针：tick 时 `pollwait_n=1`，但
   `wakeup()` 在 `&pollwait_chan` 桶里 `hit=0` —— 说明 sleeper 已被唤醒
   （state=RUNNABLE），只是**28 ms 没被调度**（`la-wku.log`）。
4. 给 `push_off/pop_off` 加中断关闭时长统计：单次最长 **~18 ms 中断关闭**，
   外层锁是 `wait_lock`（`la-irq4.log`）。
5. 代码确认：`waitpid/wait4/waitid` 在持有 `wait_lock` + `pp->lock` 的情况下
   调 `freeproc()`，而它要拆掉整个地址空间（iperf3 客户端 ~20 MB，
   几千次 kfree + 文件 close）。中断关 18 ms → 100 Hz tick 停摆 →
   server 的 select 唤醒排不上调度 → 下一个 client 已连上来 → busy。

修复：在 `wait_lock` 下把 zombie 的 `parent` 清 0（对外不可见），
释放锁后再拆地址空间（中断保持开启），最后只拿 `pp->lock` 清槽位。
`freeproc()` 拆成 `freeproc_addrspace()` + `freeproc_tail()`，
其他调用点行为不变；线程（tid != tgid）仍走原来的加锁路径。

验证（LA 探针，4 轮 × 6 个 iperf 测试）：

| 版本 | busy 次数 | >3 ms 关中断事件 |
|---|---|---|
| 修复前 | 9 | 37（全部 wait_lock） |
| 只移出 wait_lock（仍在 proc 锁内拆） | 6 | 37（变成 proc 锁） |
| **完整修复** | **0** | **0** |

## 5. 剩余空间与不做什么

- PARALLEL_TCP 的 1.0 地板来自 Linux 自身也只有 1310（单核共享带宽），
  需要 2× 才 +0.5，收益/风险不划算。
- UDP 想从 1.5 到 1.7 需要 3.3× 基线（1300 Mbits/s），受 TCG 拷贝带宽限制。
- 已经确认不可达：lmbench ctx 6 项（QEMU satp 全量刷 TLB）、
  `bw_file_rd io_only`（71.7 GB/s 基线）。
- 若以后继续 iperf，唯一有意义的方向是**减少每字节的拷贝次数**
  （零拷贝环回 / 页重映射），而不是继续调队列或 syscall。

## 6. 证据索引

- `/tmp/opencode/final-v2134-run/`、`final-v2136-run/`：官方全量日志与判分 JSON
- `/tmp/opencode/ramfsbench/rv-bs2.log`：块大小扫描 + WPROF（拷贝耗时/切换数）
- `/tmp/opencode/ramfsbench/la-life2.log`：连接生命周期 + rdtime
- `/tmp/opencode/ramfsbench/la-trace2.log`：server 端 syscall 时间线
- `/tmp/opencode/ramfsbench/la-wku.log`：`WKU hit=0`（已唤醒未调度）
- `/tmp/opencode/ramfsbench/la-irq4.log`：`IRQOFF ... lk=wait_lock`
- `/tmp/opencode/ramfsbench/la-fix2.log`：修复后 0 busy、0 长关中断
- iperf 3.13 源码：`/tmp/opencode/iperf_server_api.c`、`iperf_error.c`

## 7. 平台提交计划（2026-12-09 14:08 记录）

- 平台当前：**2649.2917，rank 19/79**，最近一次正式提交 2026-12-09 02:54:06。
- `automation/probe_once.py` 的硬护栏是 **24h 内最多 1 次正式提交**，因此今天不能再提交；
  用户确认等到 **2026-12-10 02:54 之后** 的低负载窗口提交 v21.37。
- 已安装一次性 cron（用户 chaos）：
  - `55 2 10 12 *`、`30 4 10 12 *` → `/mnt/data/opencode/automation/submit_v2137.sh`
  - 脚本流程：CDP 保活检查 → `status` → `probe --yes`（提交探针并**验证取消**）
    → 仅当 `class=empty 且 cancel_ok` 才 `real --yes` → 结束后自删 cron。
  - 任何异常（登录过期、平台排队、取消未验证、对话框未就绪）都**不提交**，
    日志写 `/mnt/data/opencode/logs/submit-v2137.log`。
- 取消方式：`crontab -l | grep -v submit_v2137.sh | crontab -`。
- 提交的代码 = GitLab main `6c7b13e`（ipref 修复代码在 `74a47c1`），tag
  `final-v21.37-local-2684`。

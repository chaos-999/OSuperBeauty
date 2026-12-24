# 2794 阶段优化分析与收尾记录（2026-12-23）

## 0. 当前结论

- **main 保持 c5**：`5a0e3b8`（含 N67 negative dcache 修复 + c1 接收侧零拷贝 + c2/c3 pipe zero-copy + pin batching + c5 微调）。
- **本地 111 1:1 平台口径（`-icount shift=1`）全量验收**：
  - `rc=0`、`wall=1310s`、23/23、0 panic、双串口 `All tests completed`
  - LTP raw **20193**（RV 10148 + LA 10045）
  - busybox `fail=0`（54×4）
  - 性能合计 **700.1268**：
    - lmbench 272.66
    - libcbench 149.89
    - iozone 158.88
    - iperf 47.44
    - netperf 39.56
    - cyclictest 31.70
  - 固定项 2094（含 LTP 1000）→ 预计平台总分 **2794.13**。
- **平台当前已记录成绩仍为 2768.2949**（2026-12-23 13:11:39，N62）。c5 尚未提交平台；不要用未全量验证的候选覆盖。
- 榜首 `我的内核青春恋爱物语果然有问题` **2798.2255**；本队 c5 预计比其低 **4.10**。
- **继续冲 2800 无现实可行性**：绝对不可达约 77.5 分，理论绝对上限约 2800.5；现实剩余可争约 0.5 至 1.2 分。

## 1. 2794 候选 c5 的组成

- N67：禁用 A110 negative dcache（`dc_put_neg` 不写、`dc_get` 忽略 `ino==0`），恢复 LTP raw 20193 与 busybox 54×4；根因是 `open(O_CREAT)` 负缓存导致后续 stat/rm 报 ENOENT。
- c1/c2/c3：socket 接收侧零拷贝批量页替换、pipe zero-copy、`user_pin_range` 2MiB 批量校验/pin、VM range replace 修复。
- c5：LA 关闭 pipe zc 收回小回退、RV `copyout_resident` 跨页快路径等。
- 关键文件：
  - `/tmp/opencode/ic-c5`
  - `/tmp/opencode/final-c5p1-111-run/`（1:1 shift=1 全量）
  - `/tmp/opencode/final-c5v-217-run/`（217 shift=3 全量 2749.18）
  - `/tmp/opencode/floor_removed_remaining.md`（剔地板后 336 格明细）

## 2. 计时与评分模型的关键事实

- 平台 QEMU：`-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm`。
- icount shift=1：每条 guest 指令推进 2ns 虚拟时间；宿主机速度和 QEMU TCG host 开销不写入 `clock_gettime`。
- 时间格 `score = 2 - 当前耗时/基线耗时 = 2 - 当前指令/基线指令`；吞吐/速率格按对应比值。
- 用户态指令上限：`score_max = 2 - U/B`；若 `U/B >= 1`，即使内核指令归零也在 1.0 地板。
- 392 性能格满分 784；56 个不可达 floor 格缺口 56.00；剔除后 336 格当前 644.13、满分 672、缺口 27.87。
- **绝对不可达分数估算约 77.5 / 784**（含 56 floor + 用户态固定上限），性能理论上限约 706.5，含固定项理论总分约 **2800.5**；现实不可全兑现。

### 2.1 实测二进制指令数证据

- 提取自镜像 `/tmp/opencode/icount-images/sdcard-rv.img`、`/mnt/data/opencode/icount-images/sdcard-la.img`：
  - `/glibc/libc-bench`、`/musl/libc-bench`、`/glibc/lmbench_all`、`/musl/lmbench_all`（RV/LA 共 8 个文件）。
- `strlen`：主循环约 1 指令/字节（RV glibc/musl）或 0.75/0.875 指令/字节（LA glibc/musl）；主循环占总指令 99.65% 至 99.74%。
- `strchr`：RV glibc 主循环 11 指令/8B，总指令 68.88M，基线允许 6.41M，差 10.75×。
- `memset`：主循环占总指令 99.43% 至 99.64%，当前已过线，残差仅 0.36% 至 0.57%，用户态上限分约 1.01 至 1.38，最多再挖 0.003 至 0.004/格。
- lmbench `bread`：258 指令/1024B，512KB 固定 132,096 指令；`mmap_only` 实测 132,143 至 132,190，残差 <0.1%，上限分 1.477；`bw_file_rd` 内核归零上限 1984.5 MB/s，仍低于 open2close 基线 2637.494，永久 1.0。
- 8 个低分项的用户态/基线对比：`fork+execve` 用户态近 0；`mmap_only` U/B=0.523；`stdio` 0.475 至 0.712；`tiny1/2` 0.364 至 0.926；`memset` 0.617 至 0.988；thread glibc RV/LA 0.887/0.722、0.894/0.727；thread musl U/B>1 永久 floor。

## 3. 前 6 项深挖结论

### 3.1 LA glibc fork+execve / fork+exit：降级放弃

- 现象：`fork+execve` LA glibc 729µs，`fork+exit` 718µs；LA musl 104/98µs，RV glibc 231/100µs。
- 诊断探针 `/tmp/opencode/diagp-diagfork-la`（`D` 树）结果：
  - 单 fork 内核 `fork_t`：glibc 约 33k ticks、musl 约 14k ticks；
  - `uvmcopy` 占 fork 64% 至 72%；
  - `lamm` dblock 复制在 glibc 为 8,170 ticks/fork（25%），musl 仅 188 ticks（1.3%）；
  - reap 中 `proc_freepagetable` 占 96% 至 97%；
  - 子进程从 fork 返回到 exit 陷入：glibc 约 2.78M ticks/fork，musl 约 0.395M ticks/fork，占单次耗时的约 98%。
- 结论：约 98% 耗时在子进程用户态路径（`__libc_fork` 返回、`benchmp_childid`、`handle_scheduler`、glibc `exit()` 清理/陷入前路径），内核 fork/reap/dblock 只占约 2%。该 0.8 分不应再作为内核主攻方向。

### 3.2 LA glibc malloc_thread_local/stress：仅剩 futex 尾

- 历史插桩 LA syscall 约 16% 至 19%，RV 约 0 至 3%。
- glibc 总量 42.4 至 43.7M，基线 48.2 至 48.5M，用户态上限分约 1.27，当前 1.12。
- musl 总量 65 至 83M，扣掉 19% 内核仍大于基线，永久 floor。
- 可争约 0.1 至 0.3，需先做 futex WAIT/WAKE 计数 + 单 waiter 快速路径优化；未改。

### 3.3 fs latency 1k/4k remove

- 1k remove 1.28 至 1.54M ops/s，基线 255,558；4k remove 约 1.90 至 1.92。
- `ic-a130b-probe3.log`：remove 约 339 指令/op；路径 `sys_unlinkat -> uvm_user_str64_quick -> ramfs_try_parse_fast -> ramfs_unlink_prepared -> bucket/name_eq/free list`。
- 当前 `fastspin` 在 syscall IE=0 直接返回，A132 扩大 buckets 无明显收益；瓶颈是固定解析/哈希/比较指令链。
- 预计改后 +0.2 至 0.4，风险低；尚未实施。

### 3.4 lmbench context switch 2 至 32

- RV 2 至 32 均约 1.24 至 1.28µs；LA N=2 至 8 约 0.75 至 0.84µs，N=16 至 32 约 1.13 至 1.22µs。
- 每 hop 约 620 至 640 指令：两次 syscall、4B pipe read/write、`sleep_direct/wakeup_direct`、CFS pick、`swtch`、`usertrapret`；32KB bread 已由 overhead 相减抵消；LA 大 N 有 guest TLB refill 代价。
- 预计 +0.1 至 0.2；尚未实施。

### 3.5 iozone fwrite/fread 4 freaders、write/read 4 readers

- A151 micro（RV）：`read` 692、`pread` 654、`write` 704、`pwrite` 664 指令/op；`readv` 8+1016 1211、`writev` 1223、`preadv` 1549、`pwritev` 2112。
- musl stdio 1KB 缓冲走两段 readv/writev，每记录比普通 read/write 多约 520 指令；iozone 总缺口 1.12。
- 已做候选 **`/tmp/opencode/ic-c6`**（未合 main）：
  - `vfs_ext_readv_fast`/`writev_fast` 顶部加入 `iovcnt==2` 专用路径，支持单页和跨页 `b68_user_segs`；
  - RV A151 micro：readv 1211→1062（-149）、writev 1223→1065（-158）；preadv/pwritev 未变。
  - 构建 RC=0、0 error（RV/LA）。
  - 收益有限：主要影响 musl freaders 两格（总缺口约 0.08），预计总分仅 +0.01 左右。

### 3.6 iperf UDP / 短 TCP

- 诊断探针 `/tmp/opencode/diagp-diagudp-la`：
  - `udp_send=171475`，`send_zc=171447`（99.98%）；
  - `udp_recv=169591`，`recv_zc=169563`（99.98%）；
  - `remap_try=169563`，`remap_ok=169563`，`remap_fail=0`（100% 成功）。
- 排除“接收缓冲页不对齐导致回退拷贝”。
- 候选 **`/tmp/opencode/ic-c7`**：LA 下 `user_zc_do_replace_range` 逐页 `invtlb_va` 取代每包全量 `cow_flush_tlb`；RV 保持原样。
  - 同探针 iperf：BASIC_UDP 11.9→12.1 Gbit/s（+1.7%），PARALLEL_UDP 15.4→15.7 Gbit/s（+1.9%），remap 仍 100%。
  - 收益约 +0.02 至 0.05，且需 TLB 一致性/LTP 验证，优先级低；未合 main。

## 4. 2798 榜首对比

| 家族 | 榜首 | c5 预计 | 差值 |
|---|---:|---:|---:|
| lmbench | 275.39 | 272.66 | +2.73 |
| libcbench | 150.14 | 149.89 | +0.25 |
| iozone | 159.32 | 158.88 | +0.44 |
| iperf | 47.73 | 47.44 | +0.29 |
| netperf | 39.69 | 39.56 | +0.13 |
| cyclictest | 31.95 | 31.70 | +0.25 |
| 合计性能 | 704.23 | 700.13 | +4.10 |

- 固定项 1094、LTP 1000 双方相同；对方 LTP raw 22242 高于我们的 20193，但已封顶不加分。
- 4.10 中 2.73（66.5%）来自 lmbench 全域小幅领先；其余 1.37 分散在五族。

## 5. 后续建议

- 不再覆盖当前已验证的 c5 平台提交基线；如必须继续，仅保留低风险候选：
  1. fs latency remove（预计 +0.2 至 0.4）
  2. iozone 通用 1KB read/write 路径（预计 +0.15 至 0.3）
  3. LA glibc thread futex 尾（预计 +0.1 至 0.3）
- 现实总增益约 0.5 至 1.2 分，目标约 2795 至 2796；2800 不现实。
- `ic-c6`/`ic-c7` 未合 main，使用前须按全量 gate 重新验证（23/23、0 panic、LTP 20193、busybox 54×4、rc=0）。

## 6. 清理记录

- 保留官方 grader 镜像 `zhouzhouyi/os-contest:20260510`（绝不删除）。
- 清理临时 Docker 容器、构建缓存、探针 qcow2、本地解压 icount 镜像副本、`a151p-*`/`diagp-*`/`a108p-*` 探针目录。
- 实际释放：`/` 约 7 至 8GB（可用 22GB → 29GB），`/mnt/data` 约 4.75GB（可用 15GB → 25GB）；Docker 构建缓存 12.48GB 与 103 个非运行容器已清空，仅保留运行中的 tailscale 容器与官方 grader 镜像。

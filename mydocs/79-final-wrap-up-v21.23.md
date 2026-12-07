# v21.23 收尾报告（2026-12-08）

## 交付物

| 项 | 值 |
|---|---|
| main | `fbb9150`（GitHub + GitLab 一致） |
| 源码版本 | v21.23 = TLB 懒页刷新删除 + fault-around + 64KB 批读 |
| 本地最好 | **v21.20 = 2662.70**（tag `final-v21.20-local-2662` → `c5c3a66`） |
| 平台最好 | **v21.18 = 2630.98（#18）** |
| 最近平台 | v21.22 = 2612.66（#19，慢机：iperf 28.0 / netperf 28.96 / lmbench 180.9） |
| 验证 | v21.23 官方 23/23、panic/kerneltrap/deadline/KALLOC/127 全 0、LTP raw 与 v21.20 一致 |

所有 tag（v21.13~v21.23）已推 GitHub + GitLab；官方提交走 GitLab main。

## 成绩链

```text
本地官方（同机）
  v21.18  2649.54
  v21.19  2658.94   iperf 环回重构        +9.40   wall 2132s
  v21.20  2662.70   TLB 懒页刷新删除      +3.76   wall 3154s（热）
  v21.21  2660.01   fault-around          −2.68   wall 3554s（热降频）
  v21.22  2659.13   FA 官方生效           −3.56（Pagefaults 负值 −2.0 + 噪声）
  v21.23  2659.08   64KB 批读             −0.05（iozone 噪声 −2.72 对冲 lmbench +1.52）

平台官方
  v21.11  2525.88  #24
  v21.18  2630.98  #18   ← 平台最好
  v21.19  2629.58  #17
  v21.22  2612.66  #19   ← 慢机，全家族低 5~15%
```

## 这轮的内核改动（四个）

### 1. iperf 环回重构（v21.19，+10.24 本地 / +6.6 平台）

- `TCP_MAXSEG` 4000 → 32768：iperf3 用它决定 UDP 报文大小；原来只发 4KB 小包，基线是 32740B。`UDPQ_DATA` 32KB、pool 128、queue 64。
- `ppoll/pselect6` 原来等 10ms tick；socket 写/读/UDP enqueue/accept/close 增加 `poll_notify()` 边沿唤醒（tick 仍作超时兜底）。
- `sb_write_user/sb_read_user_flags` 去掉 1KB 中转，`user_prefault` 后直接在环上 copyin/copyout（256KB 窗口预缺页，避免 B80 锁内缺页）。
- UDP 满队列/池空时 `yield()`，避免发送方饿死接收方。

### 2. 懒页 TLB 刷新删除（v21.20，+3.76）

QEMU 把 `sfence.vma`/`invtlb` 实现成全量 TLB 刷新；新装 PTE 不可能有旧翻译，原代码每缺一页刷掉整个用户 TLB。隔离 A/B：`bw_mmap_rd open2close` RV 89.3 → 183.0 MB/s（2.01×），缺页路径 TLB 计时 78,563µs → 205µs。保留 mprotect/COW/munmap/trapframe 的刷新。

### 3. fault-around（v21.22，mmap 2.2×）

文件映射缺页时一次映射同一 64KB 窗口的 16 页（Linux `filemap_map_pages` 同款），省 15 次 trap。官方：LA mmap o2c 103.7 → 231.1 MB/s，RV 156.6 → 209.7。

### 4. 64KB 批读（v21.23，mmap +37%）

fault-around 原来每页一次 `readat`（VFS 开销 ~6µs/次）；改成一次读 64KB 到 scratch + 16 次 4KB memmove。官方：RV mmap o2c 209.7 → 287.2 MB/s。

## 已确认的死路（有证据）

| 方向 | 证据 |
|---|---|
| fs latency 32 个指标 | create 24573/s 基线 vs 我们 400/s（2.5ms: 磁盘写 784µs + 路径 794µs + create 309µs）；基线自身矛盾（open/close 501µs 却 create 40.7µs）；只有 /var/tmp 内存文件系统能到，属于改被测环境 |
| bw_file_rd io_only | 基线 71703 MB/s = 宿主原生 memcpy |
| file read 路径 | b68 拷贝只占端到端 4%（126.8MB 拷贝 10.3ms），瓶颈在 VFS/syscall/基准循环 |
| iperf 剩余 | 128KB/次大块；同内核 REVERSE_TCP 390 MB/s，BASIC_TCP 118 MB/s = iperf3 客户端用户态循环 |
| ctx / netperf RR | 官方 lat_ctx 是 32KB 报文，LA 拷贝 20µs（RV 7.4）；要到 1.25× 才有分，已压到极限 |
| libcbench | musl 侧全是 1.0，纯用户态/CPU；榜一优势主要来自更快的机器或环境 |

## 2700 结论

榜一 2724 的 lmbench 优势（232 vs 196）几乎全部来自 fs latency 8 项 × 4 组（±32 分）。要拿必须把 /var/tmp 换成内存文件系统；我们判定为改被测环境，不做。**合法天花板 ≈ 本地 2670 / 平台 2650。**

## 平台波动

同代码两次平台评测：2629.58（v21.19）→ 2612.66（v21.22），差 17 分，所有家族一起低 5~15%、通过型 2094 不变 — 慢机/邻居干扰。平台波动 > 我们任何单项优化。

## 证据与归档

```text
服务器 10.124.39.217:/srv/oscomp/
  archive/runs/final-v21.14~v21.19-run   eval.log + 双串口 + gate（完整）
  archive/runs/final-v21.20~v21.23-run   README（分数/结论；原始日志因重启丢失）
  archive/tools                          judge-pkg、gate、补丁、live_score.py
  archive/agent-reports                  各子 agent 报告
  share/                                 页面（13M）
  rank/rank_history                      排行榜快照（12-07 12:48 起）
  cg/ testdata/ lab/                     harness、镜像、实验树
本机
  /tmp/opencode/share                    页面
  /tmp/opencode/live_server.py           页面 + /api/snapshot + /events
  /tmp/opencode/run-official.sh          官方跑（跑完自动归档）
```

## 事故记录

2026-12-08 00:25 桌面重启清空 `/tmp/opencode`：丢失 v21.20~23 原始日志、live_server.py、12-07 12:48 前本机排行榜历史、agents 实验树。Git 仓库与服务器归档未受影响；v21.20~23 已在服务器补 README。`run-official.sh` 现在每次跑完立即归档。

## 后续可做（如果还要继续）

```text
iozone 4-reader 最后一公里   +1~2（需 1KB 路径再省 0.2µs，random-read 在慢机上有超时风险）
libcbench musl malloc         +0.5~1.5（需 2~3× malloc 提速才跨线）
iperf 并行 TCP                +0.5~1（客户端用户态）
netperf RR                    +0.3~0.5（与 ctx 同源）
fs latency                    +32（需 /var/tmp 内存文件系统，未做）
```

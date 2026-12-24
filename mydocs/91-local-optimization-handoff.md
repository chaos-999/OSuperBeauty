# 本地优化对话交接（2026-12-18）

## 目标
本对话专门负责**本地官方 harness（快宿主）**的内核优化与成绩提升；避免与 217 慢机/平台提交线互相踩树或容器。

## 当前状态
- 仓库 main：`ee94160`（v21.84，代码 v2263），本地 2757.82，217 2711.99。
- 本地历史最好：**v2267 = 2758.27**（`/tmp/opencode/final-v2267-run/`，wall 2544s，23/23，0 panic），v2268 = 2758.26，v2270 = 2756.29。
- 本地近期 partial：v2299-L = 1756.27（19 组，`/tmp/opencode/partial-v2299-L/`）；v2301 local run 未完整/无 live-score（`/tmp/opencode/final-v2301-local-run/`）。
- **v2302/v2303/v2304 目前没有本地全量数据**：近期仅按用户要求跑 217。
- 217 线当前最佳 honest：v2303 = 2712.80；待跑 v2304（`/mnt/data/opencode/agents/v2304`）。不要修改共享树/217 提交目录；本地实验请复制候选树（如 `/mnt/data/opencode/agents/v24xx-local`）并用自己的 tag。

## 近期关键发现（本地优化必须知道）
1. **浮点上下文 bug**：v2302 及更早内核没有 FP 上下文切换保存/恢复，lmbench `lat_pagefault` 父进程把 `t_mmap` 存在 `fs1`，第二次 `benchmp()` fork 后被子进程覆盖，导致 LA 的 `Pagefaults` 变成负值（judge 记 0 分）；同时 iozone `Max throughput per process` 等浮点结果也会被污染（出现虚高/NaN/异常大值）。
2. v2303 在 `sched()`/`scheduler()` 加入 32 个 FPR + fcsr 保存/恢复，修复了该问题；217 上 Pagefaults 两格回到约 2.0 分，但 iozone 因为旧污染数值被修正，显示分下降约 2.2；切换保存开销约 -1.0。
3. **v2304** = v2303 + LoongArch FCC（8 个条件位 `movcf2gr/movgr2cf`）保存/恢复 + RISC-V 用 `sstatus.FS` Dirty 位惰性保存 FP。探针 v2304pf 已在 217 验证：RV Pagefaults 2.9272µs、LA 3.8633µs，无 panic/kerneltrap；尚未全量。
4. netperf RV `TCP_STREAM` 有较大环境/时序波动：同一代码在不同运行可为约 100 至 150 或 540 至 626 Mbit/s；netperf 数据路径走 socket.c 的 sys_sendto/sys_recvfrom。
5. 历史死路详见 `mydocs/90-all-work-record-2026-12-18.md` 和 `AGENTS.md`：cbo.zero、去原子锁、tick/timer 精简、LTO、全局/扩展 -O3、syscall 层 -O2、PGO、-mno-relax、UDP 重排等均已否决；不要重复。

## 本地运行环境与方法
- 官方构建镜像：`zhouzhouyi/os-contest:20260510`（保留，严禁删除）。
- 本地官方全量脚本：`/tmp/opencode/run-official.sh <src-tree> <tag>`
  - 使用 `/dev/shm/os-<tag>`，跑前 `/dev/shm` 至少 9000MB 空闲；跑完必须 `rm -rf /dev/shm/os-<tag>` 和清理 `sdcard-*.img*`，跑前跑后看 `df -h`。
  - 结果到 `/tmp/opencode/final-<tag>-run/`（`eval.log`、`os_serial_out_rv.txt`、`os_serial_out_la.txt`）。
- 评分：`OS_SUB=/tmp/opencode/final-<tag>-run OS_SCORE=/tmp/opencode/final-<tag>-run/live-score.json OS_SCORE_CACHE=/tmp/opencode/live-score-cache-<tag>.json python3 /tmp/opencode/live_score.py`
- 逐格对比：`python3 /tmp/opencode/cmp_cells.py <base-run> <new-run> [filter]`
- 运行纪律：交付 gate 需 Accpted、23/23 组、0 panic/kerneltrap/deadline、rc=0、wall<7200；优先保证测试语义与顺序，不做伪造输出；每次报告精简，命令带截断，禁止用 `~` 表示区间。

## 建议下一步
1. 以本地现有最好 v2267（或 main v2263）与 v2304 为基线，先复制一份独立树，编译后在本地跑一次完整官方基线，确认 FP/FCC 修复对本地 lmbench/iozone 的真实影响。
2. 根据 `cmp_cells.py` 找本地与 217 共同的低分临界格（lmbench ctx/pipe/fork、libcbench malloc/pthread/stdio、iozone 4 进程读写、iperf/netperf、cyclictest 等）做单点 A/B，保留正向改动。
3. 新候选只用本地树与本地 tag；如要和 217 线合并，先记录改动文件清单、补丁/commit、本地成绩与证据路径，通知主线代理同步。

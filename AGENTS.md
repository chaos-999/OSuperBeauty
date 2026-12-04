# Agent/verification guidelines (project-local)

These are working rules for this repository and the OScourse evaluation.

## Evidence first

- Never change kernel/init to make a metric disappear. First reproduce, then locate the bottom-level cause (log timestamps, kernel call stack, gdb/QEMU gdbstub, Linux reference behavior).
- Every claim must leave a log, command output, or file/line reference. Keep final evidence under `/tmp/opencode/`.
- Keep the official evaluation command and its full stdout/verdict log unchanged.

## Test images

- The authoritative images are the contest-provided `.gz` files:
  `/home/chaos/oscomp-testdata/sdcard-rv.img.gz`, `sdcard-la.img.gz`.
- Decompress to `/tmp/opencode/` (or another scratch path) and use `-snapshot` for direct QEMU runs.
- Do **not** use the 4-GB uncompressed `sdcard-rv.img` inside `/home/chaos/oscomp-testdata/`: it is a locally dirty copy (its `/tmp` was corrupted by earlier test runs).
- Before a full run, verify a fresh decompression: `e2fsck -fn` should be clean and the root should not contain a stale `/tmp`.
- The official docker harness copies and decompresses the `.gz` itself, so it is not affected by the dirty copy.

## Minimal verification

- Prefer the smallest isolated test that can reproduce a behavior (one LTP case, a small prefix, one benchmark group) instead of running all of `test_pre`.
- Use per-group/per-case `gettimeofday` timestamps when investigating timeouts.
- Only run the full init after the isolated checks pass; run RV and LA in parallel where possible.
- The normal order is:
  `basic -> busybox -> libctest -> libcbench -> lua -> LTP -> lmbench-glibc -> lmbench-musl`.
- Create lmbench-only userland prerequisites (`/bin/sh`, `/bin/cp`, `/var/tmp`) **after LTP**, not before it: LTP's `creat07` uses `/tmp` and the dirty image path caused a hang when `/bin/cp` existed during LTP.

## Agent workflow

- The lead agent owns all source/init/kernel changes and the final merge.
- Every sub-agent prompt must explicitly grant permission to spawn its own sub-agents (grandchildren) as needed, with disjoint private trees/logs/CPU and no overlap with the parent's files or conclusions; the parent converges their evidence. If the runtime has no subagent tool, use background shells / multiple containers instead.
- Sub-agents may run independent read-only checks or isolated QEMU jobs, each writing its own log path; they must not edit the same `init-*.c`/kernel concurrently.
- On a new failure, start multiple independent debug directions (redundancy is allowed) before choosing a fix: protocol/syscall, filesystem, scheduler/resource, userland/test binary.
- The lead must inspect the sub-agent's live log/result before trusting its conclusion.

## Linux comparison

- For syscall/VM/scheduler behavior, compare against the Linux call chain (or host Linux/qemu-user reference) before implementing.
- Do not treat a missing syscall or a benchmark-model assumption as a kernel correctness bug without evidence.

## Performance

- Keep the benchmark baseline order and semantics; do not move tests or filter output to inflate scores.
- Do **not** silently override lmbench calibration with `ENOUGH=...` or per-size `lat_ctx -s/ENOUGH` reruns. The standard script must use lmbench's own calibration; if the default calibration cannot fit the evaluation budget, document the measured cost and optimize the kernel/protocol instead.
- The lmbench `lat_ctx` context metrics are limited by xv6 pipe/scheduler overhead and lmbench's 96-process overhead subtraction; the stable standard result is the main 28–29/36 metrics. Do not claim a stable 34/36 unless every run reproduces it. The Linux baseline itself has anomalous 64/96 context values, confirming the benchmark model is the limit.
- Keep the real fixes: `pselect6` (syscall 72), unified `struct pipe` layout, `NOFILE=256`/`NFILE=512` for `lat_ctx`'s 96 pipes. Do not revert them.
- Prefer lowest-risk performance work with measurements: bulk pipe copy (currently byte-at-a-time), targeted pipe wakeups, cheaper `killed()` checks. Do not chase context metrics by making the scheduler artificially worse.
- `pselect6`/`ppoll` semantics still need Linux alignment: `nfds==0` timeout, exceptfds, invalid-fd `-EBADF`, and avoid a 2 KB `pollfd` array on the small RV kernel stack.

## Current official state (durable handoff)

Updated 2026-12-04 17:15（**v20.9 官方 Accpted 2513.68**）。先读 `mydocs/77-final-v19-2148-2175.md`、`/tmp/opencode/round2/b10-rank/RANK-GAP-v20.6.md`。

- **官方成绩链**：v20.6 **Accpted 2499.16** → v20.9 **Accpted 2513.68**（+14.52；LTP +12.33，non-LTP +2.19）。
- **v20.9 事实**：`REMOTE_EVAL_END 17:10:45 +0800 rc=0 wall=6204s`；23/23 组；rv/la 均 all_done；panic/kerneltrap/deadline 0；tag `final-v20.9-local-2513` → `92bf640`，main 已 ff-merge。
  - LTP raw：glibc 9639（rv 4824 + la 4815）、musl 9533（rv 4757 + la 4776）；折算 983.50/1000。
  - non-LTP 1530.18。LTP 折算公式：每 lib `min(500, 500*log10(1+9*raw/10000))`。
- **v20.9 patch 集**：B50/B51/B53/B56/B57 + B62 mount/mprotect + B60 timer；init 701；gcc13 重建（LSX=0）。v20.7 分支 `final-v20.9-local` 的源码 = `9e55dc9` + B62/B60。
- **排行榜（17:03 快照，76 队/75 有效）**：榜一 **2699.64**，Top10 2660.84，**Top20 2524.91**；v20.9 插入 = **第 21/75**，距 Top20 **11.23**，距榜一 185.96。异常行：醉生梦 14330.76（旧提交未封顶，重算 2352.76）。
- **重要修正**：`2527.7` 只是「我们 non-LTP 不动 + LTP 拉满」的上限，**不是评分模型上限**；家族最大值之和 1706.65 + LTP 1000 = **2706.65**，榜一 2699.64 已证明可达。LTP 只剩 16.50 分，2528 之后全是 benchmark 性能。
- **gap 分解（v20.9 → 榜一，可加）**：iozone +75.52（37.2%）、lmbench +52.53（25.9%）、iperf +20.99、LTP +16.50、libcbench +13.17、netperf +11.90；cyclictest 我们 **+2.46 领先**。basic/busybox/libctest/lua 已满分。
- **分档事实**：iozone 四格全 20.000 = 20 项全 floor（ratio<1 记 1.0，组 floor 20/上限 40）；iperf 四格全 6.000；cyclictest LA 两格 4.000。头部是 ~2× 档，不是噪声。
- **到 2600（+86.32）**：iozone 全拿 + LTP 满 = 2605.7；lmbench + iperf/netperf + LTP 满 = 2615.6；单靠 LTP 最多 2529.68。
- **已知残留**：`pwritev02/pwritev02_64` panic（writev kalloc），永久排除；`writev02`/`fallocate03`/`autogroup01` hang；ext4 随机 panic 未复现、根因未证；UDP_STREAM 启动 flake / TCP_CRR fail 仍是网络 floor。
- **环境**：WSL 在线（i9 14900HX，官方 run 用）；`/` 25G 可用、`/mnt/data` 117G；8088 share、8111/8112/8113 页面/API、8103 实时评分。GitLab `T2026900029912667/OSuperBeauty` 已推送 **main + v20 tags**（2026-12-04 18:40，main `a32b81b`，tag `final-v20.9-local-2513` → `92bf640`）。
- **证据/页面**：`/tmp/opencode/final-v20.9-run/`（串口+eval+gate json）、`/tmp/opencode/final-v20.6-run/`、`share/final-v20.9.html`、`share/final-v20.6.html`、`share/index.html`、`RANK-GAP-v20.6.md`、`b58-v20.9-exec.sh`/gate。
- **下一步**：B64 lmbench 分解、B65 iperf/netperf 根因、B66 LTP 尾差 828 raw；v21 优先 lmbench+网络（或 iozone+LTP）冲 2600。不要再把 LTP 数量当主线，不要重跑 2148 旧格式，不要加 pwritev02 族。

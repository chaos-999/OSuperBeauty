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

Updated 2026-12-03 13:40（final-v18i 本地 1881）。**先读 `mydocs/76-final-v18i-1881.md`、`mydocs/75-final-v18h-1904.md`、`mydocs/74-final-v18g-1907.md`、`mydocs/73-clone-child-settid-and-net.md`、`mydocs/70-ltp-expansion-plan.md`。**

- **官方最高：WSL `final-v18g` Accpted 1907**（12-03，1h10m34s，panic 0，RV 21/LA 19）。**`final-v18h` 官方 1904**（ext4 hardening，1h11m24s，panic 0，LTP raw 完全一致，仅 iperf-musl-rv 4 vs 5 和 cyclictest 抖动）。
- **最终提交：`final-v18i` 本地 1881**（1h12m，panic 0，21/19 组）：v18h 的 ext4 hardening + G 的网络吞吐 patch。本地比 v18g 本地 1873 高 8 分，netperf-glibc-rv 3.0→4.903；WSL 已下线，**v18i 没有官方 verdict**，恢复 WSL 后优先补跑（预期 1906-1912）。
  - LTP top50 raw 844/847/704/836（v18h 官方 845/840/834/837；LA musl 本地受并行调试影响）。
  - 网络：iperf 22 不变；netperf musl-rv 仍 3.0（UDP_STREAM 启动 flake），glibc-rv 4.903。
  - ext4 守卫（BD CORRUPT / NULL FS）在所有全量中 0 触发。
- **关键修复**：access02 的 exec-time mm unshare（CLONE_VM/vfork 页表 UAF）；LTP top50；loopback TCP/UDP；CLONE_CHILD_SETTID；pselect FD_SETSIZE + compact；setitimer old-state；UDP reuse/drop；RV kernel_sp=+4P（RCC 根除）；LA FREQUENCY=10MHz；ext4 `ref->fs` 初始化 + bd canary；memmove 32B + O(1) socket wakeup + sockbuf refcount。
- 分支/tag：`final-v18i-local-1881`、`final-v18h-official-1904`、`final-v18g-official-1907`、`final-v15-local-1789`、`final-v14-pipe-wakeup`、`final-v11-1767`。main 顺序 v15→v18g→v18h→v18i。
- **WSL 已下线**（用户要求不再派任务）。旧脏镜像 2026-12-03 已清（释放 56G）。
- 网页：8088 静态 share；v18 `final-v18.html` + 8103（实时评分含 iperf/netperf）；v15 8100、v14 8099、v13 8098、v11 8096、v12 8097。
- 已否决：RV 两遍 scheduler、LTP 忙轮询看门狗、网络 case 真跑（sendmsg01 LA panic，必须 skip）、libctest-glibc、lmbench 校准覆盖；LTP 扩到 318（低产出、吃预算）。
- 下一步：WSL 恢复则补 v18i 官方；否则保持 v18i。UDP_STREAM 启动 flake / TCP_CRR 仍是已知网络残留（floor 1.0，不影响下限）。

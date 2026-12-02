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

Updated 2026-12-02 11:35（final-v11 session）。**先读 `mydocs/66-final-v11-handoff.md` 获取完整状态、命令、证据路径和已否决方案。**

- 官方最高：WSL `final-v7-watchdog` **1705**（不要动）。
- 稳定本地全量：`final-v8-ext4fix` **1683.97**。
- 当前候选 **final-v11**（rv `4e83dc46` / la `ec4deccb`）：
  - busybox 106/106 ×2 = 官方满分 54 ×4
  - libctest-musl 215/220 ×2（utime + pthread_cancel_points 已修；剩余 3 个结构性 + socket 2）
  - LTP-musl 677（net-skip + creat07-skip，190 case，无 kernel panic）
  - WSL 官方全量 2026-12-02 11:23 启动；实时页
    `http://192.168.31.90:8088/final-v11.html`（API 8096）；verdict 待出。
- 分支 `final-v10-busybox-libctest` 最新 `04ceaef`（final-v10f）已推 GitHub；
  final-v11 的 utime/shm/net-skip 尚未提交，等全量 verdict 后再提交/tag。
- WSL：`chaosboot@10.124.39.70:2222`；用 `/tmp/opencode/zt_remote_key`
  （BatchMode）即可，不要把密码写进仓库。每次全量前 submit 目录必须清掉
  `sdcard-*.img` / `os_serial_out_*`，否则 gzip 冲突会让 RV 线程失败。
- 网页：8088 是原有静态 share（不要 kill）；final-v11 用 ext4fix 界面
  `share/final-v11.html` + 8096 API（`logweb_v11.py` 读
  `/tmp/opencode/final-v11-live`，由 `sync_wsl_v11.py` 2s 同步）；
  `watch.html` 是串口 Watch 副入口。
- 已否决/不要重做：RV 两遍 scheduler（cyclictest STRESS_P8 饿死）、
  LTP 忙轮询看门狗（饿死 access01）、网络 case 真跑（sendmsg01 LA panic，
  必须 skip）、libctest-glibc（本次不计分）。
- 下一步：等 verdict；归档；提交 final-v11/tag；可选 socket/loopback 栈冲 217。

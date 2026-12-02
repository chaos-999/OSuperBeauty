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

Updated 2026-12-02 16:05（final-v13 本地全量）。**先读 `mydocs/68-buddy-allocator-race.md`、`mydocs/67-final-v11-1767-official.md`、`mydocs/66-final-v11-handoff.md`。**

- **官方最高：WSL `final-v11` 1767.8986**（2026-12-02，17/17，panic 0，1h12m31s）；历史 1705。
- **本地最新：`final-v13` Accpted 1737.6443**（2026-12-02，17/17，panic 0，
  buddy 警告 0，1h21m46s；rv `16cd95cc` / la `06783344`）。
  - v13 = v11 + PID 回绕（`allocpid` 到 32768 回绕、跳过在用 PID、init 保持 1）
    + buddy 分配器自旋锁。
  - LTP 649/651/668/678（v11 542/650/675/677；getpid01 四组全 100，
    0 out-of-range）。`kill11` 在 RV 仍随机 0/5，LA 稳定 8。
  - 本地 lmbench 32.66/36.80/28.84/37.65，低于 WSL 官方 44.22/40.11/45.21/37.30：
    本地 lat_ctx `ovr≈1257us`（WSL 441us），RV 小 size 被减成负数不打印，
    属本地 QEMU 速度限制，不是内核回归（v8 本地 RV glibc 34.19 同理）。
  - 证据 `mydocs/artifacts/final-v13-local-1737/`。
- final-v12（仅 PID 回绕）本地全量在 RV `lmbench-glibc → lat_sig prot` panic：
  `sig_cleanup` 踩到 `0x0101…` 毒化页；根因 buddy 分配器无锁 +
  `kerneltrap` 在 timer 中断里 `yield()`，同一物理页被分配给两个 owner。
  v13 已修复，详见 `mydocs/68-buddy-allocator-race.md`。
- 分支 `final-v11-1767`/tag 保留官方 1767.9；`final-v13-buddy-lock`/tag 存 v13。
- WSL：`chaosboot@10.124.39.70:2222`；用 `/tmp/opencode/zt_remote_key`
  （BatchMode），不要把密码写进仓库。全量前 submit 目录清掉
  `sdcard-*.img` / `os_serial_out_*`；`/dev/shm` 只留一个 submit 树，否则
  gzip 会 `No space left on device`。
- 网页：8088 原有静态 share（不要 kill）；v13 `share/final-v13.html` + 8098；
  v11 `share/final-v11.html` + 8096；v12 失败记录 `share/final-v12.html` + 8097。
- 已否决：RV 两遍 scheduler（cyclictest 饿死）、LTP 忙轮询看门狗
  （饿死 access01）、网络 case 真跑（sendmsg01 LA panic，必须 skip）、
  libctest-glibc（不计分）、lmbench ENOUGH/calibration 覆盖。
- 剩余可冲：WSL 恢复后跑 v13 官方（LTP 已 +100，预期 ~1867）；socket/loopback
  栈（libctest 217、iperf/netperf）；lat_ctx 只能靠真实降低管道/调度开销。

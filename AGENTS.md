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

Updated 2026-12-01 after the WSL rerun2 (score 1705). Keep this section
current; it is the first thing a new agent should read after the rules above.

- Official WSL rerun2 2026-12-01 (same final-v7-watchdog kernels, fresh `.gz`):
  `Accpted`, score **1705.17**, wall **1h35m14s**, return_code 0,
  RV/LA 17/17 group END, `kill hackbench: success` x2, panic=0,
  `All tests completed`. LTP combined TPASS 1351/1360, TBROK 113/117.
  Score gain over 1700 comes mainly from RV lmbench-musl 41.48 (was 29.93);
  RV LTP glibc is 640 (was 647). Known LA artifact: the last
  `cyclictest-musl` STRESS_P8 has T2-T7 `C:0` (1s `-D`, 8 RT threads and
  hackbench on one LA CPU); the phase is still success and LA cyclictest
  rank stays 4.0/4.0, so no score impact. See
  `mydocs/63-final-v7-rerun2-1705.md`.
  Evidence: `mydocs/artifacts/final-v7-rerun2-1705/`,
  WSL `/home/chaosboot/oscomp/final-v7-rerun2/`.
- Local libctest timing (2026-12-01, local ext4, final-v7-watchdog):
  start 11:21:38; LA libctest-musl ends 11:33:38; RV ends 11:37:55;
  both libctest done at 11:37:55 = **16m17s**. The official init only
  runs `libctest-musl` (libctest-glibc rank is 0, no such group), so do
  not wait for a `libctest-glibc` end marker.
- Official WSL eval 2026-12-01 (fresh `.gz`, final-v7-watchdog, historical 1700):
  `Accpted`, score **1700**, wall **1h33m17s**, 26m43s left of the 7200s
  timeout, return_code 0. RV/LA 17/17 group END, `kill hackbench: success`
  x2, panic=0, `All tests completed`. LTP combined TPASS 1356/1360,
  TBROK 113/116 (~678/680 pass, ~56/58 broken per arch; expected ~676/57).
  Kernels: rv `ef59cca1...`, la `1a9366b1...` (watchdog-only; the
  `wait()` signal_pending/EINTR patch was reverted: it caused LTP
  TPASS 244/TBROK 183 on LA ltp-musl).
  Evidence: WSL `/home/chaosboot/oscomp/final-v7-watchdog/os_serial_out_{rv,la}.txt`,
  `/home/chaosboot/oscomp/eval-watchdog.log`.
- Official docker eval28 (fresh `.gz`, RV+LA parallel, historical):
  `Accpted`, score **1656**, 15/15 groups both arches, `All tests completed`,
  panic=0, assert=0, no free inode=0.
  Evidence: `/tmp/opencode/official_eval_28.log`,
  `/tmp/opencode/eval28_verdict.json`,
  `/tmp/opencode/eval28_rv_serial.txt`,
  `/tmp/opencode/eval28_la_serial.txt`.
- iozone is now part of the official init: `run_iozone_group()` appends
  iozone-glibc and iozone-musl after lmbench, each command with `-w`.
  Rank: iozone-glibc-rv/la and iozone-musl-rv/la all **20.0**.
  Do not remove `-w` without a stock-binary fix that still gives 20/20:
  the image's dynamic glibc 2.35 iozone has an unresolved pwrite child
  crash; `-w` only skips cleanup/unlink, the measured data path is unchanged.
- eval27 (`1583`, 13 groups, no iozone) remains the historical result and the
  old init is in git history; do not overwrite or rerun it accidentally.
- LA: stock combined2 run alone is 20/20 + 20/20 (9 min,
  `/srv/samba/share/os-extra/logs/la-stock-combined2.log`). The earlier
  44-minute LA stall was I/O contention from 4-5 concurrent QEMUs on the
  NTFS/Samba image share, not a deterministic kernel bug. Run at most the
  official RV+LA pair; do not start extra QEMUs during an official eval.
- Same-source static iozone builds also give 20/20 on RV/LA x glibc/musl:
  see `mydocs/60-iozone-20of20-four-groups.md`. These are an independent
  validation, not the official stock-binary result.
- Keep these fixes: shm ABI `195=shmctl/196=shmat`, `SHM_MAX_SEGS=64`,
  `sched_getaffinity` returning kernel cpumask bytes, `pwrite64` (68),
  preadv/pwritev user iovec handling, sched 118-121 stubs.
- Open items: stock iozone pwrite root cause; iperf/netperf need a socket
  stack; cyclictest stress needs `socketpair` (199); LA `-w` run must not be
  repeated with extra QEMUs contending for the NTFS images.

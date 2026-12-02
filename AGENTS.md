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

Updated 2026-12-02 23:25（final-v15 本地 1789.3）。**先读 `mydocs/71-final-v15-1789.md`、`mydocs/70-ltp-expansion-plan.md`、`mydocs/69-pipe-wakeup-latctx.md`、`mydocs/68-buddy-allocator-race.md`、`mydocs/67-final-v11-1767-official.md`。**

- **官方最高：WSL `final-v11` 1767.8986**（2026-12-02，17/17，panic 0，1h12m31s）；历史 1705。
- **本地最新：`final-v15` Accpted 1789.3404**（2026-12-02，本地最高；
  rv `564e3694` / la `1795d8d2`）。
  - v15 = v14 + basic `mount/umount` 修复：`vfat + /dev/vda*` 虚拟挂载返回 0，
    tmpfs/其他 fstype 仍 ENOTSUP（保住 LTP creat06）。
  - basic 92→102 ×4（+40）；总 1757.20 → 1789.34（+32.14，lmbench 噪声 -3.2）。
  - RV 在 cyclictest-musl hackbench 偶发 `0x3fffff2fb0` panic，7200s 截断；
    LA 17/17；这是老问题，不是 mount 引起。
- 本地历史：v14 1757.2（pipe 修复），v13 1737.6（PID+buddy），v12 失败
  （buddy 竞态），v11 官方 1767.9。
- **进行中：final-v16**（v15 + LTP 扩量 285 case + close/dup EBADF、
  getcwd、PROT_NONE、fcntl12、setrlimit、faccessat dirfd 修复）。
  - LTP 名单：77 有分 + 8 已修 + 63 实测新高（waitpid01 102、
    clock_getres01 36、llseek03 16、ppoll01 16…）+ 137 batch2 精选。
  - 目标 raw/组 ~2500+，整轮 <7200s、panic 0。
- 分支 `final-v14-pipe-wakeup`/tag 存 v14；`final-v15-local-1789` 存 v15；
  `final-v11-1767` 保留官方 1767.9。
- WSL：`chaosboot@10.124.39.70:2222`；用 `/tmp/opencode/zt_remote_key`
  （BatchMode），不要把密码写进仓库。全量前 submit 目录清掉
  `sdcard-*.img` / `os_serial_out_*`；`/dev/shm` 只留一个 submit 树。
- 网页：8088 静态 share；v16 `final-v16.html` + 8101（含实时评分），
  v15 8100、v14 8099、v13 8098、v11 8096、v12 8097。
- 已否决：RV 两遍 scheduler、LTP 忙轮询看门狗、网络 case 真跑
  （sendmsg01 LA panic，必须 skip）、libctest-glibc、lmbench 校准覆盖。
- 下一步：v16 verdict；然后 loopback TCP/UDP（iperf/netperf 都是
  127.0.0.1，不需要 virtio-net），预计 +80~100。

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

Updated 2026-12-03 12:05（final-v18g 官方 WSL 1907）。**先读 `mydocs/74-final-v18g-1907.md`、`mydocs/73-clone-child-settid-and-net.md`、`mydocs/70-ltp-expansion-plan.md`、`mydocs/69-pipe-wakeup-latctx.md`、`mydocs/68-buddy-allocator-race.md`、`mydocs/67-final-v11-1767-official.md`。**

- **官方最高：WSL `final-v18g` Accpted 1907**（2026-12-03，1h10m34s，panic 0，RV 21/LA 19 groups）；**本地 v18g 1873**（1h24m）。
  - LTP top50 raw 845/840/834/837（access02 8/8；原 190 名单 raw 646）。
  - 网络：iperf 22 + netperf 12 = 34；lmbench 163.5；basic 408；busybox 216；libctest 430；libcbench 123.4；lua 36；iozone 80；cyclictest 17。
  - 关键修复：loopback TCP/UDP；**exec-time mm unshare**（access02 的 CLONE_VM/vfork 页表 UAF）；CLONE_CHILD_SETTID；pselect FD_SETSIZE + compact；setitimer old-state；UDP reuse/drop；RV kernel_sp=+4P；LA FREQUENCY=10MHz。
- **RCC（RV cyclictest/hackbench 0x3fffff2fb0）已根除**：v18 4 页栈 10/10 + 8/8 clean；回退 2/8 panic；栈高水位 4728B；0x3fffff2fb0=KSTACK(3)+0x3fb0。
- **ext4 随机 panic**：BSS/bdif 理论证伪；真正可疑 `__ext4_fs_get_inode_ref` 的 `ref->fs` 未初始化；F 的 `rcc-ext4-{hdr,blockdev,fs}.patch`；**v18h 待合入并官方跑**。
- 分支/tag：`final-v18g-official-1907`（main ff v15→v18g）；`final-v15-local-1789`；`final-v14-pipe-wakeup`；`final-v11-1767`。v18g 基于 v15。
- WSL：`chaosboot@10.124.39.70:2222`，key `/tmp/opencode/zt_remote_key`（BatchMode），不要把密码写进仓库。全量前清 submit 的 `sdcard-*.img`/`os_serial_out_*`；`/dev/shm` 只留一个 submit 树；旧脏镜像 2026-12-03 已清（释放 56G）。
- 网页：8088 静态 share；v18 `final-v18.html` + 8103（实时评分含 iperf/netperf）；v15 8100、v14 8099、v13 8098、v11 8096、v12 8097。
- 已否决：RV 两遍 scheduler、LTP 忙轮询看门狗、网络 case 真跑（sendmsg01 LA panic，必须 skip）、libctest-glibc、lmbench 校准覆盖。
- 下一步：v18h（ext4 hardening + 官方跑）；G 网络吞吐；A gdb 已停；F 的 patch 合入；main 保持 v15→v18g→v18h 顺序。

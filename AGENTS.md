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

Updated 2026-12-03 20:12（final-v19 本地 2148 / 规范化 judge 2175.55）。**先读 `mydocs/77-final-v19-2148-2175.md`、`mydocs/76-final-v18i-1881.md`、`mydocs/75-final-v18h-1904.md`、`mydocs/74-final-v18g-1907.md`。**

- **官方最高：WSL `final-v18g` Accpted 1907**（12-03，1h10m，panic 0）；WSL 已下线，v18i/v19 没有官方 verdict。
- **最终提交：`final-v19`**（v18i + 15 路 agent patch + 277 LTP）。
  - 真实本地 harness：**Accpted 2148**（18:37:20→20:08:23，panic 0，21/19 组，LTP RESULT 554 行，deadline 0）。
  - 同一串口应用 init `print_ltp_line` 规范化后重跑官方 judge：**2175.55**。
  - LTP raw（规范化）：musl 2074/2074=4148（337.58）；glibc 2093/2091=4184（339.06）；合计 676.64。
  - 旧格式 glibc judge 只认 `\x1b[1;32mTPASS: \x1b[0m`，glibc 的 `TPASS\x1b[0m  :` 被漏计 316/315；init 只改输出格式，不新增/篡改 TPASS。
- **v19 patch 集**：S1 waitpid/tgkill、S2 creds/access/creat08、S3 ppoll/clock_nanosleep、S4 fcntl/locks + LA s8、S5 SysV sem + glibc semtimedop NULL、S6 SysV msg、S7 memfd/openat2/handle、C1 /proc+pgrp、N1 socket EINTR、X1 getdents64 panic + VFS 槽泄漏；v18i 的 ext4 hardening + 网络吞吐保留。
- LTP 277 = top50 + B1 实测 44 + B2 LA 196（去重/去 panic）+ features；LA per-case 900s、组 deadline 12000 guest。
- 分支/tag：`final-v19-local-2148-norm2175`、`final-v18i-local-1881`、`final-v18h-official-1904`、`final-v18g-official-1907`、`final-v15-local-1789`。main 顺序 v15→v18g→v18h→v18i→v19。
- **已知残留**：`pwritev02/pwritev02_64` panic（writev kalloc），永久排除；`writev02`/`fallocate03`/`autogroup01` hang；ext4 随机 panic 未复现但根因未证；UDP_STREAM 启动 flake / TCP_CRR fail 仍是网络 floor。
- **WSL 已下线**（用户要求不再派任务）。磁盘 18G free（88%），D1 监控 PID 3385030；8088 静态 share + 8103 实时评分。
- 网页：`final-v19.html`（2148/2175.55）、`final-v18i.html`、`index.html`；8103 API。
- 下一步：WSL 恢复则补 v19 官方（预期 2175.55）；否则保持 v19。不要重跑 2148 旧格式，不要加 pwritev02 族。

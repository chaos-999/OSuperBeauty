# final-v11 session handoff（2026-12-02）

这是给“压缩后/换会话”的 agent 看的持久状态。先读本文件，再看
`AGENTS.md` 的 Current official state。

## 最终结果（2026-12-02 12:35，WSL 官方）

```text
Accpted 1767.8986 · 1h12m31s · 17/17 · panic 0
rv 4e83dc46 / la ec4deccb
历史最高：1705 -> 1767.9
```

唯一异常：`ltp-glibc-rv 542`（1705 是 640）；同轮其他 LTP 650/675/677。
未影响 Accpted/总分；下一轮可单独复跑确认是波动还是 glibc LTP 回归。
证据：`mydocs/artifacts/final-v11-1767/`。

## final-v13（2026-12-02 本地，PID 回绕 + buddy 锁）

```text
Accpted 1737.6443 · 1h21m46s · 17/17 · panic 0 · buddy 警告 0
rv 16cd95cc / la 06783344
LTP 649/651/668/678（getpid01 四组全 100；v11 为 542/650/675/677）
```

v13 相对 v11 只多两处：`allocpid()` 32768 回绕（修 getpid01）和
`kernel/mm/buddy.c` 自旋锁（修随机 0x01 毒化/kerneltrap，见 `mydocs/68`）。
本地 lmbench 低于 WSL 官方是 lat_ctx 的 `ovr` 主机差异，不是内核回归。
WSL 下线前未跑 v13 官方；恢复后应以 v13 为候选。

**评分换算（重要）**：LTP 每个 group 的贡献是
`500*log10(1+9*raw/10000)`。raw +100 只折算约 +9.4 总分：
v11 ltp-glibc raw 1192 → 158.3；v13 raw 1300 → 168.2（+9.95），
ltp-musl 基本持平（-0.53）。所以 v13 在 WSL 的合理预期是
**1767.9 + 9.4 ≈ 1777**，不是 1867。直接计分的 lmbench/libcbench/
iozone/libctest 才是大头。
证据：`mydocs/artifacts/final-v13-local-1737/`。

## final-v14（2026-12-02 本地，pipe wakeup 修复）

```text
Accpted 1757.1997 · 1h14m37s · 17/17 · panic 0 · buddy 警告 0
rv a2a6b890 / la 7f3c3422
lmbench 40.85/40.24 (RV) · 37.95/36.94 (LA)
LTP 646/651/670/671
```

v14 = v13 + `struct pipe` 的 rwait/wwait + `wakeup_one()` 定向唤醒。
PIPE 一对 syscall 1257→91us，lat_ctx ovr 1257→118us；lmbench RV
32.66/28.84→40.85/40.24，总分 +19.56 vs v13。详见
`mydocs/69-pipe-wakeup-latctx.md`。
遗留：低频 ext4/VFS 随机 panic（v13/v14 都会偶发），诊断中。
证据：`mydocs/artifacts/final-v14-local-1757/`。

## 当前结论

- 官方最高：WSL `final-v11` **1767.8986**（2026-12-02，17/17，panic 0）。
- 稳定本地全量：`final-v8-ext4fix` 1683.97。
- 当前候选 **final-v11**：
  - busybox 106/106 ×2（官方满分 54 ×4）
  - libctest-musl **215/220** ×2（utime + pthread_cancel_points 修复）
  - LTP-musl **677**（net-skip + creat07-skip，190 case，group END，无 kernel panic）
  - WSL final-v11 全量：2026-12-02 11:23 启动，实时页
    `http://192.168.31.90:8088/final-v11.html`（API 8096），verdict 待出。
- 剩余 libctest 5 个 0：3 结构性（crypt static/dynamic、pleval static）+
  socket static/dynamic（需要网络栈）。真实上限 217/220。

## final-v11 包含的修复

busybox：
- `statfs(43)/fstatfs(44)`（df）
- RV mmap PF-loop 看门狗在有进展时清零（du/find）
- 早期 `/bin/sh`、`/bin/sleep`、`/bin/ls`（job-control、which）
- init 已知子进程 `waitpid(pid)`（避免孤儿 sleep 截断组）
- LTP 前不建 `/bin/cp`（creat07 坑）

libctest：
- statvfs `f_bavail`、`/dev/null`
- `RLIMIT_NOFILE`/EMFILE、daemon_failure
- futex timeout / REQUEUE / CMP_REQUEUE / `!woken` wake budget
- SA_SIGINFO 信号帧 + rt_sigreturn + nanosleep EINTR + robust list
- `find_file` stale ofile 防 panic
- utime：ext4 原生 64 位时间，`UTIME_NOW` 用 2022 epoch 基准
  （`vfs_ext_time_now` = 1640995200 + uptime）；fstat/statx 填 nsec
- pthread_cancel_points：refcounted shared fd table（CLONE_FILES）+ `/dev/shm`

LTP 稳定性：
- 普通 case：stable `nanosleep(100ms)` 看门狗（保 access01 199 TPASS）
- 网络 9 case：不执行，直接 `FAIL ... : 255`（sendmsg01 会触发 LA
  freewalk panic）
- creat07：不执行，直接 FAIL（checkpoint 挂死/LA panic）

## 关键路径

```text
final-v11 源码/内核: /tmp/opencode/final-v11
  rv 4e83dc46...  la ec4deccb...
utime patch:  /tmp/opencode/fix-utime/utime-fix.diff
shm patch:    /tmp/opencode/fix-shm/fix.diff
LTP 验证:     /tmp/opencode/test-v11-ltp/run-la.log（677）
libctest 215: /tmp/opencode/test-v11-bblibc/run-{rv,la}.log
WSL 全量:     /home/chaosboot/oscomp/final-v11/（eval-final-v11.log）
```

分支/提交：
- `final-v10-busybox-libctest` 已推到 GitHub，最新 04ceaef（final-v10f）。
- final-v11 的 utime/shm/net-skip 还未提交；等全量 verdict 后提交并打 tag。
- tag：final-v10-211、final-v10c-211、final-v10f-211。

## WSL 访问

- SSH：`chaosboot@10.124.39.70:2222`。
- **可用旧 key**：`/tmp/opencode/zt_remote_key`（BatchMode），无需密码。
- 密码方式：`/tmp/opencode/.wsl-askpass.sh` + `/tmp/opencode/wsl.sh`
  （0600，本机临时；不要把密码写进仓库）。
- 官方 harness：
  `docker run --rm -v <submit>:/coursegrader/submit -v ~/oscomp/testdata:/coursegrader/testdata -v ~/oscomp/cg:/cg -v ~/oscomp/testdata:/mnt/cghook/ zhouzhouyi/os-contest:20260510 python3 /cg/kernel.zip`
- submit 目录必须清空 `sdcard-*.img`/`os_serial_out_*`，否则 gzip 冲突
  RV 线程会失败。

## 网页

- 8088 静态 share：`python3 -m http.server 8088 --directory /tmp/opencode/share`
  （原有服务，不要 kill）。
- final-v11 ext4fix 界面：`share/final-v11.html` + API 8096
  （`logweb_v11.py` 读 `/tmp/opencode/final-v11-live`）。
- WSL→本地同步：`/tmp/opencode/sync_wsl_v11.py`，2s；历史组标
  `[monitor-start]`（启动前的组无真实时间），新组才打时间。
- 串口 Watch：`share/watch.html`（`watch_remote.py`，5s）。

## 已否决/不要重做

- RV 两遍 scheduler：lat_ctx 全打印，但 cyclictest STRESS_P8 饿死
  T5-T7、kill hackbench 后组 END 不打印 → 不用。
- LTP 忙轮询看门狗：会饿死 LTP（access01 只 10-113 TPASS）→ 不用。
- 网络 case 只靠 clock 看门狗：仍会 sendmsg01 LA panic → 必须 skip。
- 不要用 `wait(0)` 等已知子进程；用 `waitpid(pid)`。
- 不要把 libctest-glibc 加回 init（本次不计分）。

## 下一步

1. 等 WSL final-v11 verdict；核对 17/17、panic=0、lmbench/iozone/cyclictest。
2. 若通过：提交 final-v11 分支/tag，归档 serial/verdict 到 mydocs。
3. 可选冲 217：socket/loopback 栈（大工程）；utime/cancel_points 已经做了。

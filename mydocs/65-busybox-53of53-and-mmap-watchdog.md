# final-v10: busybox 53/53 + libctest-musl 211/220（2026-12-02）

本文件记录在 `final-v8-ext4fix`（1683 稳定内核）之上的最终候选。
官方最高分仍是 WSL `final-v7-watchdog` 1705；本候选已完成隔离全量验证，
尚待官方 harness 全量复跑。

## 结果（最终树 final-v10，clean build）

```text
RV: busybox 106/106, libctest-musl 211/220, 两组 group END, no panic
LA: busybox 106/106, libctest-musl 211/220, 两组 group END, no panic
```

libctest 剩余 9 个 0 分：

```text
static crypt / dynamic crypt / static pleval   镜像脚本未包含（结构性 3）
pthread_cancel_points (static+dynamic)          shm_open 的 CLONE_FILES 缺口
socket (static+dynamic)                         需要 TCP/UDP loopback
utime (static+dynamic)                          需要 utimensat + 64 位时间
```

预期官方增益（相对 1705）：

```text
busybox:  RV glibc 51 -> 53          +2
libctest: 191 -> 211 每架构         +20 x2 = +40
合计约 +42 -> ~1747（lmbench 波动另计）
```

## busybox 修复

- `statfs(43)` / `fstatfs(44)`：`df`。
- 早期 `/bin/sh`、`/bin/cp`、`/bin/sleep`：job-control 测试
  `sh -c 'sleep 5' & ./busybox kill $!`。
- `/bin/ls`：`which ls`。
- RV `PF loop` 看门狗：glibc malloc 的 mmap→首次写缺页→munmap→再 mmap
  同一地址是合法循环；懒映射成功且 PTE 权限满足时清零 `fault_cnt`。
- init 所有已知子进程等待改为 `waitpid(pid)`：避免 `wait(0)` 先回收
  `sleep 5` 孤儿导致 busybox 组被 `kill_leftovers` 截断。

## libctest-musl 修复

- `statfs.f_bavail` 笔误（空闲 inode 覆盖空闲块）→ `statvfs`。
- `/dev/null` 字符设备 → `stat`。
- `RLIMIT_NOFILE`：`setrlimit/getrlimit` 真正生效，fd 分配按软限制，
  fd 满返回 `EMFILE` → `rlimit_open_files`、`daemon_failure`。
- futex：
  - `FUTEX_WAIT` 相对超时 / `WAIT_BITSET` 绝对超时 → `ETIMEDOUT`；
  - `FUTEX_REQUEUE` / `FUTEX_CMP_REQUEUE`（musl condvar 链式唤醒）；
  - `FUTEX_WAKE` 不再把已 `woken` 的 waiter 计入 `nr_wake`。
- 信号：
  - 真正 Linux `SA_SIGINFO` rt_sigframe（siginfo + ucontext）；
  - `rt_sigreturn` 回读用户 ucontext（pc、寄存器、sigmask）；
  - `nanosleep/clock_nanosleep` 对 pending signal 返回 `EINTR`。
- `get_robust_list` + 线程退出 robust-list 遍历（`FUTEX_OWNER_DIED`）。
- `find_file()`：跳过 UNUSED/ZOMBIE、持 `p->lock`、`filevalid()` 校验，
  消除 stale `ofile[]` 导致的 kerneltrap。

## 证据

```text
/tmp/opencode/test-final-v10-bblibc/run-{rv,la}.log
/tmp/opencode/test-final-v10-bblibc/report.out
/tmp/opencode/final-v10/kernel-rv  69eb3bc3...
/tmp/opencode/final-v10/kernel-la  f992625b...
```

## RV 两遍 scheduler A/B（已否决，不进全量）

同机 A/B（`/tmp/opencode/test-v10-rvsched-all`）结果：

```text
lat_pipe 2283us
lat_ctx 2/4/8/16/24/32/64/96 全部打印
busybox 106/106
libctest 211/220（与 final-v10 一致，无回归）
```

但 cyclictest 出现回归：

```text
STRESS_P8: T5/T6/T7 C:0（完全没跑）
kill hackbench: success 之后
#### OS COMP TEST GROUP END cyclictest-glibc #### 没有打印
脚本卡住，1500s 超时
```

两遍 scheduler 缺少 split scheduler 的 fresh/RT 保护，hackbench 400 进程下
会饿死 RT 线程和 shell。lmbench 的 4–6 分不值得冒全量超时风险，
因此全量继续使用 `final-v10`（split fresh/RT/CFS scheduler）。

证据：`/tmp/opencode/test-v10-rvsched-all/run-rv.log`。

## 全量超时修复（final-v10c）

第一次全量 1249 分：QEMU 7200s 超时，`console_log` 显示 RV/LA 都停在
`RUN LTP CASE creat07`。creat07 的 checkpoint 卡住后，LTP runner 的
`nanosleep` 看门狗也不返回（ct7 单测在 init 第 80 次 `sleep(1)` 偶发卡住）。

修复：

- LTP 每 case 看门狗改为 **`uptime()` 忙轮询**（75s），不依赖 sleep 唤醒；
- LTP 前不再创建 `/bin/cp`（保留 `/bin/sh`、`/bin/sleep`、`/bin/ls`）。

验证：

```text
LTP-musl LA 完整组：190 case，group END，creat07 FAIL[255] 1 秒退出，
                    组耗时 273s，no panic
RV busybox 106/106 + libctest 211/220，no panic
```

内核：rv 472e6d70... / la 54d3f29b...

## LTP 看门狗最终修复（final-v10f）

- 普通 LTP case：stable `nanosleep(100ms)`，保证 access01 等不丢 TPASS；
- 网络 case（sendmsg01 等 9 个）：`clock_gettime` + `sched_yield`，5s 上限，
  避免 nanosleep 丢唤醒挂死（本来就是 0 分）；
- `creat07`：跳过并记 FAIL[255]，避免 LA freewalk panic；
- 本地完整 LTP-musl LA：190 case、group END、**score 677**、no panic。

内核：rv 9ceaa374... / la 3ef4d8ec...

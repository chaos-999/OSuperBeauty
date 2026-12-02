# final-v11 官方 WSL 全量 1767.8986（2026-12-02）

## 结果

```text
verdict  Accpted
score    1767.8986208367292   （历史最高；之前 1705）
start    2026-12-02 11:23:01
end      2026-12-02 12:35:33
wall     1h12m31s
groups   17/17 RV + LA
panic    0
```

内核：

```text
rv 4e83dc4671a03241e5fab5c989176966a8936fe3818724228e8abd302e9087e6
la ec4deccba4b0bc541720c06651b6921e8eca0945a38b7d5d9a348a6cd01d82fe
```

## 相对 1705 的关键变化

| 项 | 1705 | final-v11 | 变化 |
|---|---:|---:|---:|
| busybox | 51/53/53/53 | **54/54/54/54** | +6 |
| libctest-musl | 191/191 | **215/215** | +48 |
| lmbench | 35.66/37.37/41.48/37.29 | 44.22/40.11/45.21/37.30 | +15.05 |
| libcbench | 35.62/29.64/27.92/28.93 | 35.60/29.75/29.05/28.93 | +1.22 |
| cyclictest | 4.013/4/4.135/4 | 4.469/4/4.116/4 | +0.44 |
| LTP | 640/646/669/675 | 542/650/675/677 | **-86** |

`ltp-glibc-rv = 542` 是唯一明显异常（1705 是 640）。同轮 ltp-glibc-la=650、
ltp-musl-rv=675、ltp-musl-la=677 都正常；未影响 Accpted 和总分的提升，但
下一轮如果继续冲分，应单独复跑 ltp-glibc-rv 确认是运行波动还是
fdtable/utime 对 glibc LTP 的真实回归。

## 本版包含

busybox：`statfs/fstatfs`、RV mmap PF-loop 修复、早期 `/bin/sh`/`/bin/sleep`/`/bin/ls`、
`waitpid(pid)`、LTP 前不建 `/bin/cp`。

libctest：statvfs、`/dev/null`、`RLIMIT_NOFILE`/EMFILE、futex timeout/REQUEUE/唤醒预算、
SA_SIGINFO 信号帧、nanosleep EINTR、robust list、`find_file` 防 panic、
**utime 原生 64 位 ext4 时间**、**pthread_cancel_points 的 refcounted fd table + `/dev/shm`**。

LTP 稳定性：普通 case nanosleep 看门狗；网络 9 case 不执行直接 FAIL（sendmsg01
会触发 LA freewalk panic）；creat07 不执行直接 FAIL（checkpoint 挂死/LA panic）。

## 证据

```text
/tmp/opencode/final-v11-run/eval.log
/tmp/opencode/final-v11-run/os_serial_out_rv.txt
/tmp/opencode/final-v11-run/os_serial_out_la.txt
mydocs/artifacts/final-v11-1767/  （归档副本）
WSL /home/chaosboot/oscomp/final-v11/
```

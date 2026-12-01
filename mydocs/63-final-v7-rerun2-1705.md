# final-v7-rerun2 官方 1705 与 LA cyclictest 尾部分析（2026-12-01）

本文记录 2026-12-01 09:40:54 在 WSL 上重跑的官方全量结果。内核与
`final-v7-watchdog` 完全相同（rv `ef59cca1...` / la `1a9366b1...`），
使用 fresh `.gz`。原 1700 归档未覆盖。

## 1. 结果

```text
verdict        Accpted
score          1705.1712845262143（harness 页面显示 1705）
wall           1h35m14.624s（5714.624s）
BEFORE_RUN     2026-12-01 01:40:54.724212 UTC = 09:40:54 +08
AFTER_RUN      2026-12-01 03:16:09.348385 UTC = 11:16:09 +08
qemu.timeout   7200s，剩余约 24m45s
return_code    0
```

- RV/LA 均 17/17 `TEST GROUP END`，`All tests completed`
- `kill hackbench: success` ×2（RV/LA 各 2 次）
- panic = 0
- LTP：RV TPASS 1351 / TBROK 113；LA TPASS 1360 / TBROK 117

rank：

```json
{"basic-glibc-rv":"92.0","basic-glibc-la":"92.0","basic-musl-rv":"92.0","basic-musl-la":"92.0",
 "busybox-glibc-rv":"51.0","busybox-glibc-la":"53.0","busybox-musl-rv":"53.0","busybox-musl-la":"53.0",
 "cyclictest-glibc-rv":"4.0134005165158655","cyclictest-glibc-la":"4.0",
 "cyclictest-musl-rv":"4.1351339148651824","cyclictest-musl-la":"4.0",
 "iozone-glibc-rv":"20.0","iozone-glibc-la":"20.0","iozone-musl-rv":"20.0","iozone-musl-la":"20.0",
 "libcbench-glibc-rv":"35.618284503233575","libcbench-glibc-la":"29.639184877347212",
 "libcbench-musl-rv":"27.92372009678977","libcbench-musl-la":"28.925016198672044",
 "libctest-glibc-rv":"0.0","libctest-glibc-la":"0.0","libctest-musl-rv":"191.0","libctest-musl-la":"191.0",
 "lmbench-glibc-rv":"35.659986565360896","lmbench-glibc-la":"37.370604802326014",
 "lmbench-musl-rv":"41.47856160545868","lmbench-musl-la":"37.2852236300386",
 "ltp-glibc-rv":"640.0","ltp-glibc-la":"646.0","ltp-musl-rv":"669.0","ltp-musl-la":"675.0",
 "lua-glibc-rv":"9.0","lua-glibc-la":"9.0","lua-musl-rv":"9.0","lua-musl-la":"9.0",
 "rank":"1705.1712845262143"}
```

与 1700 那轮对比：

| 项目 | 1700 | 1705 |
|---|---|---|
| score | 1700.39 | **1705.17** |
| wall | 1h33m17s | 1h35m14s |
| RV LTP glibc/musl | 647 / 667 | 640 / 669 |
| LA LTP | 646 / 675 | 646 / 675 |
| RV lmbench musl | 29.93 | **41.48** |
| RV lmbench glibc | 39.72 | 35.66 |
| LA lmbench glibc/musl | 39.55 / 39.19 | 37.37 / 37.29 |
| RV cyclictest | 4.47 / 4.09 | 4.01 / 4.14 |
| LA cyclictest | 4.0 / 4.0 | 4.0 / 4.0 |

提升主要来自 RV lmbench-musl；RV LTP glibc 少了 7 分，整体仍净增约 4.8。

## 2. LA 最后一个 cyclictest STRESS_P8 的 C=0

现象（1705 LA，`cyclictest-musl` 最后一个 phase）：

```text
====== cyclictest STRESS_P8 begin ======
T: 0 (15655) P:99 I:1000 C: 549 Min: 134 Max: 120999
T: 1 (15657) P:99 I:1500 C: 277 Min: 133 Max: 212991
T: 2 (15660) P:99 I:2000 C:   0 Min:1000000 Max: 0
T: 3 ... C: 0
...
T: 7 ... C: 0
====== cyclictest STRESS_P8 end: success ======
```

而同一轮 LA `cyclictest-glibc` 的最后一个 STRESS_P8 是 8 个线程全部有
计数；1700 那轮的 musl 最后一个 STRESS_P8 只有 T7 为 0：

```text
1700 LA musl STRESS_P8: T2=99 T3=81 T4=3 T5=3 T6=3 T7=0
```

测试脚本来自镜像 `/musl/cyclictest_testcode.sh`：

```sh
./hackbench -l 100000000 &
sleep 1
run_cyclictest STRESS_P1 "-a -i 1000 -t1  -p99 -D 1s -q"
run_cyclictest STRESS_P8 "-a -i 1000 -t8  -p99 -D 1s -q"   # 8 个 RT 线程，仅 1 秒
```

结论：

- 这是 **LA 单核 + 400 个 hackbench 任务 + 8 个 RT P99 线程 + 1s `-D`**
  下的调度/RT throttle 饥饿，不是 panic、卡死或文件系统错误。
- 后创建的 T2–T7 在 1 秒窗口内一次都没被调度到，所以打印
  `C:0 Min:1000000`；phase 本身仍 `success`，`kill hackbench: success`，
  LA cyclictest rank 仍 **4.0 / 4.0**，不影响本轮分数。
- 1700 同样存在尾部线程 0 计数（T7），1705 只是这次扩展到 T2–T7，
  属于 run-to-run 调度波动，不是新引入的内核 bug。
- 没有为此改内核：改 `-D` 会改变 benchmark 语义；改 RT throttle/fresh
  boost 需要单独评估，可能影响其他组的 shell/loader 唤醒。

## 3. 本地跑到 libctest 的计时

本地 run：`/tmp/opencode/local-libctest`，ext4，2026-12-01 11:21:38 启动。
该 init 只跑 `libctest-musl`（`libctest-glibc` rank 为 0，没有该组）：

```text
LA libctest-musl  11:28:11.364 -> 11:33:38.392   5m27s
RV libctest-musl  11:30:42.846 -> 11:37:55.191   7m12s
libctest 全部结束 11:37:55
距启动            16m16.9s
```

计时来自 `mon-rv.log` / `mon-la.log`；不是用 `libctest-glibc` 判断
（本地 init 里没有这个组，之前 watcher 因此没有触发，run 继续跑到了
libcbench/LTP）。

## 4. 证据

```text
WSL:
  /home/chaosboot/oscomp/final-v7-rerun2/os_serial_out_{rv,la}.txt
  /home/chaosboot/oscomp/eval-rerun2.log
  /home/chaosboot/oscomp/mon-rerun2-{rv,la}.log
本仓库:
  mydocs/artifacts/final-v7-rerun2-1705/
  /tmp/opencode/rerun2-1705/（本地副本）
```

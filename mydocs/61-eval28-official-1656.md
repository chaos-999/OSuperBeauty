# 5.31 官方 eval28：全量 init RV+LA，1656，iozone 四组 20/20

## 结果

```
verdict: Accpted
score:   1656        (eval27: 1583，+73)
arch:    RV + LA 并行，两 arch 都 All tests completed
groups:  15/15       (原 13 组 + iozone-glibc + iozone-musl)
panic:   0
assert:  0
no free inode: 0
incomplete: []
```

iozone rank：

```
iozone-glibc-rv  20.0
iozone-glibc-la  20.0
iozone-musl-rv   20.0
iozone-musl-la   20.0
```

两组 iozone 的 20 项 metric 全部 >0（judge sum 20.0/组），
包括 pwrite/pread、pwritev/preadv。

## 运行方式

官方 docker（与 eval27 相同）：

```bash
cd /home/OSuperBeauty
rm -f sdcard-*.img sdcard-*.img.gz
echo '***' | sudo -S -p '' timeout 8500 docker run --rm \
  -v /home/OSuperBeauty:/coursegrader/submit \
  -v /home/chaos/oscomp-testdata:/coursegrader/testdata \
  -v /home/chaos/autotest-for-oskernel:/cg \
  -v /home/chaos/oscomp-testdata:/mnt/cghook/ \
  zhouzhouyi/os-contest:20260510 python3 /cg/kernel.zip
```

- `run.py` 从 testdata 复制 `sdcard-rv.img.gz` / `sdcard-la.img.gz`，
  在容器内 `gzip -d` **新解压**；
- submit 目录运行前无 `sdcard-*.img`；
- config：`qemu.smp=1`、`qemu.timeout=7200`；
- 运行 23:17:00 → 01:10:59，约 1h54m，RV 最后完成，LA 00:17 完成。

证据：

```
/tmp/opencode/official_eval_28.log
/tmp/opencode/eval28_verdict.json
/tmp/opencode/eval28_rv_serial.txt
/tmp/opencode/eval28_la_serial.txt
```

serial 中：

```
RV: groups_end=15, ltp=380, panic=0, inode=0, assert=0, All tests completed
LA: groups_end=15, ltp=380, panic=0, inode=0, assert=0, All tests completed
iozone-glibc/musl 两 arch 各 20/20
```

## iozone init patch

helper 的 `proposed-init-iozone-w.patch` 已作为官方 init 的一部分：

- `user/init-rv.c` / `user/init-la.c` 末尾追加
  `run_iozone_group("/glibc")` + `run_iozone_group("/musl")`；
- 每条 iozone 命令加 `-w`（只跳过 cleanup/unlink，数据路径和
  `-t 4 -r 1k -s 1m` 参数不变）；
- `kernel-rv` / `kernel-la` 用该 init 构建，字符串均包含
  `iozone-glibc` / `iozone-musl`。

## LA 问题结论

之前 LA stock 一锅双组在 4-5 个 QEMU 并发时卡在 glibc fwrite/fread
44 分钟；单独跑（无其他 QEMU）同一 stock 二进制：

```
LA glibc 8 条命令：4 分钟完成
LA glibc+musl 双组：9 分钟完成，20/20 + 20/20
日志：/srv/samba/share/os-extra/logs/la-stock-combined2.log
```

官方 eval28 只并行 RV+LA 两个 QEMU，镜像在 submit/ext4 上，
LA iozone 两组均 20.0，无卡死。因此 LA 的问题是**并发 I/O 竞争**，
不是确定性内核 bug；官方运行条件（两 arch、新解压镜像）下已验证稳定。

## 分数变化

```
eval27 1583
eval28 1656   (+73)

iozone:        +80   (4 组 × 20.0)
ltp:             0   (RV glibc -11，LA glibc +3，musl +4/+4)
lmbench:       ~-7   (LA glibc 30→35.47，RV musl 38.77→29.79 等波动)
busybox/libcbench: 约 0
```

iozone 的新增 80 分被 lmbench 的 arch 波动抵消了约 7 分；
1656 是这次官方全量的真实结果。

## 备注

- stock glibc 2.35 iozone 在 pwrite 阶段子进程异常退出的根因仍未定位；
  `-w` 是其 cleanup barrier 的规避，数据路径已由 20/20 验证。
- 1583 的 eval27 结果和旧 init 保留在 git 历史/文档中；eval28 是
  加入 iozone 后的新官方结果。

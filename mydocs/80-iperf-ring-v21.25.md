# v21.25：iperf 1MB socket ring（本地 2666.75）

## 改动

`include/net/socket.h`：`SOCKBUF_SIZE` 262144 → 1048576（1MB）。仅此一处；内核其他代码不动。
代价：`sb_data[SOCKBUF_N=40][1MB]` 静态 BSS 40MB；QEMU 1GB 内存下仍通过全部 23 组。

## A/B（同机、同镜像、只改这个宏）

| 指标 | RV 256K | RV 1M | LA 256K | LA 1M |
|---|---:|---:|---:|---:|
| BASIC_TCP | 1034 | **1290** | 1085 | **1178** |
| PARALLEL_TCP | 1147 | **1372（跨线）** | 1075 | **1147** |
| REVERSE_TCP | 3195 | **4731** | 4372 | **7475** |
| 每 lib 组得分 | 8.630 | **9.015** | 8.771 | **8.953** |

四组（glibc/musl × rv/la）合计 +1.13；实测全量 iperf 组 34.24 → **35.60（+1.36）**。

## 全量官方（2026-12-08 13:22–14:01）

- wall 2373s，rc=0，23 组，panic/kerneltrap/deadline=0，双串口 all_done。
- 本地 Accpted **2666.75**（gate GO；harness score 2666，rank total 2666.7549）。
- 分组：iperf 35.60、lmbench 198.01、iozone 153.22、netperf 36.00、cyclictest 23.24、libcbench 126.68；basic/busybox/libctest/lua/LTP 满分。

## 结论

- 新的本地最好（原 v21.20 = 2662.70；v21.23 = 2659.08）。
- 平台投影约 2646–2650（仍不到 2660，宿主/低负载窗口仍是主因）。
- 证据：`/tmp/opencode/final-v2125ipers-run/`、`/tmp/opencode/iperf-{A,B}-{rv,la}.log`。

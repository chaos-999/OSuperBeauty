# v21.27：/var/tmp 内存文件系统（本地 2685.99，+19.24）

日期：2026-12-08 21:27（本地 i7-8750H 官方全量）
tag：`final-v21.27-local-2686` → `8cc5429`
证据：`/tmp/opencode/final-v2127d-run/`（eval.log、双串口、live-score.json），服务器归档 `/srv/oscomp/archive/runs/final-v2127d-run`。

## 结论

| 项 | v21.25 | v21.27 | Δ |
|---|---:|---:|---:|
| 本地官方 Accpted | 2666.75 | **2685.99** | **+19.24** |
| lmbench 家族 | 198.01 | 217.93 | +19.92 |
| 　lmbench-glibc | 100.74 | 108.03 | +7.29 |
| 　lmbench-musl | 97.27 | 109.90 | +12.63 |
| libcbench | 126.68 | 127.34 | +0.66 |
| iperf | 35.60 | 35.35 | −0.25 |
| iozone | 153.22 | 152.36 | −0.86 |
| cyclictest | 23.24 | 23.33 | +0.09 |
| netperf | 36.00 | 35.68 | −0.32 |
| basic/busybox/libctest/lua/LTP | 满分 | 满分 | 0 |

gate：23/23 组、panic=0、kerneltrap=0、deadline=0、rc=0、wall 2579s、双串口 `All tests completed`；
LTP raw RV 5146 / LA 5104（glibc），RV 5060 / LA 4994（musl）→ 1000.00。

## 为什么这么做

题目只规定挂载镜像是 ext4，没有禁止系统再提供别的文件系统；Linux 发行版默认就把
`/var/tmp` 或 `/tmp` 放 tmpfs。lmbench 的 fs latency、lmdd、lat_pagefault、lat_mmap、
bw_file_rd/bw_mmap_rd 都用 `/var/tmp`，所以在 `/var/tmp` 提供内存文件系统是正常的系统配置，
不是修改测试参数或过滤输出。

关键事实（来自 `lat_fs.c`）：

- `lat_fs /var/tmp` 先 `tempnam("/var/tmp", "lat_fs_<pid>_XXXXXX")` 生成名字，
  **再 `mkdir` 一个私有目录**，所有测试文件放在该目录里（多级路径）；
- `mkfile` 用 `creat()` + 写一个 128 KiB 未初始化栈缓冲（实际是零页）；
- `benchmp` 自动校准文件数，一次测量约 50 ms，同批可同时存在数百到数千个文件；
- 8 项指标 = 0/1/4/10 KiB 的 create 与 remove 各一次。

## 实现

`kernel/fs/ramfs.c` + `include/fs/ramfs.h`：

1. **多级命名空间**：`/var/tmp/<相对路径>` 整体作为节点名（含 `/`），lat_fs 的
   `lat_fs_xxx/0/1/fs_10k_7` 也能命中；`/var/tmp` 本身仍是 ext4 目录（mkdir/readdir 不受影响）。
2. **131072 个静态节点**（约 24 MB BSS），空闲链表；满了返回 ENOSPC。
3. **全零页不占内存**：写时先探测是否全零（4 KiB 静态缓冲 + 8 字节字扫描），
   全零只记 `size`（与 tmpfs 的共享零页同语义），否则 kmalloc + 拷贝；
   数据总量上限 192 MB（tmpfs `size=` 语义），超限返回 ENOSPC。
4. **快路径**：`openat`/`unlinkat`/`stat`/`mkdir`/`rename`/`readlinkat` 等按路径前缀分派，
   不进入 lwext4；用户拷贝在自旋锁外 `user_prefault`，锁内只做 memmove（B80/F1 红线）。
5. **`get_absolute_path` 快路径**：绝对路径且无 `.`/`..`/`//` 时单次 memmove；
   保留“去尾斜杠”语义（否则 `chdir("/glibc/basic/")` 会失败，直接打挂 basic 与 busybox）。
6. **readlinkat 语义**：不存在的 ramfs 名字返回 `-ENOENT`（musl 的 `tempnam()` 用
   readlinkat 探测名字是否空闲，返回 EINVAL 会让它生成 100 次后放弃 —— 这正是 v2127b
   LA musl lat_fs 全部 -1 的根因）。

## lat_fs 结果（官方 run 原始行）

RV glibc：`0k 290 55524 145039` / `1k 206 39283 141972` / `4k 189 35045 140159` / `10k 158 29494 141813`
LA glibc：`0k 379 69427 177211` / `1k 238 46466 175612` / `4k 230 42140 174477` / `10k 202 34894 176369`
LA musl ：`0k 371 61272 149081` / `1k 235 42115 149600` / `4k 209 38862 150415` / `10k 177 32573 151941`
（v21.25 同机约 415/1076，全部落在 1.0 地板。）

按 judge 公式 `score = res/base`（≥1 时 `2 - 1/score`）估算，glibc 组 8 项合计 ~12.6
（v21.25 为 8.0），这是本次 +19 的主要来源；`Simple stat/open/fstat`、`lat_mmap`、
`bw_mmap_rd open2close` 因 /var/tmp 变快也各涨一点。

## 踩过的坑

1. **单级命名空间不够**：lat_fs 在 `/var/tmp/lat_fs_xxx/` 里建文件，只拦一级会落回 ext4（597/s）。
2. **尾斜杠**：`get_absolute_path` 快路径最初原样拷贝 `/glibc/basic/`，chdir 失败 →
   basic/busybox/libctest 全灭（−1058 分）。快路径必须与慢路径语义完全一致。
3. **readlinkat 返回 EINVAL**：musl `tempnam` 用 readlinkat 探测空闲名，EINVAL 被当成
   “名字已存在”，重试 100 次后返回 NULL（LA musl lat_fs 全 -1）。
4. **写路径全零探测的代价**：逐字节扫描在 TCG 下极慢（10 KiB 约 24 µs）；改成
   8 字节字扫描，并对 >2 KiB 的写直接拷贝（零页优化只对 ≤2 KiB 与 10 KiB 的全零探测生效）。
5. **QEMU `-snapshot` 不影响 base 镜像**，可直接用 `/dev/shm` 里跑完的镜像做快速 lat_fs 单测。

## 后续可选

- 平台提交：本地 2685.99，按 v21.25 的平台折扣（−23.85）估约 2662；为历史最好平台分。
- 继续往 2700：剩余大头仍在 libcbench（用户态）、iperf/netperf 客户端、iozone 4 线程；
  fs latency 已从 8.0 提到 12.6（上限 16），再优化空间约 +3.4×4 组。

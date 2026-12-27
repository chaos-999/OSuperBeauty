# 公开仓库可学机制吸收记录（2026-12-27）

来源：`/tmp/opencode/learn1` / `/tmp/opencode/learn-final.patch`，基于 `534d9d5`。

## 已吸收并验证

1. Ouro #129 / #94 调度与定时器语义：LA RT `clock_nanosleep` 截止提前唤醒、尾部自旋、RT 用户窗口跳过 CFS 预留。
   - LA 探针：cyclictest `STRESS_P1` Max 122us→37us，`STRESS_P8` Max 114-135us→40-47us，`kill hackbench: success`。
   - 证据：`/tmp/opencode/cycprobe-allfix-la-run.log`
2. Gensokyo Phase35 / Spin 只读文件页共享：RAMFS 只读 `MAP_SHARED` 直接文件页 PTE 映射，增长时旧缓冲退役。
   - `bw_mmap_rd open2close`：LA 1192→1629 MB/s（+36.7%），RV 843→1609 MB/s（+90.9%）。
   - 证据：`/tmp/opencode/bwprobe-direct-la-run.log`、`bwprobe-directrv-rv-run.log`、`bwprobe-baserv-rv-run.log`
3. Gensokyo `FilePageBacking::Cow` 零拷贝 read：页对齐 RAMFS read 以 COW 文件页替换目标页，写/截断退役旧缓冲。
   - `bw_file_rd open2close`：LA glibc 1480→1721 MB/s、musl 1417→1728 MB/s；RV 972→1783 MB/s。
   - 证据：`/tmp/opencode/fwprobe-readzc2-la-run.log`、`fwprobe-readzc-rv-run.log`、`fwprobe-base-la-run.log`

## 全量 gate（l3full）

- `TOTAL 2794.3301`（PERF `700.3301`，固定项 `2094.0000`，LTP raw `20193`）
- `panic/kerneltrap/deadline = 0`，42 组齐全，`rc=0`，`wall=2059s`
- 证据：`/tmp/opencode/final-l3full-run/eval.log`、`/tmp/opencode/learn3-build.log`、`/tmp/opencode/learn-final.patch`

## 已有机制核对

- pipe fast path/zero-copy：`kernel/fs/pipe.c`（a13 one-shot、zc 读写）
- socket 发送/接收 COW 零拷贝：`kernel/net/socket.c:1149,1288,1727`，`UDPQ_N=384`、`UDPQ_DATA=32768`
- VFS_ext 1KiB page cache/iozone 快路径：`kernel/fs/VFS_ext.c` B68

## 追加批次：Spin R65 轻量管道小包路径

- `kernel/fs/pipe.c`：1 字节 pipe 读写走 `uvm_quick_userptr` 直接访问用户字节，绕过 copyin/copyout 通用函数。
- A/B（LA）：`Pipe latency` glibc 4.3321→4.1482us（-4.2%），musl 4.3622→4.1780us（-4.2%）；RV 实测 4.0048/4.1167us。
- LTP pipe 13 项 ×2 lib LA：全部 `st=0 tf=0`（`pipe01/02/03/04/05/08/09/10/11/14/pipe2_01/pipe2_04/splice03`）。
- 证据：`/tmp/opencode/latfsprobe-pbase-la-run.log`、`latfsprobe-pfix-la-run.log`、`latfsprobe-pfixrv-rv-run.log`、`/tmp/opencode/ltpprobe-l4p-la-run.log`、`/tmp/opencode/learn4-pipe.patch`

## 剩余公开仓库机制逐项核对（已在主仓 / 已合成验证）

- Spin R64/R65 RAMFS 对象池/前缀缓存：`kernel/fs/ramfs.c` 静态 131072 节点池 + 16384 桶 + 目录前缀缓存/SWAR 名比较；全量 l3full `fs` 相关无回归。
- Spin R64 1 KiB 文件页缓存：`kernel/fs/VFS_ext.c` B68 1 KiB 线性读写/页缓存；l3full iozone 158.87。
- Spin R65 轻量管道切换：本记录追加批次（`kernel/fs/pipe.c` 1 字节快速路径，LA 4.33→4.15us / RV 4.23→4.00us，LTP pipe 13×2×2 arch st=0）。
- Ouro #129 管道/环回少拷贝与批量：`kernel/fs/pipe.c` zc/ring fast path、`kernel/net/socket.c:1149,1288,1727` 发送/接收 COW 零拷贝、`UDPQ_N=384/UDPQ_DATA=32768`；`kernel/mm/vm.c` 64 页批量匿名映射/回收。
- Ouro #129 密集 fd 就绪分组：`kernel/syscall/sysproc.c` `pselect_check_run/pselect_trivial` 连续位 run 分组（当前实现已是该机制）。

## 目标 A/B 证据（main 7939bbb 单机制开关）

- RAMFS 对象池/前缀缓存（`lat_fs`，LA）：主树 vs 强制关闭 fast parse：glibc create 0k/1k/4k/10k = 642432/387981/371916/353383 vs 289610/224244/218840/212732 files/s；remove 1539674/1539129/1539129/1539993 vs 681487/682983/683066/682188（约 2.2-2.7×）；musl create 587883/364914/356808/339946 vs 239806/192294/190075/185192，remove 1346891/1347340/1346854/1347826 vs 500716/500806/500716/500716。证据：`/tmp/opencode/latfsprobe-vbase-la-run.log`、`latfsprobe-vnoobj-la-run.log`。
- 密集 fd 就绪分组（`lat_select -n 100 -P 1 file`，LA 探针）：主树 vs 强制关闭 `pselect_check_run`：9.4281/9.9243us vs 77.9718/78.5493us（约 8×）。证据：`/tmp/opencode/a132lm-selbase-la-run.log`、`a132lm-selno-la-run.log`。
- iozone 1KiB page cache（`iozone -t4 -i6 -i7 -r1k -s1m`，LA）：B68 8 槽 vs 1 槽：fwriters 254752/390930 vs 156492/201104 kB/s；freaders 415847/63177 vs 336711/61799 kB/s。证据：`/tmp/opencode/a151p-iozbase-la-run.log`、`a151p-iozno-la-run.log`。
- loopback socket 发送端 COW 零拷贝（iperf3 parallel TCP，LA）：开启 vs 关闭 send zc：15.4 Gbits/sec vs 5.51 Gbits/sec。证据：`/tmp/opencode/a150-netbase-la-run.log`、`a150-netno-la-run.log`。

## 最终全量 gate（main HEAD code 7939bbb，tag l3final）

- `TOTAL 2794.3462`（PERF `700.3462`，固定项 `2094.0000`，LTP raw `20193`）
- `panic/kerneltrap/LTP GROUP DEADLINE = 0`，42 组齐全，`rc=0`，`wall=2025s`
- 证据：`/tmp/opencode/final-l3final-run/eval.log`、`os_serial_out_{rv,la}.txt`

## 移植到正确基线后的最终全量 gate（opt7 = 37c9d1e + opt6 + 三项新改动）

- tag `opt7full`：`TOTAL 2795.5711`（PERF `701.5711`，固定项 `2094.0000`，LTP raw `20207`）
- `panic/kerneltrap/LTP GROUP DEADLINE = 0`，42 组齐全，`rc=0`，`wall=2074s`
- 对比 opt6 基线 `2795.5477` 净增 `+0.0234`；证据：`/tmp/opencode/final-opt7full-run/eval.log`

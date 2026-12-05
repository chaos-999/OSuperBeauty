# v21.11 本地官方 2552.19（2026-12-06）

## 结论

| 版本 | 分数 | wall | 说明 |
|---|---|---|---|
| v21.8 | 2535.16 | 5481s | LTP 995.76（musl 127 拖累）、netperf LA 6.74 |
| v21.10 | 2545.01 | 4562s | 写穿透 + LA uvm 补丁：LTP 1000、netperf 23.76 |
| **v21.11** | **2552.19** | **4342s** | + path→inode 缓存、干净宿主 |

- tag `final-v21.11-local-2552` → 源码 commit `7be2f39`；main `b6e7b01` 已推 GitHub + GitLab。
- Gate：Accpted / 23 组 / panic=kerneltrap=deadline=0 / rc=0 / wall 4342s < 7200s。
- 证据：`/tmp/opencode/final-v21.11-run/`（eval.log 3.5MB、双串口、gate-v21.11.txt）。

## 三个变更

### 1. 写穿透（`kernel/fs/lwext4/ext4.c`）

删掉 `ext4_mount()` 里的 mount 级 `ext4_block_cache_write_back(bd, 1)`。

根因：B82 让整个 mount 的 bcache 常驻脏块，LTP-musl 在
`/musl/ltp/testcases/bin` 大量建删文件后把该目录 htree（inode 264）写坏
（块双重引用 / 坏 max-hash / 未引用块），后续 28 个 case 用相对路径
`execve` 失败 → 子进程 exit 127、输出为空。

| 指标 | 修复前 | 修复后 |
|---|---|---|
| e2fsck htree 错误 | 15 行（inode 264） | 0 |
| RV LTP-musl raw | 4787 | 5064 |
| LTP 折算 | 995.76 | 1000.00 |

b68 的 per-inode 64 KiB VFS 写缓存保留，iozone 同条件无回归。

### 2. LA uvm 空洞跳过（`kernel/mm/vm.c`）

`uvm_hole_end()` 在 2 MB 对齐处检查 3/2/1 级 PTE，整段跳过空子树；
`uvmcopy` 的 COW 写保护由逐页 `invtlb` 改为每次 fork 一次。

LA 静态 ELF 链接在 0x1_2000_0000，`p->sz≈4.5 GB`，原实现每次 fork/exit/exec
线性空走 1.13M 个不存在的 4 KB 页。

| 指标 | 修复前 | 修复后 |
|---|---|---|
| LA fork+exit | 226 089 µs | 3 351 µs |
| LA fork+execve | 221 182 µs | 4 220 µs |
| LA `Pagefaults` 测量 | −0.78 µs（判 0 分） | +1.62 µs（2.00 分） |
| wall | 5481 s | 4342 s |

### 3. path→inode 缓存（`kernel/fs/VFS_ext.c`）

`stat/lstat` 与 B89 open 快路径改为走 32 项表：

- 只缓存 name→(ino, inode-table block/offset)；inode 本体每次从块缓存重读，
  所以 size/mtime/ctime 与 b68 脏窗口天然一致；
- 全局 generation 计数器在 create/unlink/rename/link/mkdir/mknod/symlink/
  mount/umount 与 `O_CREAT|O_TRUNC` open 时整体失效；
- lookup 前取 gen，插入时 gen 已变则条目永不命中（避免“查完才被改”的陈旧插入）；
- 相对路径一律不缓存（依赖 cwd）。

RV 隔离 A/B（同机、同负载）：

| 指标 | base | dcache | Linux baseline |
|---|---|---|---|
| Simple stat | 370.7 µs | 93.3 µs | 425.3 µs |
| Simple open/close | 490.0 µs | 203.3 µs | 501.2 µs |

官方 lmbench 四组 172.96 → 174.34（官方环境里 /var/tmp 目录项少，收益比隔离测试小）。

回归验证：RV LTP-only（dcache 树）TPASS = 5064（musl）/ 5150（glibc），
127 = 0、panic = 0、deadline = 0，与官方完全一致。

## v21.11 分组明细

| 组 | RV | LA |
|---|---|---|
| basic | 102 / 102 | 102 / 102 |
| busybox | 54 / 54 | 54 / 54 |
| libctest | 217（musl） | 217（musl） |
| libcbench | 31.07 / 27.13 | 33.48 / 29.33 |
| lua | 9 / 9 | 9 / 9 |
| LTP | 1000.00（5148+5064+5106+4998） | — |
| iperf | 6.00 / 6.00 | 6.00 / 6.00 |
| netperf | 6.12 / 6.08 | 6.64 / 6.65 |
| lmbench | 43.43 / 43.41 | 43.86 / 43.64 |
| iozone | 26.04 / 23.70 | 22.30 / 21.68 |
| cyclictest | 5.33 / 5.57 | 4.34 / 4.40 |

## 剩余空间与判断（2627 分制里到 2570 还差 ~18）

- lmbench 174.34 / 288：floor 项（fs latency 0.01、bw_file_rd 0.01、
  pipe bandwidth 0.12–0.22、Simple read/write 0.45–0.51）离跨线还差 2–100×。
  baseline 本身也是模拟环境下的 Linux，其 syscall ~9 µs，我们是 25–28 µs
  （4 次 `sfence.vma`/trap + xv6 trap 路径），这是结构性差距。
- iozone 93.72 / 160：读类指标 0.3–0.6，需要 2–3×；写类已 1.4–3.4。
  4 个子进程跑在 `-smp 1` 上，每进程只能拿到 1/4 CPU，这是 iozone 读的天然上限。
- libcbench 120.99 / 216、iperf 24 / 48、cyclictest 19.64 / 32：
  近期子 agent 已验证无可拿分项（stdio/openfstat/iperf/cyclictest 均放弃）。

下一步若继续冲 2570，唯一有量级空间的方向是**把 trap 往返成本降下来**
（ASID/去掉冗余 `sfence.vma`/减少 trampoline 保存量），这是全局乘数；
其余都是 0.1–0.5 分的边角。

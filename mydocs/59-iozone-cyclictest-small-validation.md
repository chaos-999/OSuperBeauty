# 5.29 iozone / cyclictest 小规模验证（SysV shm + sched ABI）

目标：在不改官方 init、不动 1583 结果的前提下，让额外两组
`iozone` 和 `cyclictest` 至少完成一次可判分的小规模运行。

结论：两项的小规模验证都已通过；完整官方 iozone 组目前是 **16/20**
（pwrite/pread、pwritev/preadv 的多进程 pread 阶段仍会卡住），
因此不并入官方 init。

## 1. 结果

| 项目 | 结果 | 证据 |
|---|---|---|
| glibc SysV shm | 通过 | `logs/shmglibc2.log`：`shmat=0x3fdf700000`、`value=1234`、`shmctl=0` |
| iozone `-t2 -i0 -i1 -r1k -s64k` | 通过 | `logs/iozone-main-final-t2.log`：4 个 throughput 阶段全出数，`st=0` |
| iozone 官方写/读、random、backwards、stride、fwrite | 通过 | `logs/iozone-rv-fixed.log`，judge `16/20`，前 5 条命令全出数 |
| iozone 官方单条 `-t4 -i0 -i1 -r1k -s1m` | 通过 | `logs/iozone-main-final-t4.log`：4 个 phase 全出数，`st=0` |
| iozone `pwrite/pread` 单进程 | 通过 | `logs/iozone-pwrite1.log`：pwrite 149.80、pread 1092.39 kB/s |
| iozone `pwritev/preadv` 单进程 | 通过 | 同上：writer/re-writer 均出数 |
| cyclictest 官方二进制 `-t1 -p99 -i1000 -D1s` | 通过 | `logs/cyclictest-main-final.log`：`T: 0 ... Min 24 Act 25 Avg 273 Max 3745`，`st=0` |

两 arch 内核编译通过：

```
kernel-rv 1811432 B  sha256 c1aa9608...
kernel-la 1852232 B  sha256 f59878cb...
```

## 2. iozone：shm syscall 编号写反（直接原因）

RISC-V 使用 asm-generic 编号：

```
194 shmget
195 shmctl
196 shmat
197 shmdt
```

`e145c47` 里沿用了 x86 风格的 `195=shmat / 196=shmctl`。glibc 的
`shmat()` 实际走 196，于是：

```
glibc shmat -> sys_shmctl(shmid, IPC_RMID, 0)
            -> 删除 segment 并返回 0
iozone: shmaddr = NULL
        父子进程都在地址 0 上轮询 READY/BEGIN，永远等不到对方
```

修复（`include/syscall/syscall.h`、`kernel/syscall/syscall.c`）：

```
#define SYS_shmget 194
#define SYS_shmctl 195
#define SYS_shmat  196
#define SYS_shmdt  197
```

表项仍按宏名绑定，编号修正后自动生效。

### 2.1 段槽位

`iozone` 每个 throughput 命令分配 2 个段（barrier + child_stats），
`shmctl(IPC_RMID)` 只把 `used` 置 2，不回收槽位。单跑 glibc 组 7 条命令
需要 14 个槽，原来 `SHM_MAX_SEGS=16` 刚好擦边；glibc+musl 需要约 28 个。
已改为 64（`kernel/syscall/sysproc.c`），页生命周期规则不变。

### 2.2 pwrite64

官方组跑到第 6 条命令时：

```
unknown sys call 68
Error pwriting block 0, fd=3
pwrite: Function not implemented
```

68 是 asm-generic 的 `pwrite64`；原来只实现了 67 `pread64`。
新增 `sys_pwrite64`（用 `vfs_ext_writeat(f, 1, ...)`，`user_addr=1`），
并修正 `preadv/pwritev` 的 iovec 基址也按用户地址处理（原来走
`filereadat/filewriteat` 的 `user_addr=0` 内核地址路径）。

单进程 pwrite/pread、pwritev/preadv 已通过。

### 2.3 剩余限制

多进程 `pread` 阶段仍会卡住：pwrite writers 已出数（约 122–134 kB/s），
随后 pread 阶段只剩一个子进程在 `select` 里等 BEGIN，另一个子进程已退出，
父进程在 `wait(0)`，形成 barrier 死锁。该问题只在 `-t 2/-t 4` 的
pwrite/pread 第二条 phase 出现；单进程和写/读 phase 都正常。

因此：

- 官方 iozone 组目前 **16/20**，不并入官方 init；
- 小规模验证用 `-t2 -i0 -i1`（通过）和单进程 pwrite/pread（通过）作为证据。

### 2.4 官方参数单条命令

用主仓最终内核复验官方第一条命令：

```
iozone -t 4 -i 0 -i 1 -r 1k -s 1m

Children see throughput for  4 initial writers = 143.92 kB/sec
Children see throughput for  4 rewriters       = 275.92 kB/sec
Children see throughput for  4 readers         = 774.41 kB/sec
Children see throughput for 4 re-readers       = 696.95 kB/sec
IOZONE_T4_DONE st=0
```

说明 4 进程、官方 1 MB 文件/1 KB 记录的路径本身是通的；
剩余问题只在 pwrite/pread 的第二阶段。

## 3. cyclictest：libnuma constructor 读到错误的 cpumask 大小

镜像里的官方 `cyclictest` 静态链接 libnuma。它在 `main()` 之前运行
constructor：

```
numa_init() -> set_sizes() -> set_numa_max_cpu()
    n = numa_sched_getaffinity_v2_int(0, buffer)
    cpumask_sz = n * 8
```

旧 `sys_sched_getaffinity` 成功时返回 0，于是 `cpumask_sz=0`：

```
numa_allocate_cpumask()
  -> numa_num_possible_cpus() == 0
  -> "request to allocate mask for invalid number: Invalid argument"
```

这与 `get_mempolicy`、`/sys` 拓扑无关，是 syscall 返回值不符合 Linux。
修复（`kernel/syscall/sysproc.c`）：

- 成功返回 `sizeof(uint64)`（Linux 的 kernel cpumask 字节数，RV 上为 8）；
- `len < 8` 返回 `-EINVAL`；
- 仍把 CPU0 写进用户 mask。

另外补 118–121：

```
118 sched_setparam
119 sched_setscheduler
120 sched_getscheduler
121 sched_getparam
```

`getscheduler` 返回 `SCHED_OTHER`，`set*` 返回 0，`getparam` 写 priority 0；
不改变 xv6 的单运行类调度，只是让 `check_privs()` 不因 ENOSYS 退出。
真正的延迟测量仍由 `clock_nanosleep` 完成。

### 3.1 官方二进制小规模结果

```
T: 0 (    4) P:99 I:1000 C:   842 Min:     24 Act:   25 Avg:  273 Max:    3745
CYCLICTEST_SMALL_DONE st=0
```

没有 `request to allocate mask`，没有 `unknown sys call`，exit 0。

## 4. 范围与风险

- 官方 `user/init-rv.c`、`user/init-la.c` 未改；1583 的 init 顺序和参数不变。
- 新增 syscall 只在 iozone/cyclictest 等额外组使用；官方 init 不调用。
- `sched_getaffinity` 返回值改为 Linux 语义，`len<8` 返回 EINVAL；
  LTP 的 `sched_getaffinity01` 使用 `sizeof(cpu_set_t)`，不受影响。
- `sched_*` 118–121 是 no-op 兼容层，不改变调度行为。
- `pwrite64` 是新增编号；`preadv/pwritev` 的用户地址修正使行为更接近 Linux。

## 5. 复验命令

```bash
# glibc shm
qemu-system-riscv64 ... -kernel main-verify/kernel-rv \
  -snapshot -drive file=imgs/iozone-rv.img,...

# iozone 小规模
iozone -t 2 -i 0 -i 1 -r 1k -s 64k

# cyclictest 官方二进制
cyclictest -i 1000 -t1 -p99 -D 1s -q
```

证据目录：`/srv/samba/share/os-extra/logs/`

- `shmglibc2.log`
- `iozone-main-final-t2.log`
- `iozone-main-final-t4.log`
- `iozone-rv-fixed.log`（完整组 16/20）
- `iozone-pwrite1.log`（单进程 pwrite/pread、pwritev/preadv）
- `cyclictest-main-final.log`
- `cyclictest-official-fixed2.log`（早期同结果）

## 6. 后续

四组（RV/LA × glibc/musl）20/20 的静态构建验证见
`mydocs/60-iozone-20of20-four-groups.md`。

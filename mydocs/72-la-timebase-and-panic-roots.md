# LA 时基 / RV 内核栈 / *at dirfd：三个定时炸弹的根因与修复

日期：2026-12-03。对应源码：`/tmp/opencode/final-v17`（rv `47e567d5` / la `3bdeb1af` 之后的最终构建）。

## 1. LA `clock_gettime` 快 10 倍（LTP 时间预算被砍 90%）

### 现象

- v16 LA 全量：`ltp-musl` 只跑 45 个 case，`ltp-glibc` 只跑 60 个，就打印
  `LTP GROUP DEADLINE`。
- 串口里 `LTP RESULT` 的 `ms` 之和：ltp-musl 1798.7s，ltp-glibc 1840.1s。
- 同时段 host 监控（`mon-la.log`）的真实墙钟：
  - `ltp-musl` 23:29:23 → 23:32:23 = **180s**
  - `ltp-glibc` 23:32:25 → 23:35:29 = **184s**

guest 时间 / host 时间 = **10.0**，即 LA 的 `clock_gettime` 快了 10 倍。

### 根因

`include/time.h`：

```c
#define FREQUENCY 10000000L          // 10 MHz，RV 的 timebase
...
#elif defined(LOONGARCH)
#define TIMEBASE_FREQ 100000000ULL   // LA 实际 100 MHz
```

LoongArch QEMU 的 stable counter（`rdtime.d`）是 100 MHz，但
`sys_clock_gettime()` / `sys_gettimeofday()` / `clock_nanosleep()` /
`pselect6`/`ppoll` 的 timeout 换算都用 `FREQUENCY`（10 MHz）。于是：

- `clock_gettime` 每真实 1 秒返回 10 秒；
- LTP runner 的 `1800s` 组 deadline 实际只有 **180s**；
- `gettimeofday` 同比例放大，lmbench 的 LA latency 被放大 10 倍
  （judge 对每个指标有 1.0 保底，所以总分没有崩，但 LA 的数值一直很难看）；
- `clock_nanosleep` / `poll` timeout 实际只等 1/10。

### 修复

`include/time.h` 按架构定义 `FREQUENCY`：

```c
#ifdef RISCV
#define FREQUENCY 10000000L
#define TIMEBASE_FREQ 10000000ULL
#define TIMER_TICK_CYCLES 100000ULL
#elif defined(LOONGARCH)
#define FREQUENCY 100000000L
#define TIMEBASE_FREQ 100000000ULL
#define TIMER_TICK_CYCLES 1000000ULL
#endif
```

`init-rv.c` / `init-la.c` 的 per-case watchdog 改成 **按 monotonic clock
计时**，不再用“350 次 100ms 循环”这种依赖 sleep 精度的写法：

```c
struct timespec wstart, wnow;
clock_gettime(1, &wstart);
for (;;) {
    int wp = waitpid(pid, &st, 1);
    if (wp == pid || wp < 0) { done = 1; break; }
    clock_gettime(1, &wnow);
    if (wnow.tv_sec - wstart.tv_sec >= tmo) break;
    struct timespec one = {0, 50000000};
    nanosleep(&one, 0);
}
```

验证：`test-ltp-v17-la` 的 `LTP RESULT access01 ms=22119` 与 host 墙钟一致，
不再出现 10 倍放大。

## 2. RV 内核栈：映射 4 页，但 `kernel_sp` 只给 1 页

### 现象

v13 busybox / v15 cyclictest-musl hackbench 偶发：

```text
scause=0xc sepc=stval=0x3fffff2fb0
backtrace: forkret → usertrapret → myproc → panic
```

PC 跳到用户地址，典型的返回地址被踩。复现率约 1/6。

### 根因

RV 内核栈已经扩到 4 页：

```c
p->kstack = KSTACK(p);              // KSTACK(p) 间距 4*PGSIZE
p->context.sp = p->kstack + 4*PGSIZE;
```

但 `usertrapret()` 给下次 uservec 的栈顶仍是 1 页：

```c
// kernel/trap/rv/trap.c
p->trapframe->kernel_sp = p->kstack + PGSIZE;   // 只有 4KB
```

深调用链（hackbench/fork/signal）溢出到相邻进程内核栈，返回地址变成
用户地址。LA 一直是 `+4*PGSIZE`，所以只有 RV 中招。

### 修复

```c
p->trapframe->kernel_sp = p->kstack + 4 * PGSIZE;
```

## 3. `*at` 系统调用未校验 dirfd，NULL 偏移读 0x49

### 现象

- pilot-2 `faccessat02`：`scause=0xd … stval=0x49`，`strcpy` 读到 0x49；
- v17 LTP-only `symlinkat01`：同签名 `stval=0x49`。

### 根因

多个 `*at` 实现直接：

```c
const char *base = dirfd == AT_FDCWD ? cwd.path : myproc()->ofile[dirfd]->f_path;
```

没有检查 `dirfd` 范围和 `ofile[dirfd]` 非空。LTP 用非法 dirfd 测 EBADF 时，
`ofile[dirfd]` 为 NULL，`f_path` 在结构体偏移 0x49，读地址 0x49 → panic。

### 修复

`kernel/syscall/sysfile.c` 新增：

```c
static int dirfd_base(int dirfd, const char **base) {
    struct proc *p = myproc();
    if (dirfd == AT_FDCWD) { *base = p->cwd.path; return 0; }
    if (dirfd < 0 || dirfd >= NOFILE || p->ofile[dirfd] == 0)
        return -EBADF;
    *base = p->ofile[dirfd]->f_path;
    return 0;
}
```

替换所有未校验站点：

- `sys_openat`（并补 `get_fs_from_path()` NULL → ENOENT）
- `sys_readlinkat`
- `sys_symlinkat`
- `sys_fstatat`（sysproc.c，同样补 fs NULL）

已校验的 `statx/unlinkat/mkdirat/utimensat/fchmodat/fchownat/renameat2`
保持原样。

## 4. 其他安全网

- `ext4_fs_get_block_group_ref(fs==NULL)`：打印一次
  `EXT4 NULL FS bgid=.. caller=..` 并返回 EIO，避免 ext4 空 fs 直接 panic。
  （`/tmp/opencode/patch_ext4_guard.py`）
- `sys_close/sys_dup` 非法 fd → `-EBADF`；`F_DUPFD` 满 → `-EMFILE`；
  `getcwd` → `-ERANGE/-EFAULT`；`setrlimit` 非法 resource/非 root 提 hard
  limit → `-EINVAL/-EPERM`；`PROT_NONE` 不再 lazy map（chdir04/setrlimit05）。

## 5. 待验证

- 全量 v17：285 LTP case 在真实 1800s/组内能跑多少、raw 多少；
- RV hackbench/cyclictest-musl 是否不再出 `0x3fffff2fb0`；
- LA LTP 用真实时钟后的组耗时（预计 15–25 分钟/组，需 <1800s）。

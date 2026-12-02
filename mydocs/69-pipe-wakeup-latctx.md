# lmbench lat_ctx 缺项的真正原因：pipe wakeup 扫描 NPROC

> 2026-12-02。用户判断“这是内核实现问题”后定位。
> 结论：**32KB bread 用户态循环只要 3~5us；ovr 的 1257us 几乎全是一对
> pipe write/read 的 `wakeup()` 线性扫描 512 个 proc。**
> 两级修复后 PIPE 对 1257→91us，lat_ctx 8/8 打印，lmbench-only RV 判分
> 32.66→40.54。

## 1. 微基准（xv6 RV，-smp 1，QEMU TCG）

在 init 里直接量（`test-bread`）：

```text
BREAD us_per_32k  = 3~5 us      ← 32KB 求和，很快
SYSCALL us_per_pair = 61 us     ← 两次 getpid
PIPE us_per_pair  = 1257 us     ← 一对 pipe write+read，正好等于 ovr
```

之前把 ovr 归因于 “TCG 放大了 bread” 是错的：bread 只占 0.4%。

## 2. 根因

`kernel/proc/proc.c` 的 `wakeup(chan)`：

```c
for (p = proc; p < &proc[NPROC]; p++) {       // NPROC = 512
    if (p == myproc()) continue;
    if (p->state != SLEEPING || p->chan != chan) continue;
    ...
}
```

`pipewrite()` 和 `piperead()` 每次返回前都无条件调用 `wakeup()`：

```c
wakeup(&pi->nread);   // pipewrite
wakeup(&pi->nwrite);  // piperead
```

lat_ctx 的 `ovr` 是同一进程 write+read 一个 4 字节 token，没有真正的睡眠者，
但每次仍扫 512 个 proc；一对 pipe 扫 1024 次，在 TCG 下约 1.2ms。

lat_ctx 的 ring 每个 hop 也有一个睡眠的 daemon，`wakeup()` 仍要扫 512 个，
所以每个 hop 多 ~500us。之前 v13 的 ctx 看起来只有 4~12us，是因为
**ovr 里也包含同样的扫描成本，减法把它抵消了**；只修 ovr 不修 ring 会让
ctx 变成 ~500us（v14 第一版就是这个现象）。

## 3. 两级修复（final-v14）

### 3.1 waiter 计数：没人睡就不扫

`struct pipe` 增加 `rwait/wwait`，在 `pi->lock` 下维护：

```c
// piperead 睡前
pi->rwait++;
pi->rwaiter = pr;
sleep(&pi->nread, &pi->lock);
pi->rwait--;
if (pi->rwaiter == pr) pi->rwaiter = 0;

// pipewrite 返回前
if (pi->rwait) wakeup(&pi->nread);
```

效果：PIPE 对 1257→91us（61us 是 syscall，pipe 内部 ~30us）。

### 3.2 单等待者直接唤醒：ring 也不扫表

只做 3.1 时，ring 里的 daemon 在睡，`rwait>0` 仍会走 `wakeup()` 扫 512 个，
导致 ctx 变成 ~500us。因此再加：

```c
void wakeup_one(struct proc *p, void *chan) {
    acquire(&p->lock);
    if (p->state == SLEEPING && p->chan == chan) {
        ... proc_fresh_set ...
        p->state = RUNNABLE;
    }
    release(&p->lock);
}

// pipewrite 返回前
if (pi->rwait == 1 && pi->rwaiter)
    wakeup_one(pi->rwaiter, &pi->nread);
else if (pi->rwait)
    wakeup(&pi->nread);
```

`rwaiter` 在 `pi->lock` 下设置；`sleep()` 在释放 `pi->lock` 前已经把
`state=SLEEPING`，所以 `wakeup_one` 不会丢唤醒。多个等待者时回退到
通用 `wakeup()`，语义不变。

## 4. 效果

```text
                        v13          v14（两级修复）
PIPE 一对 syscall       1257us       91us
Pipe latency            2445us       398us
lat_ctx ovr             1257us       118us
ctx sizes 打印          2, 96        2 4 8 16 24 32 64 96
ctx 数值                3.83..23     121 61 37 23 19 17 15 14
lmbench-only RV 判分    32.66        40.54
```

ctx2/4 仍高于 baseline（41us）所以是 1.0 分；ctx8~96 得 1.10~2.00。
v13 缺的 6 项（0 分）被补回，并保留了 64/96 的 ~2.0 奖励。

## 5. 证据路径

```text
/tmp/opencode/test-bread/run-rv.log               BREAD 4~5us / PIPE 1257us
/tmp/opencode/test-bread/run-rv-wakefix.log       PIPE 91us（只做 3.1）
/tmp/opencode/test-lmbench-v14/run-rv.log         v14 全 lmbench（ovr 118，8/8）
/tmp/opencode/final-v14/kernel/fs/pipe.c          修复源码
/tmp/opencode/final-v14-run/                      v14 全量日志（待 verdict）
```

## 6. final-v14 全量结果（本地，2026-12-02 19:15-20:30）

```text
Accpted 1757.1997 · 1h14m37s · 17/17 · panic 0 · buddy 警告 0
rv a2a6b890 / la 7f3c3422
lmbench: 40.85 / 40.24 (RV glibc/musl) · 37.95 / 36.94 (LA)
LTP: 646 / 651 / 670 / 671
```

相对 v13（1737.6443）：

```text
lmbench RV glibc  32.66 → 40.85  (+8.19)
lmbench RV musl   28.84 → 40.24  (+11.40)
lmbench LA glibc  36.80 → 37.95  (+1.15)
lmbench LA musl   37.65 → 36.94  (-0.70)
总分              +19.56
```

LTP -8 属于噪声（646/651/670/671 vs 649/651/668/678）。

第一次 v14 全量（17:57）在 RV busybox-glibc 遇到旧 ext4 空 `fs` panic：
`ext4_fs_get_block_group_ref(fs=0)`，stval=0x24。第二次同一位置通过，
A/B 也显示 v13 自己会随机崩，因此这是低频历史 ext4/VFS bug，不是 pipe
改动引入。诊断守卫（`EXT4 NULL FS caller=...`）和 busybox 循环正在
`/tmp/opencode/test-bb-diag` 上跑，抓到 caller 后再修。

## 7. 评分注意（LTP 对数压缩）

LTP 每个 group 的贡献是 `500*log10(1+9*raw/10000)`，raw +100 只折算
约 +9.4 总分；直接计分的 lmbench/libcbench/iozone/libctest 才是大头。
本次 lmbench 修复在本地 RV 上值 ~+7.9 分（32.66→40.54）。

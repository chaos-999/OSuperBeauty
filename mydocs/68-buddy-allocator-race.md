# final-v13：buddy 分配器并发竞态（随机 0x01 毒化 / kerneltrap 根因）

> 2026-12-02。final-v12 本地全量在 RV `lmbench-glibc → lat_sig prot` 崩溃后定位。
> 该 bug 从 v7/v8 时代就存在（历史日志多次出现 `buddy_free: WARNING`），
> 不是 PID 回绕或 v11 信号改动引入的。

## 1. 崩溃现场（final-v12 本地全量）

```text
Signal handler installation: 49.2263 microseconds
Signal handler overhead: 133.7266 microseconds
buddy_free: WARNING freeing unused block at offset 6536
scause=0xd sepc=0x80216c58 stval=0x101010101010229
panic: kerneltrap
backtrace:
  0x8021827e panic
  0x802357f6 kerneltrap
  0x80235868 kernelvec
  0x8020be78 freeproc (proc.c:392, 调用 sig_cleanup)
  0x8020da12 wait4
  0x80211bc6 sys_wait4
  0x8020de40 syscall
  0x80235532 usertrap
sepc 0x80216c58: sig_cleanup 中 `ld s1,296(s1)` = `next = ctx->prev`
stval = 0x0101010101010101 + 0x128
```

`0x0101010101010101` 正是 `kfree()` 的毒化模式：

```c
void kfree(void *pa) {
    memset(pa, 1, PGSIZE);   // kernel/mm/kalloc.c
    buddy_kfree(pa);
}
```

所以 `p->sig_context` 指向的页已经被释放（填 1），`sig_cleanup` 再遍历
`ctx->prev` 就 load fault。

## 2. 为什么是分配器而不是信号代码

`sig_context` 的生命周期只有三处：

```c
sig_handler_entry:  ctx = kalloc(); ctx->prev = p->sig_context; p->sig_context = ctx;
sig_restore_context: p->sig_context = ctx->prev; kfree(ctx);
sig_cleanup:        while (ctx) { next = ctx->prev; kfree(ctx); ctx = next; }
```

所有释放点都先更新 `p->sig_context` 再 free；fork/allocproc 会把
`sig_context` 清 0，不存在共享。**信号代码自身没有路径能让同一个 ctx
既被释放又留在链表里。**

真正的问题是：同一物理页被分配给了两个 owner（空闲链表/树被破坏），
其中一个 owner 先释放并填 0x01，另一个 owner 仍持有指针。
历史日志里 `0x01` 毒化出现在完全不同的子系统：

```text
final-v7-rerun2-1705 LA iozone:   buddy_free WARNING offset 24661 / 24176
final-v7-watchdog   LA iozone:    buddy_free WARNING offset 24569
final-v8-ext4fix    RV iozone:    buddy_free WARNING offset 45749 / 45664
final-v12           LA iozone:    buddy_free WARNING offset 22660
final-v12           RV lat_sig:   buddy_free WARNING offset 6536 → sig_cleanup panic
final-v8  lat_sig 探针:           buddy_free WARNING offset 3294
```

iozone 时代还出现过文件数据变成 `0x101010101010101`（页被 kfree 后又被读），
都是同一类“页提前/重复释放”。

## 3. 根因：buddy 分配器没有锁，而内核态可被 timer 抢占

`kernel/mm/buddy.c` 的 `buddy_alloc` / `buddy_free` 直接改全局红黑树/树数组，
**全文件没有任何 spinlock**；`kalloc.c` 只给 `page_ref[]` 加了锁。

而 RV/LA 的 `kerneltrap()` 在 timer 中断时会主动让出 CPU：

```c
// kernel/trap/rv/trap.c
if (which_dev == 2 && myproc() != 0 && myproc()->state == RUNNING)
    yield();
```

块 I/O 也会 sleep。所以：

```text
进程 A: buddy_alloc() 修改 tree
        <-- timer 中断，kerneltrap() yield
进程 B: buddy_alloc() 同时修改同一棵树
```

结果可能是同一页被分配两次、已分配块被标成空闲、树结构损坏。
后续任意子系统（ext4 cache、用户页、sig_context）拿到重复页，
就会出现随机的 `0x01`、`freeing unused block`、`panic: kerneltrap`。

xv6 原始 `kalloc` 本来有 `kmem.lock`；重写为 buddy 时丢了这把锁。

## 4. 修复（final-v13）

`kernel/mm/buddy.c`：

```c
static struct spinlock buddy_lock;
...
initlock(&buddy_lock, "buddy");       // buddy_init()
...
acquire(&buddy_lock);                 // buddy_kalloc 的树操作
... buddy_alloc ...
release(&buddy_lock);
memset(addr, 0, pages * PGSIZE);      // memset 移到锁外
...
acquire(&buddy_lock);                 // buddy_kfree
buddy_free(global_buddy, offset);
release(&buddy_lock);
```

`acquire()` 会 `push_off()` 关中断，单核（`-smp 1`）下也覆盖
“timer 中断在分配器中间 yield”的窗口；多核同样成立。
`buddy_get_size()` 的树遍历也加了锁。

## 5. 验证

- getpid01 单测（强制 nextpid=32760）：
  - 无回绕内核：194 个 `out of range`；
  - 回绕内核：glibc+musl 200/200 TPASS。
- **final-v13 本地官方 docker harness 全量（fresh `.gz`，2026-12-02 14:40-16:01）**：

```text
verdict  Accpted 1737.6443 · 1h21m46s · 17/17 · panic 0
RV/LA 每组 END，All tests completed
buddy_free: WARNING = 0（v8/v11/v12 每轮通常 1-2 次）
LTP: 649 / 651 / 668 / 678（v11 为 542 / 650 / 675 / 677）
     getpid01 四组全部 100 TPASS，0 out-of-range
kernel: rv 16cd95cc / la 06783344
```

本地总分低于 WSL 官方 v11 1767.9，差异集中在 lmbench：
本地 lat_ctx 的 96 进程开销 `ovr≈1257us`（WSL 441us），RV 小 size 被减成
负数而不打印，judge 记 0；LA 因单次切换本身很大仍能打印。这是本地 QEMU
速度/评测模型限制，不是 buddy 锁回归（v8 本地 RV glibc 也只有 34.19）。
证据：`mydocs/artifacts/final-v13-local-1737/`。

- **PID 回绕收益**：`ltp-glibc-rv` 542 → 649（getpid01 0 → 100，
  getppid01 0 → 1，kill11 0 → 5，fork04 2 → 3）。
- `kill11` 在 RV 仍有 0/5 的随机波动（LA 稳定 8），与 getpid01 无关，
  属于该 case 自身的时序敏感。
- 两次本地全量（v12 失败 / v13 通过）对照：buddy 警告从 2 次（含 1 次致命）
  降到 0，17/17 完成。

**为什么修了 getpid01（raw +100）总分仍只有 1737.6？**
官方总分对 LTP 做了对数压缩，每个 group：

```text
contribution = 500 * log10(1 + 9*raw/10000)
v11 ltp-glibc raw 1192 -> 158.28
v13 ltp-glibc raw 1300 -> 168.23  (+9.95)
v11 ltp-musl  raw 1352 -> 172.86
v13 ltp-musl  raw 1346 -> 172.33  (-0.53)
```

所以 raw LTP +102 只折算 **+9.4 总分**。本地相对 WSL 官方丢的是直接计分组：
lmbench -30.9、libcbench -9.24、cyclictest -0.53、iozone +1.0，
合计 -39.7；+9.4 后净 -30.3，正好 1767.9 → 1737.6。

## 6. 证据路径

```text
/tmp/opencode/final-v12-run/os_serial_out_rv.txt   崩溃串口（11/17 后 panic）
/tmp/opencode/final-v12-run/os_serial_out_la.txt   同轮 LA（17/17，1 次 iozone 警告）
/tmp/opencode/test-pid-run/run-wrap2.log           getpid01 200 TPASS
/tmp/opencode/test-pid-run/run-base.log            无回绕 194 out-of-range
/tmp/opencode/test-lat-sig/run-rv.log              lat_sig 探针
/tmp/opencode/test-lat-sig-v8/run-rv.log           v8 也出现 buddy 警告
/tmp/opencode/final-v13/kernel/mm/buddy.c          修复源码
/tmp/opencode/final-v13-run/                       v13 全量日志
```

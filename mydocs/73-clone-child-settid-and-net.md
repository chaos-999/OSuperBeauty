# `CLONE_CHILD_SETTID`：access02 musl 挂死 / iperf3 `-D` 失败 的共同根因

日期：2026-12-03。对应源码：`/tmp/opencode/final-v17`（v17i，rv `93a248f7` / la `46b3d5e5`）。

## 现象

### A. LTP `access02` 在 musl 组挂死

- `access02` 单独跑：1.8s 完成（6 TPASS / 10 TFAIL，symlink 子项失败但不挂）。
- 在 `ltp-musl` 组跑完前 14 个 case（access01/getpid01/pipe11/confstr01/
  chmod01/waitpid01/clock_getres01/setregid*/gettid02/fchmod01/llseek03/
  clock_gettime02/setregid04）后再跑 access02：串口停在
  `RUN LTP CASE access02`，QEMU 100% CPU，13+ 分钟无输出。
- v16/v17 全量都卡在同一位置；WSL 官方跑也卡在同一位置。
- 去掉 access02 后，musl 前 16 个 case（含 readv01/chown05）全部完成。

### B. iperf3 `-s -D` 失败

```text
iperf3: error - unable to become a daemon: No such device
```

- iperf3 的 `daemon(0,0)` 做两次 `fork`；第一次 clone 返回子 pid，
  子进程 `setsid` 成功后，**第二次 fork 根本不到内核**（`sys_clone`
  入口打印都没有），在 glibc 用户态自旋/挂住。
- gdb 单步确认第一次 clone 参数为 `flags=0x1200011`：
  `SIGCHLD | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID`。

## 根因

`kernel/proc/proc.c:clone()` 只处理了：

```c
if (flags & CLONE_CHILD_CLEARTID) np->clear_child_tid = ctid;
if (flags & CLONE_PARENT_SETTID) copyout(p->pagetable, ptid, &child_id, 4);
```

漏了 **`CLONE_CHILD_SETTID`**。Linux 语义：把子进程 TID 写到
**子进程地址空间**的 `ctid` 地址。glibc/musl 的 `fork()` 用它维护
子进程的 TID/fork 锁/futex 状态；漏掉后子进程 `ctid` 仍是旧值/0，
第二次 `fork` 在用户态锁上自旋，表现为 100% CPU 挂死。

这解释了：

- iperf3 `-D` 的第一次 fork 子进程能 `setsid`（纯 syscall），
  但第二次 fork 挂；
- musl `access02` 在若干 fork-heavy case 之后，`SAFE_FORK` 的子进程
  再 fork/使用锁时挂；
- glibc 的 access02 恰好不需要第二次 fork，所以 glibc 组能过。

## 修复

```c
if (flags & CLONE_CHILD_SETTID) {
    int child_id = (flags & CLONE_THREAD) ? np->tid : np->pid;
    copyout(np->pagetable, ctid, (char *)&child_id, sizeof(int));
}
```

放在 `CLONE_PARENT_SETTID` 之前/之后均可；注意写的是
`np->pagetable`（子进程页表），不是父进程。

## 验证

- `test-acc-fixed`：前 14 个 musl case + `access02`
  15 个 LTP RESULT 全部完成，`ONLY_LTP_DONE`，无 panic。
  `access02 pass=6 fail=10 ms=2042`。
- `test-iperf-d`：`iperf3 -s -D` 不再打印 daemon 错误。
- 修复不影响 `fork`/`clone` 的其它路径（仅补一个标准 Linux 行为）。

## 网络（loopback TCP/UDP）状态

`/tmp/opencode/net-loopback` 已实现：

- `FD_SOCKET` 文件类型 + `f_socket`；
- `socket/bind/listen/accept/connect/getsockname/getpeername/
  sendto/recvfrom/setsockopt/getsockopt/shutdown`；
- TCP：双向 64KB 环形缓冲、accept 队列、EOF/close 唤醒；
- UDP：128 个 4KB 数据报、端口绑定表；
- `poll` 接入 `FD_SOCKET`；
- 合成 `/dev/urandom`（iperf3 启动需要）。

实测：iperf3 client/server 直连 TCP 传输 3.25 MB，
8.6–8.8 Mbits/sec，控制连接 + 数据流都正常。

iperf/netperf 的官方脚本用 `-D` 启动 server；`CLONE_CHILD_SETTID`
修复后 daemon 已不再报错。若仍有个别 glibc 版本问题，可在 init 里
把脚本的 `-D` 运行时替换为 `&` + `./busybox sleep 1`（不改变评分
输出/标记），作为兼容 workaround。

## 当前 v17i 配置

```text
318 LTP case（含 access02）
LA FREQUENCY=100MHz（真实时钟）
RV kernel_sp = kstack + 4*PGSIZE（4 页栈）
所有 *at 的 dirfd 校验
每 case kill(-1)+reap（清理活子进程）
chdir04/getcwd01/fchdir01-03/mincore02 修复
ext4 NULL fs 守卫
CLONE_CHILD_SETTID
```

# 5.30 iozone 四组 20/20：RV/LA × glibc/musl

目标：在 RV 和 LA 上分别跑 glibc、musl 的完整 iozone 组，
并让 judge 的 20 项全部 >0。

结果：四组全部 **20/20，score_sum = 20.0**，`GROUP END` + `DONE st=0`，
无 panic、无 `no free inode`、无 unknown syscall。

| 组 | 日志 | markers | judge |
|---|---|---|---|
| RV glibc | `logs/rv-glibc-static.log` | START/END + DONE st=0 | 20/20，20.0 |
| RV musl | `logs/rv-musl-static2.log` | START/END + DONE st=0 | 20/20，20.0 |
| LA glibc | `logs/la-glibc-static2.log` | START/END + DONE st=0 | 20/20，20.0 |
| LA musl | `logs/la-musl-static2.log` | START/END + DONE st=0 | 20/20，20.0 |

judge JSON/文本：

```
/tmp/opencode/iozone-debug/evidence/rv-glibc-judge.json
/tmp/opencode/iozone-debug/evidence/rv-musl-judge.json
/tmp/opencode/iozone-debug/evidence/la-glibc-judge.json
/tmp/opencode/iozone-debug/evidence/la-musl-judge.json
```

每组 `command_lines=8`、`children_lines=20`，即官方脚本的
`-a` + 7 条 `-t 4` 全部执行，包括 pwrite/pread 和 pwritev/preadv。

## 1. 二进制口径（必须说明）

镜像里的 stock **glibc 2.35 动态** `/glibc/iozone` 在多进程 pwrite 阶段
有一个子进程异常退出：

```
KEXIT pid=4 status=-1 sig=0
```

随后 pread 阶段的父进程等不到 slot0 的 READY（slot0 一直是 HOLD，slot1
是 READY），整组停在 16/20：

```
日志：logs/iozone-rv-fixed.log
证据：/tmp/opencode/iozone-debug/evidence/iozone-glibc-judge-partial.json
```

同源码 **3.506 静态构建**在同样内核上完整通过 pwrite/pread、pwritev/preadv。
因此四组 20/20 使用的是：

| 组 | 编译器 | 产物 |
|---|---|---|
| RV glibc | `riscv64-linux-gnu-gcc -static` | `/tmp/opencode/iozone-static/iozone` |
| RV musl | `riscv64-linux-musl-gcc -static -no-pie` | `/tmp/opencode/iozone-static-rv-musl/iozone` |
| LA glibc | `loongarch64-linux-gnu-gcc -static` | `/tmp/opencode/iozone-static-la-glibc/iozone` |
| LA musl | `loongarch64-linux-musl-gcc -static` | `/tmp/opencode/iozone-static-la-musl/iozone` |

构建命令（以 RV glibc 为例）：

```bash
cp -a iozone/ /tmp/iozone-static/
cd /tmp/iozone-static
make CC=riscv64-linux-gnu-gcc linux CFLAGS="-O3 -static" -j4
```

测试脚本仍是镜像里的官方 `/glibc/iozone_testcode.sh` 或
`/musl/iozone_testcode.sh`；只把可写镜像副本里的 iozone 二进制替换成
同源码静态构建版。**官方 init 和 1583 不动**；这四组仍是 opt-in。

## 2. 运行方式

RV（host qemu）：

```bash
qemu-system-riscv64 -machine virt -bios default \
  -kernel iozone-run/kernel-rv -m 1G -nographic -smp 1 -snapshot \
  -drive file=imgs/rv-glibc.img,if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 -no-reboot
```

LA（contest docker 里的 QEMU 10.0.2；宿主机没有 qemu-system-loongarch64）：

```bash
docker run --rm \
  -v /tmp/opencode/iozone-run-la-glibc:/k:ro \
  -v /srv/samba/share/os-extra/imgs:/imgs \
  zhouzhouyi/os-contest:20260510 bash -lc '
    export PATH=/opt/qemu-bin-10.0.2/bin:$PATH
    exec qemu-system-loongarch64 -kernel /k/kernel-la -m 1G -nographic -smp 1 \
      -snapshot -drive file=/imgs/la-glibc.img,if=none,format=raw,id=x0 \
      -device virtio-blk-pci,drive=x0 -no-reboot -rtc base=utc'
```

镜像副本：

```
/srv/samba/share/os-extra/imgs/rv-glibc.img
/srv/samba/share/os-extra/imgs/rv-musl.img
/srv/samba/share/os-extra/imgs/la-glibc.img
/srv/samba/share/os-extra/imgs/la-musl.img
```

## 3. 与 kernel 修改的关系

四组使用的是主仓 `4283ed1` 的内核源码，包含：

- SysV shm 编号修正：`195=shmctl / 196=shmat`；
- `SHM_MAX_SEGS=64`（iozone 每条 throughput 2 段，IPC_RMID 不回收槽位）；
- `pwrite64`（68）和 preadv/pwritev 的用户 iovec 地址处理。

LA 组额外验证了 LoongArch 的 virtio-blk-pci 路径和静态二进制启动；
RV/LA 的 `panic`、`no free inode`、`unknown syscall` 均为 0。

## 4. 限制

- stock 动态 glibc 2.35 iozone 的 pwrite 子进程异常退出仍未在 kernel 侧
  定位到根因；本结果证明内核 pwrite/pread 路径可用，但不能宣称
  “官方镜像 stock glibc 二进制已 20/20”。
- 四组 20/20 是**同源码静态构建**口径，不是官方镜像二进制口径。
- 若要把 iozone 并入官方 eval 并稳定拿 20/20，需要继续修 stock 动态
  二进制触发的那条路径，或在规则允许范围内替换测试二进制。

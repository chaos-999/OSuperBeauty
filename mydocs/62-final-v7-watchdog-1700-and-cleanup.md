# final-v7-watchdog 官方 1700 与清理清单（2026-12-01）

本文是 2026-12-01 官方评测结果的归档，也是后续清理垃圾镜像/程序/日志的
依据。**清理前必须确认本文、证据文件、最终源码已经提交/备份。**

## 1. 官方结果

```text
verdict        Accpted
score          1700.3868366619886
wall           1h33m17s
BEFORE_RUN     2026-11-30 20:11:39.888762 (UTC) = 2026-12-01 04:11:39 +08
AFTER_RUN      2026-11-30 21:44:57.346367 (UTC) = 2026-12-01 05:44:57 +08
qemu.timeout   7200 s，剩余 26m43s
return_code    0
```

- 机器：WSL `chaosboot@10.124.39.70`（ext4），隔离目录
  `/home/chaosboot/oscomp/final-v7-watchdog`
- 启动脚本：`start-watchdog.sh`（随本归档保存）
- 两 arch：17/17 `TEST GROUP END`、`All tests completed`
- `kill hackbench: success` ×2（RV/LA 各 2 次）
- panic=0；RV assert/inode/remap/trap=0；LA 仅 LTP 12 条 invalid-access trap
- LTP 合计：RV TPASS 1356 / TBROK 113，LA TPASS 1360 / TBROK 116
  （约 678/680 pass、56/58 broken per arch，与基线 676/57 一致）

rank 明细：

```text
basic        92.0 ×4
busybox      50.0 / 53.0 / 52.0 / 53.0
cyclictest   4.4676 / 4.0 / 4.0879 / 4.0
iozone       20.0 ×4
libcbench    35.4117 / 29.6417 / 27.8883 / 28.9238
libctest     191.0 / 191.0（glibc 两项 0.0，历史同样）
lmbench      39.7248 / 39.5481 / 29.9257 / 39.1889
ltp          647 / 646 / 667 / 675
lua          9.0 ×4
iperf/netperf 0.0（未实现，按计划不跑）
```

## 2. 最终内核与源码

```text
kernel-rv  ef59cca1239d51150c4fe7c058b781fb9ecfff2ac097b48c4d1c4fd80f9698aa  1843664 B
kernel-la  1a9366b15fd15de2aa482c3f3e5844d1b2297131f65569fd49cc5871c2a3f3ce  1882384 B
```

最终源码（与 WSL 官方目录逐文件 hash 一致）：

```text
备份:  /srv/samba/share/os-extra/final-v7-watchdog-src  (80M)
WSL:   /home/chaosboot/oscomp/final-v7-watchdog
git:   分支 final-v7-watchdog（本仓库）
关键:  kernel/proc/proc.c   518c72bc...（watchdog-only，无 wait EINTR）
       include/defs.h        ad1fb822...
```

构建（与官方 docker 同镜像）：

```bash
docker run --rm -v "$PWD":/w -w /w \
  -e PATH=/opt/gcc-13.2.0-loongarch64-linux-gnu/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
  zhouzhouyi/os-contest:20260510 bash -lc 'make all -j8'
```

## 3. 证据文件

本仓库 `mydocs/artifacts/final-v7-watchdog/`：

```text
eval-watchdog.log       1.2M  官方 harness stdout（含 QEMU CMD、CONFIG、BEFORE/AFTER）
verdict.txt             1.5K  score/rank/verdict
os_serial_out_rv.txt    310K  sha256 354ce9604e1f07f299b60deb2dccc92ed35f98a16870a29534b0c165f7ea9f96
os_serial_out_la.txt    313K  sha256 76bdf778cacbada5bd1b1fb6f128626d0bc07e7872f172bbd80b2bb4bbeb04fd
start-watchdog.sh       565B  启动脚本
```

WSL 原始路径：

```text
/home/chaosboot/oscomp/final-v7-watchdog/os_serial_out_{rv,la}.txt
/home/chaosboot/oscomp/eval-watchdog.log
/home/chaosboot/oscomp/start-watchdog.sh
```

## 4. 关键教训：wait() 的 signal_pending/EINTR 不能加

2026-12-01 03:58 曾给 `wait()`/`waitpid()`/`wait4()` 加
`if (killed(p) || signal_pending(p)) return -EINTR;`，本意是修 LA
hackbench `kill -2` 后父进程不返回。结果：

```text
LA ltp-musl  TPASS 244 / TBROK 183   （基线 676/57）
```

LTP 大量 test wrapper 不处理 `EINTR`，该内核（la 70705d26 / rv 0fc46871）
已 blacklist，**不要再用**。最终方案是 `user/init-*.c` 的 600 s
per-case watchdog（WNOHANG 轮询，超时 SIGKILL 后继续），只在异常时兜底。

## 5. 清理清单（尚未执行，需确认）

### 5.1 本地（/ = 147G，13G 可用，91%）

| 候选 | 大小 | 说明 | 建议 |
|---|---|---|---|
| `/tmp/opencode/sched-rv-fresh.img` | 4.1G | sched 测试用 RV 镜像副本 | 删 |
| `/tmp/opencode/iozone-debug` | 927M | iozone 调试构建 | 删 |
| `/tmp/opencode/perf-sched` | 447M | 调度 perf 构建 | 删 |
| `/tmp/opencode/extra` | 304M | 临时构建 | 删 |
| `/tmp/opencode/{agent2,agent4,perf-mm*,final-diag,dev,aux-full,agent1-final,v9test,v7test,cyclictest-*,aux-cyc,dbsnap,...}` | ~1.8G | 各 60–82M 的临时构建/测试树 | 删（保留 `final_v7_*`、`AUX_HANDOFF.md`、`MAIN_TO_AUX.md`、`aux-cyc-kernel.patch`、eval28 证据、`validate/mon-*`） |
| `/home/OSuperBeauty/sdcard-{rv,la}.img` | 8.2G | 仓库根目录测试镜像副本（.gitignore 忽略，可由 .gz 重建） | 删 |
| `/home/chaos/oscomp-testdata/sdcard-rv.img` | 4.0G | AGENTS.md 明确标注的本地脏副本（勿使用） | 删 |
| `/dev/shm/os-final` | 80M | tmpfs 最终源码副本（已备份到 /srv 与 git） | 可删 |

**必须保留**：

```text
/home/chaos/oscomp-testdata/sdcard-{rv,la}.img.gz   官方权威镜像（2.2G）
/srv/samba/share/os-extra/final-v7-watchdog-src      最终源码+内核（80M）
/home/OSuperBeauty/mydocs/artifacts/final-v7-watchdog/
/home/OSuperBeauty/mydocs/62-final-v7-watchdog-1700-and-cleanup.md
/tmp/opencode/final_v7_{verdict.txt,rv_serial.txt,la_serial.txt}
/tmp/opencode/AUX_HANDOFF.md, MAIN_TO_AUX.md, aux-cyc-kernel.patch
/tmp/opencode/official_eval_28.log, eval28_verdict.json, eval28_{rv,la}_serial.txt
```

### 5.2 /srv 旧 worktree（306G，142G 可用，54%）

| 候选 | 大小 | 建议 |
|---|---|---|
| `worktrees/final-v5-ltp/sdcard-{rv,la}.img` | 8.0G | 删镜像，保留源码 |
| `worktrees/final-v5-official/sdcard-{rv,la}.img` | 8.0G | 删镜像，保留源码+LA 证据 |
| `worktrees/final-v6-thread/sdcard-{rv,la}.img` | 8.0G | 删镜像，保留源码 |
| `worktrees/final-v7-aux/sdcard-{rv,la}.img` | 8.0G | 删镜像（旧 wait-EINTR 前候选） |
| `worktrees/final-v7-libctest/sdcard-la.img` | 3.9G | 删镜像 |
| 旧 worktree 目录（final, final-v2..v4*, final-v5*, v6, v7-aux, v8-safe 等） | ~2.5G | 最终源码已归档后可删；保留 final-v7-aux2 / final-v9-statfs 供对照到确认后 |

### 5.3 WSL（1007G，93G 已用，864G 可用）

| 候选 | 大小 | 说明 | 建议 |
|---|---|---|---|
| `final-v5-official/sdcard-*.img` | 8.2G | 基线历史 | 删镜像，保留 serial |
| `final-v7-official/sdcard-*.img` | 8.2G | wait-EINTR blacklist 内核 | 删整个目录（或留 serial 作回归证据） |
| `final-v9-statfs/sdcard-*.img` | 8.2G | RV 未完成、LA 关机 panic | 删镜像，serial 可留 |
| `cow/cow-{rv,la}.img` | 8.2G | COW 实验 | 删 |
| `aux-rv.img`, `aux-la.img` | 8.2G | aux 测试镜像 | 删 |
| `final-v7-watchdog/sdcard-*.img` | 8.2G | 官方运行镜像；.gz 可重建 | 可删；保留 serial/eval log |
| `oscomp/*.log`（调试） | ~2M | 小文件 | 保留 `eval-watchdog.log`、aux-cyc 关键日志，其余可删 |
| `testdata/sdcard-*.img.gz` | 2.3G | **官方权威镜像** | **必须保留** |

### 5.4 Docker

```text
v7local-la / v7local-rv          Exited (137)   可删容器
practical_shaw / wonderful_hodgkin Created      可删容器
zhouzhouyi/os-contest:20260510   26.8G          保留（重跑/构建需要）
netdata / homeassistant                         用户自有，不动
```

## 6. 清理顺序（确认后执行）

1. 确认本文件、证据、源码备份已提交（git `mydocs` + 分支 `final-v7-watchdog`）。
2. 本地：删 `/tmp/opencode` 临时树、仓库根 `sdcard-*.img`、脏
   `testdata/sdcard-rv.img`；`e2fsck -fn` 校验保留的 `.gz` 解压镜像。
3. /srv：先删各 worktree 的 `sdcard-*.img`（约 36G），确认无误后再删旧目录。
4. WSL：先删 blacklist/failed/cow/aux 目录的镜像（约 41G），
   `final-v7-watchdog` 的 serial/eval log 保留。
5. 最后清 docker 退出容器。
6. 清理后核验：`df -h`、`sha256sum` 最终内核、`grep -c "All tests completed"`
   证据文件仍存在。

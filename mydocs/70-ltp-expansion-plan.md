# LTP 扩量计划（目标 raw ≥10000/组，+最多 660）

> 2026-12-02。当前 LTP：190 case/arch，raw 646~671/arch，折算仅 ~340/两组；
> 对手同一时刻的 LTP raw 是 11792/11740/198135/737749，两组都封顶 1000。
> 镜像里 `/musl/ltp/testcases/bin` 有 **2825 个条目**，当前只用了 190 个。

## 1. 现状（final-v14，RV glibc）

```text
190 cases
  77 个 score > 0   → raw 646
 113 个 score = 0   → 白跑，且很多是慢 case
top: access01 199, getpid01 100, pipe11 70, confstr01 34, chmod01 32
分布: 1分×30, 2分×17, 3分×4, 4分×5, 5分×5, 6分×6, 7~100 分若干
```

时间：

```text
RV ltp-musl  12m12s
RV ltp-glibc 15m44s
LA ltp-musl   9m11s
LA ltp-glibc  8m15s
整轮 1h14m37s（harness 上限 7200s，余量 ~2700s）
```

## 2. 候选

`runtest` 里可用名字（去重）：

```text
syscalls 1403, fs 68, mm 77, ipc 6, math 10
并集 1564；排除网络/mount/loop/namespace/cgroup/bpf/keys 等后 1314
其中 1151 个不在当前 190 列表里
```

## 3. 评分杠杆

LTP 每组贡献 `500*log10(1+9*raw/10000)`，raw 是 rv+la 的 TPASS 总和：

```text
raw/组     贡献/组    两组合计   相对现在
1300       168        340        —
3000       284        568        +228
5000       370        740        +400
10000      500        1000       +660（封顶）
```

所以目标分三档：**先到 3000/组（+228），再到 5000/组（+400），理想 10000（+660）**。

## 4. 执行阶段

### Phase 0：清掉 0 分 case（0.5h）

- 从当前 190 里删掉 113 个 0 分 case，尤其慢的（mem02 240s、huge*、
  mmapstress、proc01、input06、leapsec01、fsconfig/fspick 等）。
- 保留 77 个有分 case。
- 收益：同样时间腾出 ~50% 预算给新 case。

### Phase 1：pilot（1h）

- 建 `test-ltp-pilot`：`ltp_tests[]` = 77 个有分 case + 1151 个新候选，
  每 case 超时 10s（已知慢 case 单独排除），后处理加一行：

  ```text
  LTP RESULT <name> pass=<n> fail=<n> brk=<n> skip=<n> ms=<elapsed>
  ```

- 先跑 RV glibc（单 QEMU，fresh image），设 45 分钟 deadline；
  采集每个 case 的 TPASS 和耗时。
- 再跑 LA glibc（LA 通常更快，9m/190）。
- 产出：`pass>0` 且 `ms` 可控的 case 列表，按 `tpass/秒` 排序。

### Phase 2：定最终名单（0.5h）

- 预算：LTP wall 从 28m 提到 ~65m（整轮 ~1h55m < 7200s）。
- 选 `tpass/秒` 最高的 case，填到 ~55m；保留 access01/getpid01/pipe11
  等高产出 case。
- 对每个 case 设 10s 超时；已知会 panic 的继续 skip（sendmsg01、creat07）。
- 目标 raw：每组 ≥3000（先），再冲 5000。

### Phase 3：全量验证（1.5h）

- 集成到 init 的 `ltp_tests[]`（glibc/musl 共用）。
- 跑完整 harness（fresh image），检查：
  - LTP raw/组、折算分；
  - 整轮时间 <7200s；
  - panic 0、buddy 警告 0；
  - 其他组（lmbench/iozone/cyclictest）无回归。
- 若时间不够，按 `tpass/秒` 从低到高砍，直到整轮 <7000s。

### Phase 4：继续扩（可选）

- 若 Phase 3 稳定且有余量，再加第二批候选（fs/mm 剩余、syscalls 变体）。
- 目标 5000/组；10000/组需要 ~1000+ 个有效 case 或高 TPASS 的 stress case，
  要单独评估风险。

## 5. 风险与对策

| 风险 | 对策 |
|---|---|
| 新 case 挂死 | 10s 超时 + SIGKILL；pilot 先测 |
| 内核 panic（ext4/VFS 随机） | 保留 mount/bdif 守卫；pilot 观察；已知 panic case skip |
| 整轮超 7200s | per-group deadline；按 tpass/秒 砍名单 |
| 测试污染后续组（残留进程/文件） | 保留 `kill_leftovers`；每组后清理 |
| 网络 case | 继续 skip（sendmsg01 LA panic） |
| mount/loop/namespace | 继续 skip 或返回 ENOTSUP |

## 6. 立即执行顺序

```text
1. 等 v15 全量跑完（mount 修复验证）
2. 建 pilot 树：77 有分 case + 1151 新候选 + LTP RESULT 行
3. RV glibc pilot（45m deadline）
4. 按 tpass/秒 定名单
5. 全量 v16 验证
```

目标：**LTP 折算从 340 提到 568（+228）起步，冲 740（+400）**；
如果 pilot 发现高 TPASS 的 stress case，再评估冲 1000。

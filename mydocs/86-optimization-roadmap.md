# 优化思路总表（v21.44 之后）

数据基线：本地 **2692.20**（v21.44，23/23，全 0）；平台最好 **2665.17**（v21.42），最新 v21.44 平台 2659.79（噪声 ±15~30）。
评分模型：`score = 2 - 1/r`（r = baseline/ours，r<1 记 1.0，res≤0 记 0）；**r 越接近 1，同样提速的边际收益越大**。

## 0. 分数结构（每 arch-lib，max 见括号）

| 家族 | 本地 | 平台 | 差距 | 可动性 |
|---|---:|---:|---:|---|
| lmbench (144) | 109.8 / 109.5 | ~103 | −68 | 中：ctx/fork 被地板锁死，fs/pipe/simple 可挖 |
| libcbench (108) | 71.4 / 61.3 | ~64 | −83 | 低-中：大部分纯用户态，线程/stdio/big 有内核份额 |
| iozone (80) | 77.0 / 74.9 | ~73 | −8 | 低：94~96% 已到顶，平台受磁盘拷贝限制 |
| iperf (24) | 17.4 / 17.5 | ~14.5 | −13 | 低：TCG 拷贝 + 宿主噪声 |
| netperf (20) | 18.0 / 17.9 | ~16 | −4 | 低：同上 |
| cyclictest (16) | 10.9 / 11.0 | ~8.5 | −10 | 无：宿主抢占噪声 |

## 1. 逐格优先级（v21.44 实测 r）

| 格子 | r | 现状 | 解锁条件 |
|---|---:|---|---|
| context switch 2/4/8/16/24/32（16 格） | 0.70~1.02 | RV 46µs / LA 58µs，基线 41µs | 需 <41µs（RV −11%，LA −30%）；satp 只占 3.5µs |
| fork+execve（4 格） | 0.90~0.99 | 本地 2016~2223µs；平台 4137µs（基线 2004） | 本地再快 10% 可到 1.0 线；平台不可能（fork 本身 3504µs） |
| fs 1k remove（4 格） | 1.21~1.54 | 310~394k/s（基线 255k） | 每 +30% 约 +0.06/格 |
| fs create 0k/1k/4k/10k（8 格） | ~3.5（1.7 分） | 0k 11µs，10k 27µs | 2x 才 +0.15/格；先做 profile |
| pipe latency（4 格） | 1.27~1.43 | 99~112µs（基线 141.9） | 跟随 ctx 改善 |
| bw_mmap_rd open2close（4 格） | ~1.6 | 318/453 MB/s | 一次拷贝直读可 +0.2~0.3/格 |
| Simple syscall/read/write（12 格） | 5~5.3 | 1.75/3.3/3.3µs | 30% 才 +0.1/格 |
| select 100fds（2 格） | 2.3 | 24/20µs | +0.1~0.2 |
| signal install（4 格） | ~3.4 | 5.5µs | 已 3.4x，收益小 |
| libcbench 近 1 格（~10 格） | 0.76~1.06 | pthread/stdio/malloc | 各自再快 10~30% |

## 2. 优化清单（按预期收益/风险分层）

### P0 — 正在做或高置信
1. **ctx 热点分解与削减**（子 agent ctxagent）：分段计时 sched→swtch→pick→userret；查 LA 每次 trap 的 invtlb、uservec/userret 宽度、wakeup 锁粒度。目标 −10%。**+1~3**。
2. **fs create/remove 热路径**（子 agent fsagent）：rdtime 分段 + 只删真实热点（路径解析、重复 hash、fd/file 表扫描、all-zero 探测的二次拷贝）。目标 −10%。**+0.5~1**。
3. **exec 补丁 v12**（子 agent execagent 已完成，建议合入）：shebang 探测移到 ELF magic 之后；`envp==NULL` 不再伪造 GIT_*（同时修掉每次 exec 4 页分配/3 页泄漏）。失败的 execve 快 43~51%，端到端 −12~16%。**平台 exec 格被地板锁死，但省 LTP/wall time，且修泄漏**。**分数 +0~0.2，风险低**。
4. **kalloc 每 CPU 页缓存**：单页 kalloc/kfree 绕过 buddy 全局锁+树操作（批量 refill/flush，失败回退 buddy）。页分配密集路径（fork/exec/fork、libcbench big/sparse、iozone 4 线程、LTP）全面受益。**+0.3~1**，风险中（内存碎片/回收路径）。
5. **kalloc 去掉 page_ref 锁**（独占页用普通/原子存）：每次分配省一对 spinlock。**+0.1**，风险低。

### P1 — 小步快跑、低风险
6. **ramfs 写 all-zero 探测改为原地扫描**（walkaddr 直接读用户页，省一次 copyin）。
7. **b68 窗口槽位提示**（file 里缓存 slot，省每读写 16 槽扫描）。
8. **copyin/copyout SUM 阈值**（512→128）或两页快速路径；小 read/write/stat/argv 受益。
9. **signalframe 填充**：省 1KB memset；rt_sigaction 路径 trim。
10. **pselect6/ppoll**：小 nfds 走栈数组快路径（注意内核栈 2KB 上限）。
11. **fd 表位图**（NOFILE=256 O(1) 分配）。
12. **clone trapframe 池化**（4KB kalloc+memset → 池或 kalloc_nz+局部初始化）。

### P2 — 结构性、收益大但要单独验证
13. **exec 段零拷贝**：按 2MB/1MB 连续 buddy 块分配段页（失败回退单页），loadseg 直接读进连续物理页，省一次全量拷贝（1.7MB 二进制 → ~0.7ms）。
14. **mmap fault-around 直读**：ramfs 文件从 node 直接 copyout 到映射页；ext4 从 bcache 块直接拷。省一次中转（bw_mmap_rd/exec/动态链接器受益）。
15. **virtio-blk 写合并/写回**：1KB 同步写是 iozone/stdio 的大头；写回必须带 close/flush 语义并全量 LTP 验证（历史上 htree 损坏的教训）。
16. **LA 匿名缺页批映射**（8/16 页/次）：LA 单页缺页 20µs，批量后单位成本大降；同时重新评估 LA 惰性 brk。RV 曾在 8 页批次上负优化，需只对 LA 做 A/B。
17. **socket 环回减一次拷贝**：写入方直接写对端读环（需处理锁/背压），iperf TCP 受 TCG 拷贝限制，收益有限但可试。

### P3 — 平台策略与验证环境
18. **只在队列浅（≤2）时提交**；排名取最新提交，最后一次必须落在好机器；夜间窗口优先。
19. **本地验证与官方镜像对齐**：统一用 `/home/chaos/oscomp-testdata/*.gz` 的解压副本（run-official.sh 已是），避免 dirty img 的 /tmp 差异影响 exec 类指标。
20. **LA trap 路径审计**：usertrap/usertrapret 里仍有 `invtlb 0x0`（全量刷新）；确认哪些可换 per-VA 或删除。

### 明确不做（已有证据）
- ASID（QEMU 忽略 satp ASID）。
- 调度器位图（本地 −3.8，无信号）。
- fault 路径 kalloc_nz（fork+exec ±3% 无信号；现由懒栈/段 nz 覆盖）。
- iozone 4KB 拷贝、iperf UDP/TCP 的 TCG 拷贝上限、cyclictest Max（宿主抢占）。
- 为指标而故意变慢/跳过测试语义（红线）。

## 3. 执行顺序与预期
1. 合 P0（ctx/fs/exec + 页缓存）→ 一次统一全量 → 提交平台。预期本地 **2695~2700**，平台 **2668~2675**。
2. P1 批量（6~12）→ 全量 → 提交。预期本地 **2700~2705**。
3. P2 逐项隔离 A/B（13/14 优先，15/16 需完整 LTP）→ 全量 → 提交。若 13+14 成立，本地有望 **2705~2715**，平台 **2675~2685**；2680 取决于机器波动。

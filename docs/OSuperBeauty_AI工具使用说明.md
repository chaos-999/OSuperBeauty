## 1. 总体原则与边界

本队在 OSuperBeauty 双架构宏内核的开发、调试、评测与交付材料准备中，将 AI 编程助手作为**研发辅助工具**使用，并明确以下原则：

1. **AI 不参与内核运行时**：交付内核源码不包含任何推理服务、外部 API 调用或在线模型依赖，最终产物是完全离线、可独立编译运行的 C/汇编内核。
2. **所有 AI 输出必须可复现、可验证**：AI 提出的判断先通过源码核对、最小复现、隔离 A/B、串口日志或全量测试验证，再决定是否修改源码；不以 AI 的口头结论作为证据。
3. **人工复核与责任归属**：代码修改、测试语义、提交决策由团队成员复核并负责；AI 可协助编辑和执行命令，不能替代测试验证与团队决策。
4. **不伪造、不夸大**：性能数字与实验结果以真实日志为准；AI 仅帮助汇总时间线与比对差异，平台分与本地分分别标注环境与版本。
5. **安全与边界**：不把平台账号密码、会话 cookie、私钥写入仓库或交给 AI；文档与代码中不出现个人敏感信息；不要求 AI 修改测试顺序、过滤输出或绕过评测。

本文件是独立详细版说明；设计文档 §6.4 给出同源的摘要版（工具表、代表性提示词与人工把关），两者内容相互呼应但详略不同。

## 2. 所用 AI 工具名称、版本与具体使用目的和环节

### 2.1 工具清单

TABLE: 表 1 实际使用的 AI 工具、版本与模型配置
| 工具名称与版本 | 模型 / 运行配置 | 使用时间 | 获取/运行方式 | 主要使用目的与环节 |
|---|---|---|---|---|
| **OpenAI Codex CLI v0.169.0** | model `deepseek-v4-flash`；provider `deepseek`；approval `never`；只读审阅 | 2026-12-14 | 非交互 CLI 调用 | 独立内核性能审阅：阅读热点路径，提出可验证优化方向（如 A27/A28 条目），用于性能优化阶段 |
| **Aider v0.86.2** | 主模型 `deepseek/deepseek-chat`；弱模型 `deepseek/deepseek-v4-flash` | 2026-11-30 | `--chat-mode ask --no-auto-commits --yes` | 性能回归风险审计：调度器 O(NPROC) 扫描、RT 节流、page_ref 锁、COW、页表释放、trap/exec 等，用于开发中期重构前审查 |
| **OpenCode v2.2.7** | DeepSeek V4.1 Flash（模型名 `deepseek-flash`，支持 reasoning effort 档位） | 2026-12 全月（含 2026-12-22 至 12-27 交付复核与材料准备） | 多轮对话，配合 read/edit/shell 工具 | 代码走读与根因分析、实验数据核对、平台与不同宿主分数对比、设计文档逐章审校、交付材料与合规检查、历史 2794 结果核对、当前 be2d1c1 阈值逐项审计与文档生成一致性检查 |
| 其他辅助工具（非生成式 AI） | Git、GCC/objdump、QEMU 探针、串口/评分脚本、看门狗 | 全周期 | 命令行 | 构建、反汇编、A/B 对比、日志采集与证据归档；均以真实命令输出与日志为准，不作为 AI 结论的替代 |

说明：版本号与模型配置来自项目实际使用并记录在仓库/对话日志中的信息；模型服务可能由上游更新，本项目对 AI 的使用均以当时实际版本、提示词与验证记录为准。

### 2.2 使用目的与开发环节矩阵

TABLE: 表 2 AI 在各开发环节的具体作用、产出与人工验证
| 开发环节 | AI 的具体用途 | 典型产出 | 人工验证方式 |
|---|---|---|---|
| 需求与架构讨论 | 对照赛题/技术方案梳理交付要求；检查文档覆盖项 | 要求对照表、缺失项清单 | 人工核对官方 PDF 与仓库文件 |
| 代码走读与故障定位 | 逐章/逐函数梳理调用链；根据串口、反汇编与日志提出假设；整理最小复现步骤 | 假设列表、排查顺序、可疑代码位置 | 保留原始日志；源码核对；最小探针/隔离 A/B；全量评测验证 |
| 性能分析与实验设计 | 解释 QEMU TCG 成本（CSR、TLB、helper）；汇总同代码多宿主/多版本数据；区分宿主噪声与真实回归 | 实验对照表、保留/否决建议、成本模型结论 | 裸机微基准、`-icount shift=0`、隔离 A/B、开发工作站、低速参考机与平台实测 |
| 代码审阅与风险审计 | 审查锁序、页表/COW、调度、通信路径的潜在回归；提出反例与回退条件 | 风险清单、建议补丁（不直接提交） | 人工逐行审查共享状态/锁/页表；编译与 21 组全量回归 |
| 文档撰写与审校 | 设计文档/软件工程规范/AI 说明的逐章审校、口径统一、图表数据核对；检查内部引用与矛盾 | 修改建议、可替换段落、统计表 | 团队按源码/日志复核事实与数据；对照不同宿主分别标注 |
| 交付与合规检查 | 核对 Dockerfile、README、许可证、NOTICE、docs、演示视频入口与 AI 说明要求 | 合规检查表、待办清单 | 逐项核对仓库文件与官方要求 |

明确边界：AI 不参与自动评测提交、不直接操作平台账号、不决定最终测试语义或输出；涉及共享状态、锁、页表、异常路径的修改由人工逐行审查并通过编译与全量测试后才进入 main。

## 3. 主要提示词与交互方式

### 3.1 交互模式

项目主要采用四类交互：

1. **只读独立审阅**（Codex）：把问题范围、环境约束、输出格式写清，要求“只输出建议、不修改文件”；模型作为“外部审稿人”补充视角。
2. **风险审计型提问**（Aider）：给定 diff 或候选改动，列出需要审计的具体子系统与禁止事项（如禁止基准过滤/重排/校准），要求给出 `file:line`、受影响测试、预期收益、风险与最小补丁建议。
3. **多轮证据驱动协作**（OpenCode）：把串口摘要、提交记录、关键代码片段、数据表作为上下文；先要求“复现与对照源码”，再要求提出假设/修改/验证步骤；每次修改后回到日志与测试结果核对。
4. **文档审校与合规检查**：要求逐章指出与实现矛盾的表述，给出源码依据与可替换段落；要求按官方技术方案逐项检查交付物并在仓库内落盘。

所有提示词遵循“**上下文 + 证据 + 约束 + 输出格式 + 验证要求**”的结构；禁止让 AI 编造实验结果或替团队决定提交。

### 3.2 Codex 独立性能审阅（只读）

- **调用方式**：非交互 CLI，`approval: never`，只读分析 `kernel/`、`include/`，输出 Markdown 建议。
- **提示词节选**：

```text
You are an expert OS kernel performance engineer. Analyze the kernel in this
directory (an xv6-derived kernel for RISC-V 64 + LoongArch 64, built for the
OScourse contest) and independently propose the highest-value optimizations.
Read kernel/ and include/ ... and produce a prioritized list of concrete
optimization ideas: 1. what is the redundant work, 2. file/function reference,
3. why it helps the scoring cells (which family), 4. estimated gain and risk.
Be skeptical: distinguish real kernel work from benchmark artifacts. Also say
explicitly if you believe a family is at a hard limit. Output: markdown, at most
60 lines.
```

- **人工闭环**：团队从输出中筛选可验证项，结合隔离 A/B 与官方全量测试确认或否决；不直接采信、不直接落盘修改。后续 A27/A28 条目经人工实现与验证后进入代码。

### 3.3 Aider 性能回归审查

- **调用方式**：`aider --no-show-model-warnings --chat-mode ask --model deepseek/deepseek-chat --no-auto-commits --yes --message "<prompt>"`。
- **提示词节选**：

```text
Global performance review for lmbench slowness/timeouts in this xv6-like kernel.
The uncommitted diff adds COW, scheduler priorities/RT throttle, and an RV
clock_nanosleep deadline timer. QEMU is single-core TCG, 1G, 7200s cap. Audit
the diff for concrete perf regressions on lmbench: scheduler O(NPROC) scan per
pick, RV clockintr O(NPROC) deadline scan, RT throttle, page_ref global lock per
kalloc/unmap, COW uvmcopy/cow_break/freewalk/copyout, exec VMA teardown. Give
file:line, affected lmbench test, expected gain, risk, minimal patch. No
benchmark filtering/reordering/calibration. Output recommendations only; do not
edit files.
```

- **人工闭环**：逐条对照源码与隔离实验结果；所有改动仍需编译与全量 21 组通过，未直接采用未经测试的修改。

### 3.4 OpenCode 多轮协作（代码走读、实验分析与文档审校）

- **调用方式**：多轮对话；可调用只读查看、编辑与 shell 工具，但每次修改后都必须回到源码、日志与测试结果核对。

**典型交互示例（实际对话记录节选）：**

1. **设计文档评估**：
   > 根据最新的内核重新评估项目文档（就是网页里面的设计文档），给出修正大方向的建议。
2. **区域赛技术方案核对**：
   > 做得不错，建议在https://os.educg.net/进入中西部区域赛看看技术方案的具体要求进行一定的改动。
3. **评分变化分析**：
   > 分析昨晚的分数变化——晚上的测评机是不是能明显提分。
4. **工作记录整理**：
   > 将整个定位过程和解决方案写到mydocs下，遵循已有格式。

## 4. 典型使用案例（均有实测闭环）

### 4.1 FP/FCC 上下文缺失根因定位

- **现象**：`lmbench Pagefaults` 在 LoongArch 上长期为负值（该格计 0 分），iozone 吞吐出现 NaN/虚高，换序换宿主仍复现。
- **AI 参与**：帮助比对 lmbench 父/子进程行为、梳理 `sched/swtch` 与 trap 返回路径，提出“浮点寄存器跨 fork/context switch 被覆盖”的假设并整理最小验证步骤。
- **人工验证**：检查 `struct proc` 与 FP 状态；实现 `fprs[32]`、`fcsr`、LoongArch `fcc` 保存与惰性 FP 恢复，并整理为提交 `e0d27f1` 中的 lazy-FP 路径；探针与全量验证后 Pagefaults 恢复为约 3.5 至 3.9 µs、两格约 2.0 分；同时确认 iozone 旧污染高值回落属于恢复真实测量。该案例也说明负值/NaN 往往比“变快”更有诊断价值。

### 4.2 TCG 成本模型与优化筛选

- **AI 参与**：整理 QEMU TCG 下 CSR、TLB 刷新、trap 与拷贝路径的成本数据，辅助解释 `kernel_ie` 软件中断镜像、Sstc `stimecmp`、LA ASID/huge-TLB、traverse/zero-page 等改动的潜在收益与风险；汇总各版本 A/B 结果。
- **人工验证**：用裸机微基准验证 CSR 约 90 ns/次（约为普通指令 10 倍）、`cbo.zero` 在 TCG 下反而慢 35% 至 38%；所有候选改动均需通过官方镜像编译与全量 21 组测试后才晋级。被否决方向（`cbo.zero`、LTO、PGO、UP 去原子锁、tick/timer 精简、UDP 重排等）同样由人工汇总归档（设计文档 P10）。

### 4.3 平台/多宿主得分差异分析

- **AI 参与**：汇总同一内核源码在历史开发工作站（i7-8750H，历史 v2318 2771.08）、历史高性能主机（i9-14900HX，2800.03）、历史独立评测节点（i5-12400 Docker，2806.76）、历史 WSL 环境（2806.24）与历史平台结果（`7ae8b5e`，Accpted 2794.12609742246，2026-12-24）的分组分数、墙钟与环境配置；整理当前 `be2d1c1` 官方评测完成页的四列明细、六族分项与总分（Accpted 2795.2799）；区分宿主抢占与内核退化；核对正式反馈邮件的数字与口径。
- **人工验证**：团队按 `live-score.json`、串口日志与平台页面逐项复核数据，确认平台、组内Intel i5-12400、开发工作站与低速参考机数据分列；不把开发工作站得分写成平台得分，不承诺名次。

### 4.4 设计文档复核与口径统一

- **AI 参与**：对设计文档与当前内核源码逐项核对，指出“不保存浮点”“不启用 -O2”“LA 必须全刷 TLB”“固定 VMA 数组”等与实现矛盾的表述，生成逐章修改建议与可替换段落；按区域赛技术方案补充 AI 工具版本、使用环节、提示词、问题与解决方法、开源组件说明和 Dockerfile。
- **人工验证**：由团队核对源码行号、测试结果与历史文档，形成 `mydocs/93-design-doc-review-v2318-2026-12-21.md` 并更新文档；文档进一步重组为“设计思路/模块与问题互链/评测结果与性能分析”的结构，保留不同宿主环境的真实数据口径。

### 4.5 区域赛技术方案符合性检查

- **AI 参与**：对照区域赛技术方案 3.1.1 的要求，检查代码/注释、编译文件、Dockerfile、设计文档（含问题与解决方法及 AI 工具说明）、演示视频入口、第三方组件与许可证声明。
- **人工验证**：逐项核对仓库文件与官方 PDF；由团队补全仓库 `Dockerfile`、`docs/`、`NOTICE.md`、许可证文件与 README，并重新编译/检查文档。

### 4.6 平台最终编译修复与 2794 交付核对（2026-12-22 至 12-24）

- **现象**：`5a0e3b8`（c5）在本地官方镜像能编译并完成组内Intel i5-12400 with shift=1 验证，提交平台后在平台 GCC 编译阶段报 `kernel/fs/VFS_ext.c` 的 `-Werror=maybe-uninitialized`（`struct b68_useg us[2]`、`ds[2]` 局部数组）。
- **AI 参与**：协助核对平台编译日志与本地差异，定位为局部结构体数组未显式初始化；`7ae8b5e` 显式零初始化后平台编译通过。随后 AI 协助汇总历史平台结果（Accpted 2794.12609742246、nonLTP 1794.1261、LTP raw 20193、六族 272.6536/149.8807/158.8901/47.4396/39.5528/31.7094）、组内Intel i5-12400 with shift=1 预验证 2793.9607 与按时间戳标注的排名快照（14:10:46 快照 rank 2/3，21:33:11 快照 rank 6/7）。
- **人工验证**：以仓库归档 `docs/evidence/official-2794-page.txt`、`docs/evidence/official-2794-compile_out.txt`、`docs/evidence/rank_20261224-213311.json`、`docs/evidence/final-c5p1f-111-run/`（对应原始 `/tmp/opencode/` 证据）为准核对；不编造平台编译器版本，不把本地/组内Intel i5-12400 分写成平台分。最终文档审校以 `mydocs/96` 与 `mydocs/97` 落地，三份交付文档同步更新 md/docx/pdf。

**当前版本 be2d1c1 官方评测与提交前核对（2026-12-27）**

- **目标**：确认 v2309 移植版 `be2d1c1` 的代码、提交前本地门禁与官方评测结果数字一致，四列分项加和与总分吻合。
- **AI 参与**：协助汇总提交前本地全量门禁（opt7full：2795.5711，性能 701.5711，固定通过型 2094，LTP raw 20207，wall 2074 s）；官方评测截图由人工提供后，AI 按四列分项逐项复算六族总分、nonLTP 与 LTP 折算，并核对官方评测时间、排行榜快照及文档口径。
- **人工验证**：官方评测完成页显示 2026-12-27 09:40:29 至 10:46:20 完成，总分 2795.2799446436284，LTP raw 20190（glibc 10158、musl 10032），四列总分 5402.136091691116 / 5440.0023943224005 / 5534.256070295961 / 5608.88538833415；由团队提供原始截图并确认。证据归档于 `docs/figures/fig-score-detail.png` 与 `docs/evidence/learn-public-strengths-2026-12-27.md`。

## 5. 工作流程与人工把关

1. **复现优先**：先保留原始日志/串口输出/最小复现，再让 AI 分析；不让 AI “猜”。
2. **最小假设与探针**：把大问题拆成可验证假设，优先用最小探针或隔离 A/B；不直接在全量树上试大改。
3. **修改审查**：涉及内核共享状态、锁、页表、异常路径的修改由人工逐行复核；遵守锁内不得缺页/文件 I/O、固定锁序和资源上限。
4. **验证流程**：官方镜像编译 RC=0；官方 harness 全量测试通过（本地实际执行 21 个测试组 / 42 个架构分项）、0 panic/kerneltrap/deadline、LTP 折算 1000、固定通过型 2094、墙钟与退出码检查；证据落盘归档。
5. **文档同步**：设计变更同步更新设计文档与复核报告；性能数据标注版本与环境；AI 辅助生成的文字须人工核对事实与引用。
6. **负结果登记**：AI 协助汇总但由人工确认的负向方向保留在 `mydocs/` 与设计文档 P10，避免重复出现同类问题。

## 6. 风险、边界与数据口径说明

- **主要风险**：模型可能给出看似合理但与实现矛盾的描述或性能归因；可能把 benchmark 伪影当作收益；可能生成与当前版本不一致的旧口径。对应措施是“源码与日志核对 + 隔离 A/B + 全量评测验证 + 版本标注”。
- **版本与口径**：当前版本为 `be2d1c1`（GitLab main，2026-12-27），官方平台评测 Accpted 2795.2799446436284（2026-12-27 09:33:00 提交，09:40:29 至 10:46:20 评测；nonLTP 1795.2799，LTP raw 20190，glibc 10158 / musl 10032 折算 1000，固定通过型 2094，六族性能 701.2799）；提交前本地全量门禁（opt7full）为 2795.5711、wall 2074 s，属本地非官网数据。历史平台版本为 `7ae8b5e` 的 Accpted 2794.12609742246（2026-12-24 12:39 提交，12:40:29 至 13:20:15 评测；nonLTP 1794.1261；LTP raw 20193）；历史组内Intel i5-12400 with shift=1 预验证 2793.9607。更早历史数据：v2318 `1508012` 本地官方 Docker 2771.08、独立评测节点 Docker 2806.76、WSL 2806.24、i9 裸机 2800.03；低速参考机 2715.04；N62 `3d0d780` 平台 2768.2949（组内Intel i5-12400 with shift=1 复现 2767.5545）；更早平台 2740.0622、2689.2060 等仅作历史记录。以上均为真实记录，不预测名次。
- **功能与兼容性**：按各组实际结果与 LTP 折算分求和。当前 `be2d1c1` 官方固定通过型与兼容性为 2094（basic 408、busybox 216、libctest 434、lua 36、LTP 1000）。

## 7. 结论

AI 工具在本项目中承担**加速理解、辅助定位、整理证据、审校文档与合规检查**的角色；所有内核设计、代码修改、验证与提交均由团队人工决策并对结果负责。通过“AI 辅助—最小复现—隔离 A/B—全量回归—文档同步”的闭环，AI 提高了研发效率，但没有降低正确性与证据标准。设计文档、软件工程规范与 AI 工具说明均遵循同一原则：可核对、可复现、版本与数据口径一致。

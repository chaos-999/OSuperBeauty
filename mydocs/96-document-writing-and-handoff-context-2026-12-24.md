# 文档撰写与交付上下文交接（含历史提示词、规范、经验、补充资料）

> 用途：给**新开的文档撰写智能体**独立交接。项目最终平台成绩已出：**Accpted 2794.12609742246**，最终代码 **GitLab main `7ae8b5e`**。本文件只用于**更新/审校/补全文档与交付材料**，默认不允许改内核代码、改测试、提交平台。
> 生成日期：2026-12-24。配套技术交接文档：`mydocs/95-2800.5-final-push-handoff-2026-12-24.md`、`mydocs/94-2794-final-analysis-and-cleanup-2026-12-23.md`。

---

## 1. 当前最终事实（写文档必须以此为准）

### 1.1 团队与交付信息

- 队伍名称：**超级美少女队**
- 学校：**中国人民解放军国防科技大学**
- 队伍成员：**陈浩男、张朔瑜、张佳安琪**
- 指导教师：**文艳军**
- 赛道：2026 年全国大学生计算机系统能力大赛-操作系统设计赛（中西部与华南区域赛-内核实现赛道）
- 仓库：`/home/OSuperBeauty`
- 最终内核版本：**v22-c5p1**，GitLab `main` = **`7ae8b5e`**（当前本地检出分支 `v2306-217-2715`，HEAD=`7ae8b5e`；本地 `main` 分支指针是旧的 `ee94160`，不要误用）

### 1.2 最终平台成绩（核对事实时的唯一最新成绩）

- 提交时间：**2026-12-24 12:39:00**
- 评测开始：`2026-12-24 12:40:29`
- 评测结束：`2026-12-24 13:20:15`
- 结果：**Accpted**
- 总分：**2794.12609742246**（约 2794.13）
- nonLTP：**1794.1261**
- LTP raw：**20193**（glibc 10151，musl 10042）；LTP 折算 **1000**（两 lib 各封顶 500）
- 固定通过型：basic 408 + busybox 216 + libctest 434 + lua 36 + LTP 1000 = **2094**
- 平台最终六族性能分（详细表）：
  - lmbench **272.65356230451687**
  - libcbench **149.88069278290536**
  - iozone **158.8900640790726**
  - iperf **47.43956477165757**
  - netperf **39.55278722692708**
  - cyclictest **31.70942625738011**
  - 性能合计 **700.126097**（加上固定 2094 = 2794.126097）
- 平台最终四列总分（glibc-la / glibc-rv / musl-la / musl-rv）：`5396.80628291108` / `5437.898306230744` / `5545.9237131818` / `5606.497795098834`
- 排行榜（2026-12-24 14:11:47 公开快照）：
  - 本队 **真实排名 2，官方排名 3**（官方第 1 为旧异常行“醉生梦”14330.7617，LTP 未按现行封顶，不具可比性）
  - 有效第一“做啥都队” **2794.8373**，差距 **0.7112**
  - 官方第二“做啥都队”，官方第三“超级美少女队”；Top20 门槛 2773.9848
- 平台源码/编译确认：提交源码对应 `7ae8b5e`；平台编译成功（日志以生成 `kernel-rv.asm/.sym` 正常结束）
- 证据路径：
  - `/tmp/opencode/official-2794/page.txt`（平台结果完整页面文本，含全部测试点明细）
  - `/tmp/opencode/official-2794/compile_out.txt`（平台成功编译输出）
  - `/tmp/opencode/rank_history/latest.csv`、`latest.json`、`rank_20261224-141046.json`
  - `/tmp/opencode/final-c5p1f-111-run/`（`7ae8b5e` 在 111 上按平台 1:1 `shift=1` 全量预验证：`rc=0`、`wall=1314s`、性能 699.9607、LTP raw 20193、busybox 54×4、0 panic）

### 1.3 历史成绩与历史版本（文档中保留时应明确标注“历史”）

- N62（commit `3d0d780`）平台：**2768.2949**（2026-12-23 13:11:39，nonLTP 1789.7349 + LTP 978.5601，LTP raw 18930）
- 111 `shift=1` 复现 N62：**2767.5545**（平台口径复现误差 -0.74）
- c5（commit `5a0e3b8`）111 `shift=1`：**2794.13**（性能 700.1268、LTP raw 20193、busybox 54×4）
- c5 217 `shift=3`：**2749.18**；c5 111 `shift=3`：2747.72
- 更早的文档数据（如 v2318 的本地 2771.08、111 Docker 2806.76、WSL 2806.24、i9 2800.03、平台 2740.0622 等）如果出现在旧版交付文档中，需核对后再决定保留为“历史记录”，**不能和最终平台 2794.1261 混写，也不能把本地/111 分写成平台分**

### 1.4 最终代码版本的关键事实（供文档技术章节更新）

在 v2318（`1508012`，2026-12-21）之后，最终 `7ae8b5e` 还包含（至少）：

- `3d0d780` N62：LA LTO、fs/socket/VFS 快路径等
- `730f29f` N64：socket 接收侧 COW 零拷贝
- `204f9ca` N66：inline str64 leaf cache + sys_close slow split
- `db9cde0` N67：修复并禁用不安全 negative dcache（`dc_put_neg` 不写、`dc_get` 忽略 `ino==0`），恢复 LTP raw 20193 与 busybox 54×4
- `5a0e3b8` c5：socket 接收侧零拷贝、pipe zero-copy、`user_pin_range` 2MiB 批量校验/pin、VM range replace、RV `copyout_resident` 跨页快路径、LA 关闭 pipe zc 小回退
- `7ae8b5e` c5p1：在 `kernel/fs/VFS_ext.c` 显式零初始化 `struct b68_useg us[2]`、`ds[2]`，修复平台 GCC `-Werror=maybe-uninitialized` 编译失败（旧 `5a0e3b8` 曾因此 Compile Error）
- 关键文件：`kernel/fs/pipe.c`、`kernel/net/socket.c`、`kernel/mm/vm.c`、`kernel/fs/VFS_ext.c`、`kernel/fs/ramfs.c`、`include/pipe.h`、`include/defs.h`
- 最终构建：GitLab main `7ae8b5e`；官方镜像 `zhouzhouyi/os-contest:20260510` 干净 `make all` rc=0；LA 无向量指令

---

## 2. 现有文档清单与当前状态（写之前先看）

### 2.1 `docs/` 下正式交付文档（当前都是 2026-12-22 的 v2，事实口径已落后）

| 文件 | 状态/问题 | 应该怎么处理 |
|---|---|---|
| `docs/OSuperBeauty_设计文档_v2.md/.docx/.pdf` | 开头仍写代码 main `1508012`、平台 2740.0622 等旧口径；主体基于 v2318 及之前 | 更新摘要、代码版本、最终平台成绩、5 阶段开发历程/提交数、最终优化与 N67/c5 内容、测试/性能章节、放弃方向；重新生成 docx/pdf |
| `docs/OSuperBeauty_软件工程规范与代码注释说明_v2.md/.docx/.pdf` | 开头写“当前内核 Git 提交 `1508012`，main `f1701d7`”；注释统计是旧工作树 | 更新代码版本 `7ae8b5e`、补充最终构建/编译警告教训、重新统计注释行数（若保留数字）、更新验证流程与合规检查；重新生成 docx/pdf |
| `docs/OSuperBeauty_AI工具使用说明_v2.md/.docx/.pdf` | 使用记录写到 2026-12-21/22，成绩数字旧；OpenCode 使用周期/工具说明可保留 | 更新最终阶段的 AI 协作记录（平台编译 error 排查、2794 验证、文档更新等）、版本/数据口径；不得编造工具版本；重新生成 docx/pdf |
| `docs/评测记录.md` | 仍写平台历史最佳 2740.0622 / 最近 2689.2060，代码 v2318 | 重写为最终记录：最终平台 2794.1261 Accpted；可选保留旧平台/本地记录并明确日期与版本；更新 111/本地复现口径、最终分组表、复现命令 |
| `docs/02_软件工程规范与代码注释说明.md`、`docs/03_AI工具使用说明.md` | 旧文件名/旧版副本，内容与 v2 不一致或重复 | 核对与 v2 的关系；README 要统一链接到最终文件，避免同时指向旧版和 v2 造成矛盾 |
| `README.md` | 仍写代码版本 v2318、平台历史 2740.0622/2689.2060、官方材料链接指向旧版（无 `_v2`）；演示视频链接还是占位符 | 更新版本/成绩/最终文档链接/构建与运行说明；视频链接按用户提供内容填写；保持与 docs 一致 |
| `NOTICE.md`、`LICENSE`、`LICENSE-GPL-2.0`、`Dockerfile` | 需要核对与最终代码/文档一致 | 只做核对与必要措辞更新，不要改变许可证语义 |
| `OSuperBeauty_开发总结报告.md` | 历史初赛材料 | 保留历史，不要覆盖；README 标明“历史材料” |
| `pre.pptx`、`docs/*_v2318.*` | 历史材料/历史版交付物 | 保留，不要删；若生成最终版，用新文件名或按用户指定命名，README 链接清晰 |

### 2.2 `mydocs/` 开发文档（很多，不必全读）

- **必读**：
  - `mydocs/95-2800.5-final-push-handoff-2026-12-24.md`：最终阶段交接（当前成绩、7ae8b5e、证据、111、监控、约束）
  - `mydocs/94-2794-final-analysis-and-cleanup-2026-12-23.md`：2794 阶段总结、2800.5 理论上限、技术深挖与候选结论
  - `mydocs/93-design-doc-review-v2318-2026-12-21.md`：**设计文档逐章复核与改写口径**（见第 4 节）
  - `mydocs/92-night-submitter-handoff.md`：自动提交器/平台登录/队列经验（历史）
  - `mydocs/91-local-optimization-handoff.md`：本地优化/FP 上下文等（历史）
  - `mydocs/90-all-work-record-2026-12-18.md`：139KB 历史全记录（慎读）
  - `AGENTS.md` 顶部 2026-12-24 记录：最终 2794.1261 + 7ae8b5e + 文档路径
- **项目早期手册/记录**：`mydocs/01-...` 至 `mydocs/89-...`（结构说明、调试记录、阶段报告；需要追溯具体 bug/优化时再查，不要整目录贴入上下文）
- **重要数据文件**：
  - `/tmp/opencode/floor_removed_remaining.md`：剔除永久 floor 后的 336 格明细
  - `/tmp/opencode/partial_score.py`、`/tmp/opencode/judge-icount/`：从串口计算各族分数
  - `/tmp/opencode/final-*`：各候选全量结果目录
  - 平台证据：`/tmp/opencode/official-2794/`、`/tmp/opencode/platform_compile_out.txt`、`/tmp/opencode/platform_submission_src.zip`

### 2.3 生成工具说明

- 历史 docx 编辑脚本：`/tmp/opencode/edit_doc.py`（python-docx，按旧路径 `~/OSuperBeauty/设计与开发文档/本队文档/区域赛文档.docx` 操作，且依赖旧文档结构和模板；**使用前必须检查路径并按当前 `docs/` 文件改写，不要直接无备份运行**）
- 现有 `docs/` 文档是 `.md`、`.docx`、`.pdf` 三件套；最终更新时必须保持三种格式内容一致，并验证文件能打开/无乱码；生成方式优先沿用团队已有工具或环境可用的 pandoc/libreoffice/python-docx，但不要凭空声称已验证某种命令可用

---

## 3. 文档书写规范与经验（历史沉淀）

### 3.1 写作硬规则（来自 AGENTS 与项目惯例）

1. **禁止用 `~` 表示区间**：任何用户回复、文档、报告里都不写 `02:00~05:40`、`10~30`、`0.5~1.2` 这类范围，会被前端渲染成删除线并粘连数字。一律用 `至`、`到`、`-`（如 `02:00-05:40`、`10-30`、`0.5-1.2`）或“约为”。路径 `~/...` 仅在代码/命令必要时保留。
2. **证据优先**：每个数字、结论都对应真实日志/输出/文件行；不编造测试结果，不把预测写成官方成绩，不夸大优化收益；被否决的负向结果也如实记录。
3. **环境与版本分别标注**：平台官方、本地官方 Docker、111 Docker（i5-12400，`-icount shift=1`）、217 慢机（Xeon E5-2420 v2）、WSL/i9 等所有分数必须标清环境和 commit；固定项 2094 不随宿主变化。
4. **输出截断与精简**：给用户/交接的报告通常 ≤15 行，只写结论 + 关键数字 + 证据路径；不要整份粘贴串口/大日志/差异；子 agent 提示要求“最终报告 ≤20 行；不要贴整份日志”。需要完整证据时落盘给路径。
5. **不改测试语义/输出**：不伪造 TPASS、不调整测试顺序、不过滤输出、不把范围外 LTP 塞进 test_pre；文档中描述的“性能优化”必须不改变 benchmark 行为。
6. **不写敏感信息**：平台账号、密码、SSO cookie、SSH 私钥、askpass 口令、浏览器 token 不进仓库或文档。
7. **版本/日期可追溯**：文档引用 commit/结果时写短哈希 + 日期；历史数据若保留，加“历史/旧口径”说明，避免和最新结果冲突。
8. **中文技术写作风格**：结构化标题、先结论后依据、表格对比、精确数字（可保留平台原始小数，或明确四舍五入位数）；术语统一（如 `-icount shift=1`、Accpted、LTP raw、固定通过型 2094、GitLab main）；不要混用“挑战/预测”口吻。

### 3.2 设计文档结构规范（`docs/OSuperBeauty_设计文档_v2.md` 现行骨架）

- 摘要 + 关键词
- 第 1 章 概述：项目背景与设计目标、设计思路、总体架构与模块划分、主要设计特点、开发历程、软件工程规范/团队分工/开源说明
- 第 2 章 代码组织与构建：目录结构、双架构边界、编译选项与构建配置
- 第 3 章 模块实现（M1 至 M8）：启动/陷入与硬件抽象、内存管理与 TLB、进程线程调度、文件系统与缓存、系统调用/Linux ABI、IPC/网络/I/O 多路复用、并发/同步/隔离、性能与稳定性工程
- 第 4 章 关键问题定位与解决（P1 至 P10）：现象、根因、修复、证据/提交
- 第 5 章 评测结果与性能分析（平台/本地/各宿主、分组、关键测试点）
- 第 6 章 工程实践与 AI 辅助/风险边界
- 第 7 章 总结与后续工作
- 附录（关键结构体/参数/表/索引）
- Markdown 中曾使用 `TABLE: 表 x-y ...` 与 `FIG: fig-xxx.png | 图 x-y ...` 约定（见现行 v2 md），生成 docx/pdf 时保持编号连续、图表标题一致

### 3.3 软件工程规范与代码注释说明结构

- 文档目的与适用范围
- 代码组织与模块边界（表）
- 命名与编码风格
- 代码注释规范（文件/模块、不变量/并发、算法/常数来源、历史故障；当前工作树统计与重点文件表）
- 锁、并发与内核红线（自旋锁/关中断禁止睡眠/缺页/文件 I/O；固定锁序；并发一致性；异常可恢复）
- 构建、测试与验证流程（官方镜像、`make all`、`-Wall -Werror`、`-O1` syscall 层、LA 无向量、全量 gate 23/23、0 panic、LTP 1000、证据留存）
- 文档规范与版本对应（设计文档与规范/AI 说明的分工）
- 若更新注释统计，必须重新统计当前工作树并注明命令/口径，不要复用旧 16.7% 数字而不核对

### 3.4 AI 工具使用说明结构

- 总体原则与边界：AI 不参与内核运行时；AI 输出需可复现/可验证；人工复核与责任；不伪造；账号/密钥/隐私边界
- 实际使用 AI 工具清单与版本、使用时间、方式、环节（现有记录中的 OpenAI Codex CLI v0.169.0、Aider v0.86.2、OpenCode v2.2.7 等；新增/更新必须真实，不猜测版本）
- 各开发环节使用矩阵（需求/走读/性能/审阅/文档/合规）
- 典型提示词与交互方式（见第 4 节模板）
- 典型使用案例（FP/FCC 根因、TCG 成本模型、平台/多宿主差异、设计文档复核、区域赛技术方案核对）
- 工作流程与人工把关、风险与数据口径、结论
- 版本/成绩口径必须更新到最终事实；旧记录标历史

### 3.5 评测记录规范

- 平台记录：赛道、队伍、最终提交时间/评测时间/verdict/总分/nonLTP/LTP raw/分组；旧记录若保留加日期和版本，明确不是最新
- 本地/111 复现记录：commit、镜像、命令、wall、panic/kerneltrap/deadline、评分口径
- 复现方式：官方镜像 `zhouzhouyi/os-contest:20260510`（RISC-V gcc 13.3.0、LoongArch gcc 13.2.0、QEMU 10.0.2），`docker build` / `docker run ... make all -j12`
- 正式交付材料对照表与 README 链接保持一致

### 3.6 经验教训（必须写进相关文档/避免重犯）

- 平台编译环境与本地官方镜像 GCC 诊断不完全一致：`5a0e3b8` 本地能编过但平台报 `kernel/fs/VFS_ext.c` 的 `-Werror=maybe-uninitialized`；最终 `7ae8b5e` 通过显式零初始化修复。工程规范/评审文档可把“局部数组显式初始化、跨环境编译验证”作为案例，但**不要写未经验证的平台编译器版本号**
- 平台按 latest 覆盖且疑似在评测开始时才拉 GitLab main（19:16 提交到 03:15 编译时拿到 19:32 才提交的 c5）；文档/交接中提醒“提交后到评测完成前不要改 main”
- 本地分数/吞吐并非平台真实成绩；必须同时给平台实测与 111 `shift=1` 预验证
- 2800.5 是理论绝对上限估算，不是现实可达目标；文档不得把 2794.1261 写成 2800 或承诺名次
- 旧版文档中出现过与实现矛盾的方向性错误（见第 4 节），修订时以源码/最终 commit 为准
- `~` 禁用规则、token 截断规则、证据落盘规则适用于所有文档与用户回复

---

## 4. 历史文档审校/写作提示词与经验（可直接复用）

### 4.1 历史实际提示词（来自 `docs/OSuperBeauty_AI工具使用说明_v2.md` 等）

- 设计文档评估：
  > 根据最新的内核重新评估项目文档（就是网页里面的设计文档），给出修正大方向的建议。
- 区域赛技术方案核对：
  > 做得不错，建议在 https://os.educg.net/ 进入中西部区域赛看看技术方案的具体要求进行一定的改动。
- 评分变化分析：
  > 分析昨晚的分数变化——晚上的测评机是不是能明显提分。
- 工作记录整理：
  > 将整个定位过程和解决方案写到 mydocs 下，遵循已有格式。
- 通用写作结构：`上下文 + 证据 + 约束 + 输出格式 + 验证要求`

### 4.2 深度审校提示词模板（适合新文档智能体）

```text
你是 OSuperBeauty 项目的技术文档审校专家。请只读检查当前仓库的以下文档：
- docs/OSuperBeauty_设计文档_v2.md
- docs/OSuperBeauty_软件工程规范与代码注释说明_v2.md
- docs/OSuperBeauty_AI工具使用说明_v2.md
- docs/评测记录.md、README.md、NOTICE.md、Dockerfile

对照事实基线（最终代码 GitLab main 7ae8b5e；平台最终 Accpted 2794.12609742246，2026-12-24 12:39:00 提交，12:40:29-13:20:15 评测；nonLTP 1794.1261；LTP raw 20193；固定项 2094；真实 rank 2/官方 rank 3），找出：
1. 与最终代码/成绩/版本矛盾的表述（给文件、章节、行号与源码/证据依据）
2. 仍停留在旧版本（1508012/f1701d7/v2318/2740.0622 等）的数据与结论
3. 重复旧文档、链接/文件名不一致、README 与 docs 不一致
4. 缺少的最终阶段改动（N67 negative dcache、c5 zero-copy/pipe/pin、7ae8b5e 编译修复等）
5. 需要保留为历史记录的内容（标注历史/旧口径）
输出：按优先级列出问题 + 可直接替换的改写口径；不要改内核代码、不要提交平台。最终报告不超过 20 行，详细清单落盘到 mydocs/。
```

### 4.3 历史审校经验（`mydocs/93-design-doc-review-v2318-2026-12-21.md` 核心，做最终版必须复核）

旧版设计文档曾有方向性矛盾，最终更新时要确保不再出现：

1. **FP/FCC 上下文**：不能写“不保存浮点”。当前实现有 `fprs[32]`、`fcsr`、LA 8 个 FCC 条件位、`fp_saved/fp_live`，两架构惰性 FP，fork/clone 复制、exec 清零；修复了 LA lmbench Pagefaults 负值和 iozone 浮点污染。
2. **编译选项**：不能写“统一 -O、不启 -O2”。当前基线 `-O2 -fno-strict-aliasing -fomit-frame-pointer`；整个 `kernel/syscall/*.c` 两架构强制 `-O1`（`-O2` 误编译 LTP statx03 kerneltrap）；RISC-V 选择性 `-O3` 白名单，LoongArch 小名单；RV 保留 `-mno-relax`；LTO/PGO/syscall -O2/global O3/-mno-relax 等均否决。
3. **TLB/ASID**：不能写“LA ASID 无效”。LA PGDL ASID 有效（v21.71 +2.7）；RV satp ASID 经实测无效（QEMU 写 satp 全刷）；更新 LA ASID + huge-TLB + fresh-PTE 直填的设计与边界（v2315 早期版本有负向，与 v2316/v2318 修订区分）。
4. **VMA 表**：不能写固定 `struct vma vmas[NVMA]` 内嵌。当前 `struct vma *vmas; int vma_cap` 动态 64 至 6144，BSS 约 258MB 降到约 82MB；vma_ensure 在相关路径扩容。
5. **时钟/中断/调度**：RV Sstc `stimecmp`；软件中断镜像 `kernel_ie`；RT 节流 LA sub-tick budget vs RV 连续 RT 约 1s；fresh boost LA=2、RV=200。
6. **新增设计**：b68 8MiB 窗口（8 slots）/orphan 丢弃；shared zero page `zero_map_anon_read`/COW；socket 小消息 resident copy/listener close 保留连接；pipe/socket/ramfs 预缺页驻留快路径；LA huge-TLB `la_image/la_dblock/LA_DBLOCK_SIZE=128KiB` 等；以及最终 N67/c5 的 negative dcache、receiving zero-copy、pipe zero-copy、pin batching。
7. **数据章节**：摘要/表 9-1/9-2/9-3/第 10 章/附录必须更新到最终 `7ae8b5e`、平台 2794.1261 和最终六族；历史版本数据加日期/环境标签；保留负结果列表并诚实解释（`cbo.zero`、UP 去原子锁、tick/timer 精简、完整 TCP、UDP 重排、LA 一次性定时器、LTO/PGO/global O3/syscall O2/-mno-relax、v2315 early huge-TLB 等）。
8. **设计文档主线**：正确性护城河（FP/FCC、TLB、锁内不得缺页/IO、资源上限）优先；用 QEMU TCG 成本模型串联性能章节；不扩展赛道（单 hart、回环网络、薄 VFS + ext4/ramfs）；所有数字标环境版本。

### 4.4 Codex / Aider 审阅提示词风格（若需要外部只读审阅）

- Codex（只读独立性能审阅）风格：说明环境（xv6-derived kernel, RISC-V 64 + LoongArch 64, QEMU TCG, 1G, 7200s cap），要求按 `file/function` 给出可验证优化、受影响评分家族、估计收益与风险，明确区分真实内核工作与 benchmark 伪影，指出硬上限；输出 markdown ≤60 行。
- Aider（风险审计）风格：给它未提交 diff/候选改动，要求审查锁、页表/COW、调度、futex、trap/exec、O(NPROC) 扫描、页引用锁、RT 节流等；列出 `file:line`、受影响测试、预期收益、风险、最小补丁；**禁止 benchmark filtering/reordering/calibration**；输出建议不改文件。
- 任何 AI 输出必须经源码核对、最小复现/隔离 A/B、111 全量 gate 后才可写进文档或代码；文档里的 AI 辅助说明也遵循“真实使用、真实验证”。

---

## 5. 交付合规核对清单（来自区域赛技术方案/历史复核）

1. 代码与注释：源码头声明、模块/锁/异常路径注释、无敏感信息、无运行时 AI 依赖
2. 编译文件：`Dockerfile` 基于官方镜像 `zhouzhouyi/os-contest:20260510`，能从干净仓库构建 `kernel-rv`/`kernel-la`；构建命令与 README 一致
3. 设计文档：覆盖设计思路、模块 M1-M8、关键问题 P1-P10、性能分析、AI 说明摘要（§6.4 同源摘要）、开源组件说明
4. 软件工程规范与代码注释说明：结构/命名/注释/锁红线/构建测试/统计/文档版本对应
5. AI 工具使用说明：工具、版本、时间、用途/环节、提示词、验证与人工把关、边界；不与实际使用记录矛盾
6. 评测记录：最终平台结果 + 本地/复现方式 + 版本/时间，数据口径清楚
7. README：版本、成绩、材料链接、构建/运行、演示视频入口、第三方组件与许可证
8. 开源合规：`NOTICE.md`、`LICENSE`、`LICENSE-GPL-2.0`、第三方组件列表与源码头声明
9. 所有 `.md/.docx/.pdf` 三件套内容一致，文件名/版本号统一，不留下失效链接或自相矛盾旧口径

---

## 6. 推荐给新文档智能体的交接提示词（可直接复制）

```text
你是 OSuperBeauty 内核项目的文档交付智能体，只负责文档与交付材料的更新/审校/生成，不修改内核源码、不改测试、不操作平台提交。

先完整读取（按顺序）：
1. /home/OSuperBeauty/mydocs/96-document-writing-and-handoff-context-2026-12-24.md
2. /home/OSuperBeauty/mydocs/95-2800.5-final-push-handoff-2026-12-24.md
3. /home/OSuperBeauty/mydocs/94-2794-final-analysis-and-cleanup-2026-12-23.md
4. /home/OSuperBeauty/mydocs/93-design-doc-review-v2318-2026-12-21.md
5. 当前文档：docs/OSuperBeauty_设计文档_v2.md、docs/OSuperBeauty_软件工程规范与代码注释说明_v2.md、docs/OSuperBeauty_AI工具使用说明_v2.md、docs/评测记录.md、README.md、NOTICE.md、Dockerfile
（AGENTS.md 很长，只看顶部最新记录和相关 grep 结果）

最终事实基线（不得写错，不得把估算写成官方分）：
- 最终代码：GitLab main = 7ae8b5e（v22-c5p1），当前分支 v2306-217-2715，HEAD=7ae8b5e；不要误用本地旧 main ee94160
- 最终平台成绩：2026-12-24 12:39:00 提交，12:40:29-13:20:15 评测，Accpted，总分 2794.12609742246
- nonLTP 1794.1261；LTP raw 20193（glibc 10151 / musl 10042），LTP 折算 1000；固定通过型 2094
- 最终六族：lmbench 272.6536、libcbench 149.8807、iozone 158.8901、iperf 47.4396、netperf 39.5528、cyclictest 31.7094
- 排名：2026-12-24 14:11:47 快照，真实 rank 2 / 官方 rank 3（官方 rank 1 是旧异常“醉生梦”），有效第一 2794.8373，差 0.7112
- 最终代码在 v2318 后还含 N64 接收零拷贝、N66、N67 negative dcache 修复、c5 socket/pipe zero-copy + pin batching + RV copyout_resident，以及 7ae8b5e 的 VFS_ext.c 数组零初始化修复
- 最终证据：/tmp/opencode/official-2794/{page.txt,compile_out.txt}、/tmp/opencode/rank_history/latest.csv|json、/tmp/opencode/final-c5p1f-111-run/

文档规范与红线：
- 禁止用 ~ 表示区间（改写成“至”“-”“到”），避免前端删除线
- 所有数据必须标环境与版本；平台官方分、111 Docker（shift=1）、本地官方、217、WSL/i9 分开写；历史成绩必须标历史/日期/commit，不能与 2794.1261 混淆
- 禁止编造数据/版本/测试结果；禁止伪造 TPASS/改测试语义/改镜像；不要写平台密码/cookie/私钥
- 文档输出保持简洁、证据路径明确；给用户的交接报告不超过 20 行，详细内容落盘
- 更新 md 时必须同步生成/校验 docx 与 pdf，三份内容一致；不要直接无备份运行 /tmp/opencode/edit_doc.py（它路径和结构是旧的）
- 保留旧版/历史材料不要删除；若保留旧平台 2740.0622 等，必须明确标为历史记录

本轮任务：
1. 先只读检查现有文档与最终事实之间的矛盾和过期处，输出问题清单（文件、章节/行号、依据）
2. 按最终事实更新 README、docs/评测记录.md、设计文档、软件工程规范说明、AI 工具使用说明；重点修正文档 93 列出的方向性旧口径，并补充最终阶段改动与 2794.1261 成绩
3. 保持团队/成员/指导教师/开源许可/NOTICE 等信息准确；核对所有交叉引用与文件名链接
4. 生成/更新对应 docx/pdf 并核对三格式一致，若工具不可用或需要用户决定文件名/视频链接，先报告阻塞点，不要猜测
5. 不要修改 kernel/、include/、boot/、Makefile 或任何内核提交，不要提交平台；只做文档工作
```

---

## 7. 快速文件索引

- 本文件：`mydocs/96-document-writing-and-handoff-context-2026-12-24.md`
- 技术交接：`mydocs/95-2800.5-final-push-handoff-2026-12-24.md`
- 2794 分析：`mydocs/94-2794-final-analysis-and-cleanup-2026-12-23.md`
- 设计审校：`mydocs/93-design-doc-review-v2318-2026-12-21.md`
- 最终事实/证据：`/tmp/opencode/official-2794/`、`/tmp/opencode/rank_history/`
- 旧交接参考：`/tmp/opencode/HANDOFF_10K.md`（历史，目标 2760 阶段，事实已过期，只作风格/结构参考）、`mydocs/92-night-submitter-handoff.md`、`mydocs/91-local-optimization-handoff.md`
- 正式交付文档目录：`docs/`；历史开发记录：`mydocs/`

# 评测与指令分析证据索引（2026-12-24）

本目录归档设计文档引用的关键原始证据、逐格分析数据与可复算脚本：

- `official-2794-page.txt`：平台最终评测结果页面文本（7ae8b5e，2794.12609742246）。
- `official-2794-compile_out.txt`：平台成功编译输出。
- `rank_20261224-141046.json`：2026-12-24 14:10:46 排行榜快照（当时真实 rank 2 / 官方 rank 3）。
- `rank_20261224-213311.json`：2026-12-24 21:33:11 排行榜快照（真实 rank 6 / 官方 rank 7）。
- `final-c5p1f-111-run/os_serial_out_{rv,la}.txt`：最终 `7ae8b5e` 在组内Intel i5-12400 with shift=1 下的双串口预验证日志（历史目录仅保留串口文件，评分由 `partial_score.py` 逐格计算）。
- `final-ic-prof-111-run/os_serial_out_{rv,la}.txt`：同代码仪表化全量运行的双串口（`ic-prof`，trap 入口出口计时与 trap 计数）。
- `gen_user_kernel_336.py`：生成 336 格分析表的脚本；运行 `python3 gen_user_kernel_336.py` 会读取本目录下的 `final-c5p1f-111-run/`、`final-ic-prof-111-run/`、`judge-icount/`、`partial_score.py`，重新生成 `user_kernel_336.md` 与 `user_kernel_336.xlsx`。
- `user_kernel_336.md`、`user_kernel_336.xlsx`：336 个非死格逐格用户态/内核指令、基线转换、理论上限与内核功能分类表；与表 5-4 主值逐格对应。
- `floor_removed_remaining.md`：56 个 floor 格不可达清单（lmbench 8 个、libcbench 48 个）及 392 格剔除分析；用于复核表 5-4 的理论上限基数。
- `platform_submission_history.csv`：43 条平台提交历史（来源 `mydocs/97-platform-submission-history-2026-12-24.csv`）。
- `history_environment_summary.md`：表 5-2 历史环境条目（shift=3 与 without shift）的分数与环境摘要；历史原始串口未随仓库归档，来源为 `docs/评测记录.md` 与 `mydocs/95`。

## 复算命令

```bash
cd docs/evidence
python3 gen_user_kernel_336.py
python3 partial_score.py final-c5p1f-111-run/os_serial_out_rv.txt final-c5p1f-111-run/os_serial_out_la.txt
```

脚本输入与输出校验：`user_kernel_336.md` 的 336 行与 `user_kernel_336.xlsx` 的 337 行（含表头）在重新运行后保持一致；`gen_user_kernel_336.py` 当前使用归档的 `final-c5p1f-111-run` 与 `final-ic-prof-111-run` 串口，不依赖 `/tmp/opencode` 路径。

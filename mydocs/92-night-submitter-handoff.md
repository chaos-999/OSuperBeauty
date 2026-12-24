# 凌晨自动提交器交接文档（2026-12-19）

## 1. 用途与当前状态
- 目标：在低负载窗口（历史经验：01:00 至 07:30，或早八 08:00 至 08:30）自动检查平台空闲后提交 GitLab `main`，避免在慢机/拥挤队列浪费提交，并在出分后记录 verdict 与停止。
- 平台地址：`https://course.educg.net`（提交）与 `https://os.educg.net/#/`（SSO）。
- 平台最新官方成绩（此前记录）：**2720.7396，rank 16**，由 v2240/v21.83 取得。
- 当前 GitLab/main：`ee94160`（v21.84 = 代码 v2263），217 live-score 2711.99，本地 2757.82；v2302/v2303/v2304 尚未提交平台。
- **SSO 状态**：上次检查 `auth.educg.net` 会话过期，需要用户人工登录刷新。恢复前不能提交。
- **当前 cron 未启用凌晨自动提交器**：上次达到 2720 后已移除 `night_window_submit.sh` 的 cron 行；如需重启见第 4 节。
- 注意平台按 latest 提交覆盖显示分；当前 main 提交可能覆盖 2720.74，必须确认新 main 已通过双口径且值得提交后再推送/提交。

## 2. 相关脚本与文件
| 路径 | 作用 |
|---|---|
| `/mnt/data/opencode/automation/auto_submit.py` | 主自动提交循环：等待窗口、检查平台状态与全榜最近提交、触发 `probe_once.py` 提交、轮询结果、写日志，达到 `--stop-at` 后停止 |
| `/mnt/data/opencode/automation/night_window_submit.sh` | cron 保活包装脚本：若已有 `auto_submit.py --window` 进程则退出，否则 setsid 启动一个窗口提交器 |
| `/tmp/opencode/probe_once.py` | 唯一允许点击平台提交按钮的脚本，命令：`status`、`dry-run`、`probe`、`real`、`wait-idle`、`activity`；`probe`/`real` 必须显式 `--yes`；`real` 有冷却检查 |
| `/mnt/data/opencode/automation/refresh_session.py` | 通过本机 Chrome CDP 打开 `os.educg.net` 并点击赛道卡片恢复 `course.educg.net` SSO；失败时表示需要用户重新登录 |
| `/mnt/data/opencode/automation/cdp.py` | 连接 `127.0.0.1:9222` 的本地浏览器 CDP 封装 |
| `/mnt/data/opencode/automation/window_submit.py`、`overnight_submit.py`、`submit_v2137.sh` | 历史/替代提交脚本，使用前确认与当前接口和参数兼容 |
| `/mnt/data/opencode/automation/keep_services.sh` | 当前 cron 每 5 分钟保活页面/服务（不负责提交） |
| `/mnt/data/opencode/automation/watchdog.py`、`run_watch.py` | 评测运行监控/看门狗相关脚本 |
| `/mnt/data/opencode/logs/auto_submit.log` | 自动提交器结构化事件日志（start、跳过原因、提交、分数、停止） |
| `/mnt/data/opencode/logs/auto_submit.out` | `night_window_submit.sh` 启动守护脚本的 stdout/stderr |
| `/tmp/opencode/auto_submit.state.json` | 自动提交器状态（提交次数、时间等） |
| `/tmp/opencode/auto_submit.lock` | 单实例锁 |
| `/tmp/opencode/probe_actions.log` | `probe_once.py` 操作日志（状态、点击提交、取消验证、real 记录） |
| `/tmp/opencode/submit_state.json` | 最近提交状态/活动快照 |

## 3. 关键参数与行为（务必按需修改）
`night_window_submit.sh` 当前内置参数：
```sh
python3 auto_submit.py --window 01:00-07:30 --gap 30 --poll 120 \
  --max 3 --stop-at 2705 --recent 10 --low-score 2500 --low-frac 0.5 --ignore-running
```
- `--window 01:00-07:30`：窗口内才允许提交。
- `--gap 30`：我们自己的两次提交至少间隔 30 分钟；全榜其他队伍也通常需静默 30 分钟才提交。
- `--poll 120`：状态轮询秒数。
- `--max 3`：最多尝试次数。
- `--stop-at 2705`：平台分达到该值后写 `target reached existing` 并停止。**下次目标应改为实际目标分（如 2720）**。
- `--recent 10 --low-score 2500 --low-frac 0.5`：最近 10 支队伍中低分队伍超过 50% 时，允许绕过全榜 30 分钟静默（如需严格安静窗口可设 `--low-score 0 --low-frac 1.0`）。
- `--ignore-running`：目前代码只忽略已知旧的手动取消残留状态 `submit_time == "2026-12-15 19:04:50"`，**不会忽略真实排队中的新任务**；不要误解为忽略任意 running。
- `auto_submit.py` 的 `parse_submit_time` 参考平台排行榜/状态页提交时间，重启不会重复提交；每轮最多等待结果并写日志；出分后按 `--stop-at` 决定停止或按条件重试。
- `probe_once.py` 的 `probe` 流程会先验证提交弹窗，再点击提交并在可取消时取消（用于验证额度）；`real` 是正式提交。两者都要求 `--yes`。

## 4. 启用/禁用方式
确认 main 已推送且 `refresh_session.py` 正常后，临时启用（不要未经确认改 cron）：
```sh
# 检查/恢复 SSO（失败必须等用户人工登录）
python3 /mnt/data/opencode/automation/refresh_session.py
# 手动查看状态
python3 /tmp/opencode/probe_once.py status
# 启动窗口自动提交器（前台调试可先看日志）
/mnt/data/opencode/automation/night_window_submit.sh
```
cron 推荐行（如确认启用）：
```cron
*/10 0-7 * * * /mnt/data/opencode/automation/night_window_submit.sh
```
停止自动提交：
```sh
# 先查精确 PID，再 kill，不要用模糊的父子批量 kill
pgrep -af 'auto_submit.py --window'
# 删除 crontab 中 night_window_submit.sh 行并确认无残留 auto_submit 进程
crontab -l
```
提交前额外确认：
1. `git -C /home/OSuperBeauty status --short` 与 `git log -1 --oneline`；确认 main 指向已验证提交并已 push GitLab remote。
2. 候选必须通过官方构建/本地或 217 gate（Accpted、23/23、0 panic/kerneltrap/deadline、wall<7200）。
3. 不要在平台显示正在评判时重复提交；不要同时存在多个 `auto_submit.py` 实例（`night_window_submit.sh` 会检查，但启动前仍应 `pgrep` 确认）。
4. 提交后每 10 至 15 分钟或在关键节点查看 `auto_submit.log`、`probe_actions.log` 与平台排行榜；记录 `submit_time`、队列前 N 个、verdict、分数、wall。
5. 达到目标分后立即停止自动提交并从 cron 移除保活行，避免新提交覆盖 latest 显示分。

## 5. 队列/平台观察备忘
- 提交弹窗读取真实队列数的方法：`probe_once.open_modal(c)` 打开弹窗后，在 `iframeModal.contentDocument` 点击 `[onclick*="cgcode_closable_click"]` 展开控制台，读取 `#showmessageFRAME.contentDocument.#result.innerText`；文本会显示“前面还有 N 个评测任务”或“已经成功提交，正在评判...... / 正在准备运行......”。队列约 6 个/小时。
- 低负载窗口：凌晨 01:00 至 07:30；08:00 至 08:30 队列常为空、出分快，也是好窗口。白天/拥挤队列会掉 10 至 40 分，不应作为成绩依据。
- 单次结果响应等待：`probe_once` 可用 `wait-idle`；自动提交器日志含 submit_registered/result_timeout；评测 wall 超过 60 分钟记黄灯、超过 120 分钟记红灯（可能被 timeout 截断，结果不作准）。
- 证据留存：平台结果目录如 `/tmp/opencode/official-<score>/`（status.txt、rank.json、auto_tail.txt）；所有提交动作日志在 `/tmp/opencode/probe_actions.log` 与 `/mnt/data/opencode/logs/auto_submit.log`。

## 6. 已知风险与做法
- **SSO 过期是首要阻塞**：`refresh_session.py` 必须确认页面显示“欢迎回来”与队伍名；如果落到 `auth.educg.net` 登录页，停止自动提交并让用户人工登录，不要反复尝试点击。
- **不要用失败解释代替检查**：先看日志里的 skip 原因（窗口、running、全榜 gap、低分 bypass、冷却），再决定是否调整参数。
- **提交内容由平台克隆 GitLab main 决定**：本地工作树改动不会自动进入提交；切错分支或未 push 会导致提交旧代码。
- **本交接文档不包含平台密码/SSO cookie**；浏览器登录态由本机 CDP 会话保存。
- 操作者沟通与日志遵守项目规则：报告精简、命令截断输出、禁止用 `~` 表示区间、清理进程只用精确 PID 或脚本名。

## 7. 平台登录过程（2026-12-19 实测流程）
1. 本机通过 Chrome CDP（`http://127.0.0.1:9222/json`）操作页面；`automation/cdp.py` 提供 `nav(eval/shot)`。
2. 打开 `https://os.educg.net/#/`；若页面文本含“欢迎回来”或“陈浩男”，说明 os.educg.net 主站登录态存在。
3. 点击卡片 `div.ant-card-meta-title` 中包含“中西部与华南区域赛-内核实现赛道”的元素，再点击文本为“进入初赛”的元素。
4. 如果跳到 `https://auth.educg.net/views/login?...`，说明 CGSSO 会话过期，需要在登录页登录：
   - 字段 id：`username`、`password`、`captcha_code`。
   - 账号：用户提供的账号（不要写入仓库）；密码只从用户处获取，不要写入文档或提交到 Git。
   - 验证码接口：`GET https://auth.educg.net/api/auth/captcha`，返回 JSON `{ok, session, image}`；`image` 是 base64 GIF，页面显示在 `.captcha-image-wrap img`（`img[2]`），160x60，通常 6 位，带噪声点/横线和波浪扭曲。
   - 页面表单通过 Vue 绑定，填入字段时需用原生 input value setter 并派发 `input` 和 `change` 事件；然后点击“立即登录”。
   - 也可以直接 `POST https://auth.educg.net/api/auth/?<当前登录页 location.search>`，FormData 字段：`captcha_session`、`captcha`、`username`、`password`。验证码错误返回 `{"ok":false,"code":"CAPTCHA_REJECTED","message":"验证码错误","retryable":true}`；同一 `captcha_session` 在错误后仍可继续尝试，但不要滥用或暴力穷举。
5. 登录成功返回 JSON `{"ok":true,"redirect":"https://os.educg.net/auth/authcallback.out?code=...&state=..."}`；必须在浏览器中访问该 redirect URL，等待落回 `https://os.educg.net/#/`，此时页面显示“欢迎回来！陈浩男”。
6. 再用 `python3 /mnt/data/opencode/automation/refresh_session.py` 验证能否进入 `course.educg.net` 提交页；如果脚本卡住，不要盲目重跑，先检查当前 CDP 页面 URL/加载状态。2026-12-19 本次登录 API 已成功且已访问 callback 到 os.educg.net，但 `refresh_session.py` 随后超时，**course 提交页的最终会话状态尚未确认**，恢复前先跑 `python3 /tmp/opencode/probe_once.py status`。

## 8. 网页/提交器使用教程
- 查看当前登录/提交状态：`python3 /tmp/opencode/probe_once.py status`。
- 打开提交弹窗做只读检查：`python3 /tmp/opencode/probe_once.py dry-run`（不提交）。
- 读取排队数：打开提交弹窗后展开控制台（点击 `[onclick*="cgcode_closable_click"]`），读取 `iframeModal.contentDocument` 内 `#showmessageFRAME` 中 `#result` 的文本：
  - “已经成功提交，正在排队等待评判......, 前面还有 N 个评测任务”表示排队中；
  - “正在准备运行......”或“已经成功提交，正在评判......, 请稍等”表示评测中。
- 正式提交只能通过 `python3 /tmp/opencode/probe_once.py real --yes`（或 `auto_submit.py` 调用），提交前确认 main 已推送、构建 gate 通过、无正在评判任务、SSO 有效。
- 提交后看 `/tmp/opencode/probe_actions.log` 与 `/mnt/data/opencode/logs/auto_submit.log`，并每 10 至 15 分钟检查平台排行榜；达到目标分立即停止自动提交器并从 cron 移除保活行。
- 任何敏感信息（密码、cookie、session）不要写入文档、日志或 Git；浏览器登录态由本机 CDP 会话持有。

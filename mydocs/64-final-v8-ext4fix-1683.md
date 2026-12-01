# final-v8-ext4fix 本地全量 1683（2026-12-01）

本分支保存跑到 17/17、无 panic 的稳定内核，不是新的官方最高分。

## 结果

```text
verdict  Accpted
score    1683.9732085062851
wall     1h13m52s
groups   17/17 RV + LA
panic    0
kill     RV/LA 各 2 次
```

内核：

```text
rv df0d1f47b0348b54415e61ac5c34a97599a4e543253f55dc5716f79d4958695a
la 82c377de1084565514e4b84ed9e166a1511fe8c48aee370626a1d1352b2e6a29
```

包含：

- pipe 批量拷贝
- wakeup 无锁预筛 + sleep 先发布 state
- LA cyclictest T2–T7 / 小 shell-init boost
- lwext4 P0/P1 bcache 保护（on_lru / refctr / readlink flush）

## 关键时间

```text
RV lmbench   glibc 8m21s + musl 10m55s = 19m16s
LA cyclictest glibc 2m12s + musl 52s
RV LTP       musl 11m13s + glibc 12m59s
LA LTP       musl 14m17s + glibc 10m01s
```

## 说明

- 官方最高分仍是 WSL `final-v7-watchdog` 1705（ef59/1a93）。
- 本分支的 1683 是本地 host 的全量验证，分数低于 1705 主要因为本地 lmbench/libcbench 波动。
- 新加入的 `statfs(43)/fstatfs(44)` + libctest-glibc group 候选
  （rv 3e5ca455 / la 60c116c1）**不在本提交**，尚待全量验证。

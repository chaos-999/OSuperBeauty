# 第三方组件、参考项目与开源合规说明（NOTICE）

OSuperBeauty 在以下开源项目与往届参赛作品的基础上开发。本文件与 `README.md`、设计文档第 1.6 节共同构成项目的开源归属说明；涉及第三方代码的源文件头部保留原始版权与许可证声明，本队新增/修改的代码以项目整体许可证分发。

| 来源 | 许可证/性质 | 仓库中的位置与复用内容 | 本队主要修改 |
|---|---|---|---|
| [xv6-riscv](https://github.com/mit-pdos/xv6-riscv) | MIT（见 `LICENSE`） | 进程表、sleep/wakeup、自旋锁、trapframe、trampoline 骨架 | 非 KPTI 单页表、内核栈直映、位图调度器、fork/clone/信号/futex、双架构统一 |
| [xv6-loongarch-exp](https://github.com/SKT-CPUOS/xv6-loongarch-exp) | 开源（见上游仓库） | LoongArch 入口、DMW、页表与中断初始化 | 重写陷入/返回与定时器，加入 TLB refill 与 ASID/huge-TLB 路径 |
| [SpringOS](https://gitlab.eduxiji.net/educg-group-36002-2710490/T202510558995330-264) | 2025 年参赛作品（见上游仓库） | 模块化内核架构与部分实现 | 针对评测集的性能/兼容性重构、VMA/页表/调度/文件系统改进 |
| [cabbageOS](https://gitlab.eduxiji.net/T202410487992456/cabbageos) | 2024 年参赛作品（见上游仓库） | VFS 抽象与 ext4 集成思路 | 重写 inode/file 操作表，加入 dcache、bind 挂载、ramfs、procfs |
| [xv6-vf2](https://github.com/michaelengel/xv6-vf2) | 开源（见上游仓库） | VisionFive2 启动与 PLIC 布局 | 作为编译期平台分支，与 QEMU virt 共用主体代码 |
| [network-for-xv6-riscv](https://github.com/wusskk/network-for-xv6-riscv) | 开源（见上游仓库） | socket 结构与缓冲区思路 | 重写回环 TCP/UDP/AF_UNIX，1 MiB 环、32 KiB UDP 队列与边沿唤醒 |
| [lwext4](https://github.com/gkostka/lwext4) | 源文件头保留 BSD 风格/GPL-2.0 声明；本仓库整体按 GPL-2.0 分发 | `kernel/fs/lwext4/` 与 `include/fs/ext4/` 的 ext4 实现 | 适配 4 KiB 块设备、关闭 journaling、写穿透、orphan 丢弃与 inode 生命周期修复 |

## 许可证

- 本仓库整体（包含基于 lwext4 的代码）按 **GPL-2.0** 分发，完整文本见 `LICENSE-GPL-2.0`。
- `LICENSE` 保留 xv6-riscv 的 MIT 许可文本，用于 xv6 衍生部分。
- 第三方组件各自文件头中的版权与许可声明继续有效；如需使用/分发，请同时遵守对应上游许可证。

## 备注

- 内核运行时不包含任何 AI 模型、外部 API 调用或在线依赖；AI 工具仅用于研发与文档辅助，详见 `docs/OSuperBeauty_AI工具使用说明_v2.md`。

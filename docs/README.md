# MyOS 阶段架构与工程设计文档

本目录存放 **MyOS** 每个开发阶段的完整架构说明、设计权衡、代码拆解、先进思想与排错复盘。

## 强制工程规范（Standing Rule）

> **每完成一个 Phase，必须同步编写对应的 `docs/phaseN.md`，否则该 Phase 不视为完成。**

每份阶段文档必须包含以下 6 个核心章节：
1. **我们为什么要做这个 Phase**（Motivation）
2. **为什么这样设计**（Design Rationale & 与传统/教学简化方案的对比权衡）
3. **整体架构与关键数据流**（**严禁使用 ASCII 文本字符画/框图**；架构、数据流、时序与状态机必须使用 **Mermaid 矢量图** `flowchart` / `sequenceDiagram` / `stateDiagram-v2`，内存/栈/磁盘布局使用结构化 **Markdown 表格**）
4. **核心代码实现拆解**（精确的文件路径、结构体、函数、不变量与寄存器/内存布局）
5. **运用了哪些现代先进思想**（借鉴自 Linux / xv6 / Fish / RISC-V 规范等的工程思想）
6. **踩过的坑与验证方式**（真实遇到的 Bug、根因、修复及 QEMU / GDB / `e2fsck` 验证结论）

---

## 文档索引

| 阶段 | 文档 | 核心主题 | 状态 |
| :--- | :--- | :--- | :---: |
| **Phase 0** | [phase0.md](./phase0.md) | S-Mode 点火起飞、OpenSBI 交接、`linker.ld` 与 NS16550A UART | ✅ |
| **Phase 1** | [phase1.md](./phase1.md) | Trap 异常/中断向量、OpenSBI `TIME`/`SRST`、PLIC 与调试控制台 | ✅ |
| **Phase 2** | [phase2.md](./phase2.md) | DTB 设备树解析、位图 PMM、Sv39 三级页表（W^X + 直映）与 `kmalloc` | ✅ |
| **Phase 3** | [phase3.md](./phase3.md) | 类 Linux `task_struct`、`switch_to`、自旋锁、抢占式 RR 调度与原子睡眠/唤醒 | ✅ |
| **Phase 4** | [phase4.md](./phase4.md) | 双态 `sscratch` Trap、每进程页表、VFS、`initramfs`、ELF64 与 U-Mode 系统调用 | ✅ |
| **Phase 5** | [phase5.md](./phase5.md) | POSIX 管道、可写 `tmpfs`、信号、VirtIO-Blk MMIO v2 与可读写 Ext2 | ✅ |
| **Phase 6** | [phase6.md](./phase6.md) | SOTA Linux ABI：PMM 引用计数、CoW `fork`、惰性 RV64D FPU、static-PIE + `auxv` | ✅ |
| **Phase 7** | [phase7.md](./phase7.md) | 现代 Linux TTY 行规程、阻塞 `ppoll`/`pselect6`、自研 `binary` Shell 与 `sysmon` TUI | ✅ |
| **Phase 8** | [phase8.md](./phase8.md) | 多核 SMP（`-smp 4`、OpenSBI HSM、`tp` Per-CPU、IPI 与 RFNC 远程 TLB Shootdown） | ✅ |
| **Phase 9** | [phase9.md](./phase9.md) | 完整 Ext2 嵌套目录/CRUD、LRU Block Cache（98.4% 命中率）与动态 `/proc` 可观测性 | ✅ |
| **Phase 10** | [phase10.md](./phase10.md) | VirtIO-Net MMIO v2 网卡、自研 TCP/IP 协议栈、POSIX Socket 与 `ping`/`nc`/`wget` | ✅ |

---

## 相关文档

- [项目总览与快速开始](../README.md)
- [分阶段开发计划书](../PLAN.md)

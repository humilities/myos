---
description: MyOS (riscv64) development invariants, self-built SOTA philosophy, and mandatory Phase documentation rules
---

# MyOS 开发规范与工程约束

## 1. 项目定位
- **目标架构**：RISC-V 64 (`RV64GC`)，运行于 QEMU `virt` + OpenSBI（S-Mode 入口 `0x80200000`）。
- **系统风格**：现代类 Linux / POSIX 宏内核。
- **产品方向**：**终端优先 / 无头极致体验（Terminal-First / Headless）**——不追求 GUI / Framebuffer，专注内核硬实力与终端生产力。

## 2. 真正的 SOTA 原则
- 这里的 **SOTA** 是指**借鉴顶级系统（Linux / Fish / xv6 / seL4）的杰出架构与工程思想，用自己的代码从零实现**，而不是搬运第三方现成工具充当主力。
- MyOS 的官方自研主力 Shell 是 **`/bin/binary`**（`user/binary.c`），彩色仪表盘是 **`/bin/sysmon`**（`user/sysmon.c`）。
- Alpine BusyBox 1.38.0 仅作为可选的 **Linux `riscv64` ABI 兼容性基准测试**，不得被表述或定位为 MyOS 的主力 Shell。

## 3. 强制阶段文档规范（完成 Phase 前必做）
每完成一个 Phase，**必须**同步完成以下文档更新，否则该 Phase 不视为完成：
1. 新增 `docs/phaseN.md`，必须包含以下 6 个章节：
   - 我们为什么要做这个 Phase（Motivation）
   - 为什么这样设计（Design Rationale & 权衡对比）
   - 整体架构与关键数据流（**严禁使用 ASCII 文本字符画/框图**；架构、数据流、时序与状态机必须使用 **Mermaid 矢量图** `flowchart` / `sequenceDiagram` / `stateDiagram-v2`，节点标签含特殊字符时加双引号且不使用 HTML 标签；内存/栈/磁盘布局使用结构化 **Markdown 表格**）
   - 核心代码实现拆解（精确文件路径、结构体、函数、不变量）
   - 运用了哪些现代先进思想
   - 踩过的坑与验证方式（真实 Bug 根因与 QEMU / `e2fsck` 验证结论）
2. 同步更新 `docs/README.md`、`PLAN.md`、`README.md` 中的进度与链接。

## 4. 构建、验证与 Git 纪律
- **编译标准**：保持 `-Wall -Wextra -Werror` 零警告、零错误（`make clean && make`）。
- **WSL2 验证**：在 WSL2（`/mnt/d/c/myos`）运行 QEMU 实测（Ubuntu 26.04 中 QEMU 包名为 `qemu-system-riscv`），确认无 `unsupported syscall` / `PANIC` / `user-fault`；涉及磁盘或 Ext2 时运行 `/usr/sbin/e2fsck -fn build/disk.img` 确认 0 错误。
- **用户态约束**：`user/ulib.c` 的 `uprintf` 不支持宽度修饰符（如 `%5d`、`%6lu`），自研用户态程序需自行补齐对齐或先确认格式支持。
- **Git 安全**：绝不擅自修改、回滚或暂存用户未要求改动的文件（例如 `src/boot/entry.S`）；绝不提交 `.cache/` 与 `build/`。
- **沟通语言**：默认使用简洁清晰的中文，所有引用文件附带可点击的 `file:///d:/c/myos/...` 链接。

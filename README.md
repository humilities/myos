# MyOS

一个从零开始构建的实验性 **RISC-V (`riscv64`)** 类 Linux / POSIX 风格操作系统，用于深入理解操作系统内核设计、RISC-V 特权级架构与系统编程。

## 项目文档

- [详细开发计划书 (PLAN.md)](./PLAN.md)

## 当前状态

- [x] 初始化项目仓库与开发计划书（RISC-V 64 + 类 Linux / POSIX 架构）
- [ ] Phase 0: 搭建交叉编译环境与 S-Mode Hello Kernel（OpenSBI + QEMU）
- [ ] Phase 1: Trap 异常/中断机制、PLIC 与时钟/UART 驱动
- [ ] Phase 2: 设备树（DTB）解析与 Sv39 虚拟内存管理
- [ ] Phase 3: 类 Linux 进程模型（`task_struct`）与多任务调度
- [ ] Phase 4: VFS、ELF64 加载、U-Mode 与 Linux 兼容系统调用
- [ ] Phase 5: Shell、VirtIO 磁盘驱动与 musl libc / BusyBox 适配

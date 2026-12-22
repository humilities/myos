# MyOS

一个从零开始构建的实验性 **RISC-V (`riscv64`)** 类 Linux / POSIX 风格操作系统，用于深入理解操作系统内核设计、RISC-V 特权级架构与系统编程。

## 快速开始（Linux / WSL2）

安装交叉编译工具链与 QEMU：

```bash
sudo apt update
sudo apt install -y build-essential gcc-riscv64-linux-gnu qemu-system-riscv gdb-multiarch
```

编译并启动内核：

```bash
make
make run
```

> 退出 QEMU：按 `Ctrl-A` 然后按 `X`，或在内核控制台输入 `halt` 通过 OpenSBI 关机。进入内核后输入 `ash` 启动原生 **Alpine BusyBox 1.38.0** Shell（支持 `awk`/`sed`/`sha256sum`/`free`/`vi` 等），或输入 `sh` 启动自研极简 Shell。

## 项目文档

- [详细开发计划书 (PLAN.md)](./PLAN.md)

## 当前状态

- [x] 初始化项目仓库与开发计划书（RISC-V 64 + 类 Linux / POSIX 架构）
- [x] Phase 0: 搭建构建系统与 S-Mode Hello Kernel（OpenSBI + NS16550A UART + `kprintf`）
- [x] Phase 1: Trap 异常/中断机制、OpenSBI 时钟、PLIC 与 UART 中断交互控制台
- [x] Phase 2: 设备树（DTB）解析、PMM、Sv39 三级页表与 `kmalloc` 内核堆
- [x] Phase 3: 类 Linux 进程模型（`task_struct`）、`switch_to` 抢占式调度、自旋锁与睡眠/唤醒
- [x] Phase 4: VFS、USTAR `initramfs`、`/dev` & `/proc`、ELF64 加载、U-Mode 与 Linux 兼容系统调用
- [x] Phase 5: 管道/信号、可写 `tmpfs`、VirtIO-Blk + Ext2 `/disk` 持久化存储、交互式 Unix Shell (`/bin/sh`)
- [x] Phase 6 (SOTA Linux ABI): PMM 引用计数、CoW `fork()`、按需增长用户栈、RV64D 硬件 FPU 上下文切换、static-PIE (`ET_DYN`) + `auxv`、完整 Linux RISC-V64 系统调用层并原生运行 **Alpine BusyBox 1.38.0 (musl)**

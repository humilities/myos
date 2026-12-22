# MyOS 操作系统开发计划书（RISC-V / 类 Linux 架构）

## 1. 项目愿景与定位

**MyOS** 是一个基于 **RISC-V 64 (`riscv64`)** 架构、采用 **类 Linux / POSIX 风格** 设计的实验性宏内核操作系统。  
目标是用简洁清晰的 **C 语言 + 少量 RISC-V 汇编**，从零构建一个结构优雅、遵循 Unix/Linux 哲学的内核——不仅能跑通多任务与 Shell，长远还可以对接 Linux 系统调用 ABI，尝试运行 **musl libc** 和 **BusyBox**。

为什么选择 **RISC-V (`riscv64`) + 类 Linux**？
1. **硬件架构极其干净**：没有 x86 历史包袱（无实模式/保护模式切换、无 GDT/IDT 分段包袱），特权级清晰（M-Mode 交给 OpenSBI，内核跑在 S-Mode，用户态跑在 U-Mode）。
2. **与 Linux 契合度极高**：从设备树（DTB）、Sv39 页表到 `ecall` 系统调用约定，RISC-V 与现代 Linux 内核的设计思路一脉相承，写起来非常顺手。
3. **工具链与模拟简单**：QEMU (`qemu-system-riscv64 -machine virt`) 开箱即用，自带 OpenSBI 固件，无需折腾复杂的引导镜像打包即可直接启动内核。

---

## 2. 技术栈选型

| 模块 | 推荐方案 | 说明 |
| :--- | :--- | :--- |
| **目标架构** | `riscv64` (`RV64GC`) | 64 位通用 RISC-V 指令集（含整数、乘除、原子、浮点、压缩指令） |
| **开发语言** | C (C11/C17) + RISC-V 汇编 (`.S`) | C 负责内核主体，汇编仅用于启动入口、Trap 现场保存与上下文切换 |
| **固件 / 引导** | **OpenSBI** (QEMU 内置) | 运行在 M-Mode，负责硬件初始化并将内核直接引导至 S-Mode (`0x80200000`) |
| **虚拟机** | **QEMU** (`qemu-system-riscv64`) | 使用 `-machine virt`，外设规范（NS16550A UART、PLIC、VirtIO） |
| **工具链** | `riscv64-unknown-elf-gcc` 或 `riscv64-linux-gnu-gcc` / `clang` + `lld` | 配合 `gdb-multiarch` 进行内核单步调试 |
| **构建工具** | `Make` | 编译、链接并一键启动 QEMU |

---

## 3. 开发环境准备（Linux 推荐）

```bash
# Ubuntu / Debian 示例
sudo apt update
sudo apt install -y build-essential gcc-riscv64-linux-gnu qemu-system-riscv gdb-multiarch device-tree-compiler git
```

> 注：如果使用 `gcc-riscv64-linux-gnu`，编译内核时加上 `-ffreestanding -nostdlib -mcmodel=medany` 即可独立构建裸机内核；后续编译用户态测试程序也能直接复用同一套工具链。

---

## 4. 分阶段开发路线图（Milestones）

### Phase 0：点火起飞 —— S-Mode 与串口输出（预计 1 周）
**目标**：让内核在 QEMU `virt` 机器的 S-Mode 下跑起来，通过 UART 打印第一行日志。
- [x] 编写 `Makefile` 与链接脚本 `linker.ld`（内核入口地址 `0x80200000`，符合 OpenSBI 约定）。
- [x] 编写 `entry.S`：设置初始内核栈、清零 `.bss` 段、保留 OpenSBI 传入的 `hartid (a0)` 和设备树地址 `dtb (a1)` 并跳转到 `kmain`。
- [x] 实现 **NS16550A UART** 驱动（MMIO 地址 `0x10000000`）或调用 OpenSBI `ecall` 控制台输出，完成基础 `kprintf`。
- [x] 实现 `panic()` 与基础 `string.h` 工具函数（`memcpy`、`memset`、`strlen` 等）。

### Phase 1：特权级与中断系统 —— Trap 与时钟（预计 1~2 周）
**目标**：建立 S-Mode 下的异常捕获、时钟中断和串口交互能力。
- [x] 配置 `stvec` 指向汇编 `trap_entry`，保存/恢复通用寄存器（`x1~x31`）及 `sepc`、`sstatus`、`scause`、`stval`。
- [x] 区分 **Exception（同步异常）** 与 **Interrupt（异步中断）**，对非法指令、缺页等异常打印详细的寄存器现场。
- [x] 通过 OpenSBI SBI Call (`SBI_EXT_TIME`) 配置时钟中断，实现系统 Tick 计数。
- [x] 初始化 **PLIC**（Platform-Level Interrupt Controller），开启 UART 接收中断，实现串口字符输入回显。

### Phase 2：掌控内存 —— DTB 解析与 Sv39 虚拟内存（预计 2 周）
**目标**：动态探测物理内存，建立 RISC-V Sv39 三级分页机制。
- [x] 编写简易 **DTB（Flattened Device Tree）** 解析器，从 OpenSBI 传入的设备树中读取真实物理内存范围（`memory` 节点）。
- [x] 实现 **PMM**（物理页框分配器，4KB 页大小，可用位图或空闲链表）。
- [x] 实现 **Sv39 三级页表**（VPN[2] -> VPN[1] -> VPN[0]），映射内核代码/数据段、UART/PLIC MMIO 区域与物理内存直接映射区。
- [x] 写入 `satp` 寄存器开启分页，执行 `sfence.vma` 刷新 TLB。
- [x] 实现内核堆分配器（`kmalloc` / `kfree`）。

### Phase 3：动起来 —— 类 Linux 进程模型与调度（预计 2~3 周）
**目标**：实现多任务并发调度，为后续 `fork` / `execve` 打好基础。
- [x] 设计 `struct task_struct`（PID、进程状态、内核栈、页表根 `satp`、上下文 `context`、父子进程关系）。
- [x] 汇编实现 `switch_to(prev, next)`，保存/恢复被调用者保存寄存器（`ra`、`sp`、`s0~s11`）。
- [x] 实现基于时钟中断的抢占式 **时间片轮转（Round-Robin）调度器**。
- [x] 实现基础同步原语：自旋锁（`spinlock`）与关中断保护，支持进程睡眠与唤醒（`sleep` / `wakeup`）。

### Phase 4：类 Linux 核心 —— VFS、U-Mode 与 POSIX 系统调用（预计 3~4 周）
**目标**：在 U-Mode 运行独立编译的 ELF64 用户态程序，打通核心 POSIX 系统调用。
- [x] 实现 **VFS**（虚拟文件系统）核心抽象：`superblock`、`inode`、`dentry`、`file` 及文件描述符表（`fd_table`，默认打开 `0/1/2` 指向 `/dev/console`）。
- [x] 实现只读内存文件系统（基于 TAR/CPIO 格式的 `initramfs`）或简易 `tmpfs`，搭建 `/bin`、`/dev`、`/proc` 目录雏形。
- [x] 实现 **ELF64 (RISC-V)** 加载器，将程序段映射至用户空间，设置 `sstatus.SPP = 0`（U-Mode）并通过 `sret` 跳转执行。
- [x] 对齐 **Linux `riscv64` 系统调用号（`ecall` + `a7`）**，优先实现：
  - 文件与 I/O：`sys_read (63)`、`sys_write (64)`、`sys_openat (56)`、`sys_close (57)`、`sys_getdents64 (61)`
  - 进程控制：`sys_exit (93)`、`sys_getpid (172)`、`sys_clone (220)`（实现 `fork`）、`sys_execve (221)`、`sys_wait4 (260)`
  - 内存管理：`sys_brk (214)`、`sys_mmap (222)`

### Phase 5：POSIX 生态与可玩性扩展（持续迭代）
**目标**：让 MyOS 成为一个真正可交互、有生态潜力的类 Linux 系统。
- [x] **管道与信号**：实现 `sys_pipe2 (59)`、`sys_dup3 (24)` 以及基础信号机制（`SIGINT`、`SIGCHLD`）。
- [x] **类 Unix Shell**：实现支持命令解析、管道 `|`、输入输出重定向 `>` / `<` 的交互式 Shell。
- [x] **持久化存储**：编写 **VirtIO-Blk** 块设备驱动，接入 **Ext2** 或 **FAT32** 文件系统，支持文件读写持久化。
- [x] **终极挑战 —— musl libc & BusyBox**：补全 TLS (`tp` 寄存器)、`ioctl`、`stat`、`auxv`、CoW `fork()`、RV64D FPU 上下文切换与 static-PIE (`ET_DYN`) 加载器，原生运行基于 musl 编译的 **Alpine BusyBox 1.38.0**！

---

## 5. 规划目录结构

```text
myos/
├── Makefile            # 构建与 QEMU 启动/调试入口
├── PLAN.md             # 本开发计划书
├── README.md           # 项目说明
├── linker.ld           # RISC-V 内核链接脚本 (0x80200000)
├── src/
│   ├── boot/           # entry.S 等启动汇编
│   ├── arch/riscv64/   # Trap 处理、SBI 调用、Sv39 分页、switch_to
│   ├── drivers/        # UART (NS16550A)、PLIC、Timer、VirtIO-Blk
│   ├── mm/             # DTB 解析、PMM、VMM、kmalloc
│   ├── proc/           # task_struct、调度器、fork/exec/wait、syscall 分发
│   ├── fs/             # VFS、initramfs/tmpfs、devfs、Ext2
│   ├── lib/            # kprintf、string、spinlock 等基础库
│   └── kernel/         # kmain 与系统初始化
└── user/               # 用户态 C 运行库雏形、测试程序与 Shell
```

---

## 6. 推荐学习与参考资料

- **xv6-riscv** (MIT 6.S081 / 6.1810) —— 最经典的 RISC-V 类 Unix 教学内核，代码极简清晰
- **RISC-V Privileged Architecture Specification** —— 官方特权级架构手册（重点看 S-Mode CSR、Sv39 分页、Trap）
- **Linux Kernel `arch/riscv` & `include/uapi/asm-generic/unistd.h`** —— 查阅 RISC-V64 标准系统调用号与 ABI
- **OSDev Wiki - RISC-V** ([wiki.osdev.org/RISC-V](https://wiki.osdev.org/RISC-V)) —— QEMU `virt` 与 OpenSBI 实战指南

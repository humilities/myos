# MyOS

一个从零开始构建的 **RISC-V (`riscv64`)** 现代类 Linux / POSIX 操作系统——坚持 **“借鉴顶级 OS 架构思想 + 100% 自研实现”** 与 **终端优先 / 无头极致体验**（无 GUI，主打自研现代 Shell **`binary`**、TTY 行规程、彩色 **`sysmon`** TUI、多核 SMP、Ext2 存储与网络协议栈）。

## 快速开始（Linux / WSL2）

安装交叉编译工具链与 QEMU：

```bash
sudo apt update
sudo apt install -y build-essential gcc-riscv64-linux-gnu qemu-system-riscv gdb-multiarch e2fsprogs curl
```

编译并启动内核：

```bash
make
make run
```

> 退出 QEMU：按 `Ctrl-A` 然后按 `X`，或在内核控制台输入 `halt` 通过 OpenSBI 关机。进入内核后输入 **`binary`** 启动自研主力 Shell（Fish 风格实时语法高亮、幽灵自动补全、Tab 补全、历史持久化、链式命令与作业控制），或输入 **`sysmon`** 启动 ANSI 彩色系统仪表盘 TUI。（可选：输入 `ash` 运行用于 Linux ABI 兼容性基准测试的原生 BusyBox 1.38.0。）

## 项目文档

- [详细开发计划书 (PLAN.md)](./PLAN.md)
- [阶段架构与工程设计文档索引 (docs/README.md)](./docs/README.md)

### 阶段架构文档（Architecture Docs）

> **强制规范**：每完成一个 Phase，必须同步编写对应的 `docs/phaseN.md`，记录背景动机、设计权衡、架构图、代码拆解、先进思想与排错验证。

- [Phase 0：S-Mode 点火起飞与 NS16550A UART](./docs/phase0.md)
- [Phase 1：Trap 异常/中断、OpenSBI 时钟与 PLIC](./docs/phase1.md)
- [Phase 2：DTB 解析、PMM、Sv39（W^X + 直映）与 `kmalloc`](./docs/phase2.md)
- [Phase 3：类 Linux `task_struct`、自旋锁、抢占式调度与睡眠唤醒](./docs/phase3.md)
- [Phase 4：双态 `sscratch` Trap、VFS、`initramfs`、ELF64 与 U-Mode 系统调用](./docs/phase4.md)
- [Phase 5：POSIX 管道、信号、VirtIO-Blk MMIO v2 与可读写 Ext2](./docs/phase5.md)
- [Phase 6：SOTA Linux ABI（CoW `fork`、惰性 RV64D FPU、static-PIE + `auxv`）](./docs/phase6.md)
- [Phase 7：现代 Linux TTY 行规程、阻塞 `ppoll`/`pselect6`、`binary` Shell 与 `sysmon` TUI](./docs/phase7.md)
- [Phase 8：多核 SMP（`-smp 4`、OpenSBI HSM、`tp` Per-CPU、IPI 与 RFNC 远程 TLB Shootdown）](./docs/phase8.md)
- [Phase 9：完整 Ext2 嵌套目录/CRUD、LRU Block Cache 与动态 `/proc` 可观测性](./docs/phase9.md)
- [Phase 10：VirtIO-Net MMIO v2 网卡、自研 TCP/IP 协议栈与 POSIX Socket](./docs/phase10.md)

## 当前状态

- [x] 初始化项目仓库与开发计划书（RISC-V 64 + 类 Linux / POSIX 架构）
- [x] Phase 0: 搭建构建系统与 S-Mode Hello Kernel（OpenSBI + NS16550A UART + `kprintf`）
- [x] Phase 1: Trap 异常/中断机制、OpenSBI 时钟、PLIC 与 UART 中断交互控制台
- [x] Phase 2: 设备树（DTB）解析、PMM、Sv39 三级页表与 `kmalloc` 内核堆
- [x] Phase 3: 类 Linux 进程模型（`task_struct`）、`switch_to` 抢占式调度、自旋锁与睡眠/唤醒
- [x] Phase 4: VFS、USTAR `initramfs`、`/dev` & `/proc`、ELF64 加载、U-Mode 与 Linux 兼容系统调用
- [x] Phase 5: 管道/信号、可写 `tmpfs`、VirtIO-Blk + Ext2 `/disk` 持久化存储、自研交互式 Shell（现已演进为 `/bin/binary`）
- [x] Phase 6 (SOTA Linux ABI): PMM 引用计数、CoW `fork()`、按需增长 1 MiB 用户栈、`mprotect`、惰性 RV64D FPU 切换、static-PIE (`ET_DYN`) + `auxv`、35+ 系统调用（以 Alpine BusyBox 1.38.0 作为可选 ABI 兼容基准验证通过）
- [x] Phase 7: 现代 Linux TTY 子系统（Line Discipline、`termios`、100 Hz 阻塞 `ppoll`/`pselect6`、`O_NONBLOCK`、`Ctrl-C`/`Ctrl-D`/ANSI 转义）、**自研旗舰 Shell `/bin/binary`**（Fish 风格实时高亮、幽灵自动补全、Tab 补全、历史持久化、作业控制）与 **`/bin/sysmon`** 彩色 TUI 仪表盘
- [x] Phase 8: 多核 SMP（`-smp 4` + OpenSBI HSM、`tp` Per-CPU 双态迁移保护、Per-CPU 自旋锁、核间中断 IPI 与 RFNC 远程 TLB Shootdown、`/proc/cpuinfo` 与 `sysmon`/`smptest`）
- [x] Phase 9: 完整 Ext2 嵌套目录与增删改（单间接块大文件 + 任意长度 `ftruncate`）、64×4 KiB LRU Block Cache（98.4% 命中率，`e2fsck -fn` 零错误）与动态 `/proc/<pid>/*`、`/proc/stat`、`/proc/loadavg`、`/proc/bcache`、`/proc/interrupts`（支撑原生 BusyBox `ps`/`top`）
- [x] Phase 10: VirtIO-Net MMIO v2 网卡（PLIC 中断驱动 RX）、自研分层 TCP/IP 协议栈（Ethernet/ARP/IPv4/ICMP/UDP/DNS/TCP 状态机）、VFS `VNODE_SOCKET` 与 13 个 POSIX Socket 系统调用、`/proc/net` 及自研 **`/bin/ping`** / **`/bin/nc`** / **`/bin/wget`** / **`/bin/nettest`**（实测打通公网 DNS 解析、ICMP Ping、TCP 回显与 HTTP 下载落盘）

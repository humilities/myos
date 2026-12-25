# MyOS 操作系统开发计划书（RISC-V / SOTA 终端优先类 Linux 架构）

## 1. 项目愿景与定位

**MyOS** 是一个基于 **RISC-V 64 (`riscv64`)** 架构、采用 **类 Linux / POSIX 风格** 的现代宏内核操作系统。  
项目坚持两条核心路线：
1. **业界现代 SOTA 架构思想，坚持自研实现**：我们所说的 SOTA 不是拿别人现成的用户态工具凑数，而是**汲取顶级现代系统（Linux / Fish / xv6 / seL4）的杰出架构与工程思想，用自己的代码从零实现**——包括 CoW `fork`、按需分页、惰性脏状态硬件 FPU 切换、static-PIE + `auxv`、现代 VirtIO MMIO v2、OpenSBI HSM/IPI/RFNC 多核扩展，以及自研现代终端 Shell **`binary`**（Fish 风格实时语法高亮、幽灵自动补全、Tab 补全、历史持久化、POSIX 作业控制）。
2. **终端优先 / 无头极致体验（Terminal-First / Headless）**：不追求花哨的 GUI/Framebuffer 界面，而是把精力集中在终端生产力与内核硬实力上——完整的 TTY/Line Discipline、`termios`、自研 **`binary`** Shell、ANSI 彩色系统仪表盘 **`sysmon`**、多核 SMP、可靠的 Ext2 存储与网络协议栈，让 MyOS 在纯终端里大放异彩。

> 关于 BusyBox：它仅作为**可选的 Linux `riscv64` ABI 兼容性基准测试**（验证我们的内核能否零修改运行真实发行版二进制），并非 MyOS 的主力 Shell。MyOS 的官方自研主力 Shell 是 **`/bin/binary`**。

为什么选择 **RISC-V (`riscv64`) + 类 Linux**？
1. **硬件架构极其干净**：没有 x86 历史包袱（无实模式/保护模式切换、无 GDT/IDT 分段包袱），特权级清晰（M-Mode 交给 OpenSBI，内核跑在 S-Mode，用户态跑在 U-Mode）。
2. **与现代 Linux 契合度极高**：从设备树（DTB）、Sv39 页表、`ecall` 系统调用约定到 OpenSBI 标准扩展，RISC-V 与现代 Linux 内核一脉相承。
3. **工具链与模拟高效**：QEMU (`qemu-system-riscv64 -machine virt`) 开箱即用，自带 OpenSBI 固件，无需复杂引导镜像即可直接启动并支持 SMP、VirtIO-Blk、VirtIO-Net 等现代虚拟外设。

---

## 2. 技术栈选型

| 模块 | 推荐方案 | 说明 |
| :--- | :--- | :--- |
| **目标架构** | `riscv64` (`RV64GC`) | 64 位通用 RISC-V 指令集（整数、乘除、原子、双精度浮点、压缩指令） |
| **开发语言** | C (C11/C17) + RISC-V 汇编 (`.S`) | C 负责内核主体，汇编仅用于启动入口、Trap、FPU 与上下文切换 |
| **固件 / 引导** | **OpenSBI** (QEMU 内置) | 运行在 M-Mode，初始化硬件并通过 `TIME`/`SRST`/`HSM`/`IPI`/`RFNC` 服务 S-Mode (`0x80200000`) |
| **虚拟机** | **QEMU** (`qemu-system-riscv64`) | `-machine virt` + 现代 VirtIO MMIO v2（`-global virtio-mmio.force-legacy=false`） |
| **自研主力用户态** | **`binary` Shell + `sysmon` TUI + `ulib`** | 100% 从零自研（零第三方 libc 依赖），Fish 风格实时高亮/自动补全/作业控制 |
| **ABI 兼容基准（可选）** | Alpine BusyBox 1.38.0 (musl static-PIE) | 仅作 Linux `riscv64` 系统调用 ABI 回归测试“试金石”，非主力工具 |
| **工具链** | `riscv64-linux-gnu-gcc` + `gdb-multiarch` | 支持内核与用户态交叉编译、单步调试及 `e2fsck` 镜像校验 |
| **构建工具** | `Make` | 编译、打包 `initramfs`/Ext2 镜像、自动拉取 BusyBox 并一键启动 QEMU |

---

## 3. 开发环境准备（Linux / WSL2 推荐）

```bash
# Ubuntu / Debian 示例
sudo apt update
sudo apt install -y build-essential gcc-riscv64-linux-gnu qemu-system-riscv gdb-multiarch e2fsprogs curl git
```

> 注：Ubuntu 26.04 等新版本中 `qemu-system-riscv64` 位于 `qemu-system-riscv` 包（而非 `qemu-system-misc`）。使用 `gcc-riscv64-linux-gnu` 时，内核通过 `-ffreestanding -nostdlib -mcmodel=medany` 独立构建，用户态工具复用同一套工具链。

---

## 4. 分阶段开发路线图（Milestones）

### 已完成阶段（Phase 0–10）

#### Phase 0：点火起飞 —— S-Mode 与串口输出
- [x] 编写 `Makefile` 与链接脚本 `linker.ld`（内核入口地址 `0x80200000`，符合 OpenSBI 约定）。
- [x] 编写 `entry.S`：设置初始内核栈、清零 `.bss` 段、保留 OpenSBI 传入的 `hartid (a0)` 和设备树地址 `dtb (a1)` 并跳转到 `kmain`。
- [x] 实现 **NS16550A UART** 驱动（MMIO `0x10000000`）与 OpenSBI 控制台接口，完成 `kprintf`、`panic()` 与基础 `string.h`。

#### Phase 1：特权级与中断系统 —— Trap 与时钟
- [x] 配置 `stvec` 指向汇编 `trap_entry`，保存/恢复通用寄存器及 `sepc`、`sstatus`、`scause`、`stval`。
- [x] 区分 **Exception（同步异常）** 与 **Interrupt（异步中断）**，异常时打印完整寄存器现场。
- [x] 通过 OpenSBI `SBI_EXT_TIME` 配置时钟中断实现 Tick 计数，初始化 **PLIC** 并开启 UART 接收中断与交互调试控制台。

#### Phase 2：掌控内存 —— DTB 解析与 Sv39 虚拟内存
- [x] 实现 **DTB（Flattened Device Tree）** 解析器，动态探测物理内存范围。
- [x] 实现 4 KiB 位图 **PMM** 物理页框分配器。
- [x] 实现 **Sv39 三级页表**，映射内核 W^X 段、UART/PLIC MMIO 与高半区物理内存直接映射，启用 `satp` 与 `sfence.vma`。
- [x] 实现 16 字节对齐内核堆分配器（`kmalloc` / `kcalloc` / `krealloc` / `kfree`）。

#### Phase 3：动起来 —— 类 Linux 进程模型与调度
- [x] 设计 `struct task_struct`（PID、状态、内核栈、页表根、上下文、父子关系与孤儿收养）。
- [x] 汇编实现 `switch_to(prev, next)`，保存/恢复被调用者保存寄存器。
- [x] 实现基于时钟中断的抢占式 **时间片轮转（Round-Robin）调度器**。
- [x] 实现关中断保护的自旋锁（`spinlock`）与 `sleep` / `wakeup` 机制，确保 `kprintf`/`pmm`/`kmalloc`/`uart` 线程安全。

#### Phase 4：类 Linux 核心 —— VFS、U-Mode 与 POSIX 系统调用
- [x] 实现 **VFS** 核心抽象、文件描述符表（默认 `0/1/2` 指向 `/dev/console`）、`/dev` 与 `/proc` 雏形及只读 USTAR `initramfs`。
- [x] 实现 **ELF64 (RISC-V)** 加载器与双态 `sscratch` Trap 入口，在 U-Mode 运行独立用户态程序并安全进行用户内存拷贝。
- [x] 对齐 **Linux `riscv64` 系统调用号**，打通 `read`/`write`/`openat`/`close`/`getdents64`/`exit`/`getpid`/`clone`/`execve`/`wait4`/`brk`/`mmap` 等核心接口与基础用户工具（`hello`/`ls`/`cat`/`forktest`）。

#### Phase 5：POSIX 交互与持久化存储
- [x] **管道、重定向与信号**：实现 `pipe2`、`dup`/`dup3`、`chdir`/`getcwd` 与 `SIGINT`/`SIGKILL`/`SIGTERM`/`SIGCHLD`（支持 `Ctrl-C`）。
- [x] **可写 `tmpfs` 与路径规范化**：挂载 `/tmp`，支持 `O_CREAT`/`O_TRUNC`/`O_APPEND`。
- [x] **持久化存储**：实现现代 **VirtIO-Blk MMIO v2** 驱动并接入可读写 **Ext2**（挂载于 `/disk`），通过 `e2fsck -fn` 零错误与重启持久化验证。
- [x] **自研交互式 Shell 与工具**：从零实现 `sh`（现已演进为 `/bin/binary`）、`echo`、`wc`、`grep`、`phase5test`。

#### Phase 6：SOTA Linux RISC-V64 ABI & 原生 BusyBox 1.38.0
- [x] **写时复制与按需分页**：PMM 引入页引用计数（`g_refcnt`），实现 CoW `fork()`（`PTE_COW`）、最大 1 MiB 按需增长用户栈与 `vmm_mprotect`。
- [x] **惰性脏状态硬件 FPU 切换**：基于 `sstatus.FS` 实现 RV64D 浮点寄存器按需保存/恢复（`fpu.S`）。
- [x] **static-PIE (`ET_DYN`) 与完整 `auxv`**：升级 ELF64 加载器支持 `load_bias` 重定位、16 字节对齐的 Linux 初始栈与完整辅助向量（`AT_*`），对齐 `tp` TLS 语义。
- [x] **35+ Linux RISC-V64 系统调用与 `tmpfs` 完善**：补全 `fcntl`/`ioctl`/`mkdirat`/`unlinkat`/`renameat(2)`/`ftruncate`/`faccessat(2)`/`fchdir`/`lseek`/`readv`/`writev`/`ppoll`/`readlinkat`/`newfstatat`/`fstat`/`set_tid_address`/`set_robust_list`/`nanosleep`/`clock_gettime`/`rt_sigprocmask`/UID-GID/PGID-SID/`uname`/`umask`/`sysinfo`/`mprotect`/`prlimit64`/`getrandom`/`sync`、`MAP_FIXED`/文件映射 `mmap` 与 `WNOHANG` `wait4`。
- [x] **Linux ABI 兼容基准验证**：引入 Alpine Linux BusyBox 1.38.0（musl static-PIE）作为可选测试基准，验证 `ash`/`awk`/`sed`/`sha256sum`/`free` 等真实发行版二进制可零修改原生运行，确认内核 ABI 对齐现代 Linux 且无 `unsupported syscall` 日志。

#### Phase 7：现代 Linux TTY 子系统与极致终端体验
- [x] 实现 **Line Discipline（行规程）** 与完整 Linux RISC-V64 **`termios`** 状态机（Canonical / Raw、`ECHO`/`ECHOE`/`ECHOK`/`ECHOCTL`/`ICRNL`/`ISIG`/`OPOST`/`ONLCR`、`TCGETS`/`TCSETS(W/F)`/`TCGETS2`/`TCSETS2`/`TCFLSH`/`FIONREAD`/`TIOCGWINSZ`/`TIOCSWINSZ`/`TIOCGPGRP`/`TIOCSPGRP`/`TIOCSCTTY`/`TIOCGSID`），注册 `/dev/console`、`/dev/tty`、`/dev/ttyS0`。
- [x] 升级系统时钟至 **100 Hz**，实现无丢失唤醒的阻塞式 **`ppoll` / `pselect6`**、超时唤醒队列、`O_NONBLOCK` (`-EAGAIN`)、`EINTR`、完整进程组 `setpgid`/`getpgid`/`kill(-pgid)` 与 32 字节 `rt_sigaction`。
- [x] 完整支持控制字符与转义序列：`Ctrl-C`（0.05s 杀前台进程且 `ash` 存活）、`Ctrl-D` (EOF)、退格/删词/删行与 ANSI 方向键，解锁原生 BusyBox **`vi`**、**`ash` 命令历史与 Tab 补全**、**`less`** 与 **`stty`**。
- [x] 打造自研旗舰 Shell **`/bin/binary`**（由 `sh` 演进而来，零外部库依赖，汲取 Fish/Zsh 现代设计思想）：Raw 模式行编辑、实时语法高亮（命令绿/红、操作符品红、引号黄、变量青、参数亮青、存在路径下划线）、历史幽灵自动补全（Ghost Autosuggestion）、智能 Tab 补全、历史持久化（`/tmp/.binary_history`）、`;`/`&&`/`||` 链式执行、`>`/`>>`/`<`/多级管道、环境变量与 `$?`/`$VAR` 展开、`alias`、POSIX 前台进程组作业控制（`setpgid` + `TIOCSPGRP`，`Ctrl-C` 0.02s 终止子任务）与 `-c` 脚本模式；修复 `user/crt0.S` 传递 Linux 标准 `envp`。
- [x] 打造终端彩色 **Dashboard TUI**（`/bin/sysmon`，支持 `--once` 快照与 Raw 模式备用屏 500ms `ppoll` 实时刷新、排序与方向键选择）及自动化测试 `/bin/ttytest`、`/bin/binary -c` 自检。

#### Phase 8：多核 SMP（`-smp 4` + OpenSBI HSM + Per-CPU）
- [x] 解析 DTB `/cpus/cpu@*` 与 `riscv,isa`，通过 **`SBI_EXT_HSM`**（`sbi_hart_start`）引导全部从核进入 S-Mode（兼容任意 Boot Hart）。
- [x] 基于 `tp` 寄存器实现 **Per-CPU `struct cpu`** 状态，在 `trap_entry.S` 中通过 `trap_frame.kernel_tp` 严格保障跨核迁移安全。
- [x] 升级 **Per-CPU 自旋锁**（`noff`/`intena`/`owner_cpu`）、Per-Hart **PLIC / Timer** 与 SMP 调度器（`idle/0..idle/N-1`、`tty_tx` 与 `tmpfs` 并发保护）。
- [x] 通过 **`SBI_EXT_IPI`** 唤醒空闲从核、通过 **`SBI_EXT_RFNC`**（`sbi_remote_sfence_vma`）实现全核远程 TLB Shootdown（上下文切换保留本地 `sfence.vma`）。
- [x] 提供真实 `/proc/cpuinfo`、带 `CPU` 列的 `ps`/`/proc/tasks`、`cpus` 命令、多核 `sysmon` TUI 以及内核/用户态 `smptest` 压测。

---

#### Phase 9：完整 Ext2、LRU Block Cache 与内核可观测性
**目标**：补齐工业级存储路径与动态 `/proc` 视图，让原生系统监控工具开箱即用。
- [x] 支持 Ext2 **多级嵌套目录** 与完整目录/文件修改操作（`mkdir`、`unlink`、`rmdir`、`rename`、单间接块大文件读写与任意长度 `ftruncate`）。
- [x] 引入 **LRU Block Cache**（64 × 4 KiB 缓冲池、哈希 + 双向 LRU、脏块标记、零读分配、`sync` 写回与淘汰策略），实测命中率 **98.4%**，大幅降低 VirtIO-Blk I/O 开销。
- [x] 在复杂读写、断电/重启场景下持续保证 **`e2fsck -fn` 零错误**（Pass 1–5 全部 0 错误，修复小 `i_dtime` 被误判为 orphan 链表问题）。
- [x] 实现动态 **`/proc/<pid>/*`**（`status`/`cmdline`/`stat`/`maps`）、**`/proc/stat`**、**`/proc/loadavg`**、**`/proc/bcache`** 与 **`/proc/interrupts`**，原生驱动 BusyBox **`ps`** 与 **`top`**。

#### Phase 10：VirtIO-Net 网卡与轻量级 TCP/IP 协议栈
**目标**：让 MyOS 接入现代网络，在纯终端里实现真正联网。
- [x] 实现现代 **VirtIO-Net MMIO v2** 驱动（16×2 KiB RX / TX 环形缓冲与 PLIC 硬件中断驱动 RX），对接 QEMU SLIRP 用户态网络。
- [x] 实现分层自研协议栈：**Ethernet → ARP（16 槽缓存 + Pending 挂起包）→ IPv4（含软件环回）→ ICMP / UDP / RFC 1035 DNS → 完整 TCP 状态机**（16 KiB RX / 8 KiB TX、MSS 分段、RTO 重传、`netd` 后台线程）。
- [x] 接入 VFS `VNODE_SOCKET` 并对齐 Linux **POSIX Socket 系统调用**（`socket`/`bind`/`connect`/`listen`/`accept`/`accept4`/`sendto`/`recvfrom`/`setsockopt`/`getsockopt`/`getsockname`/`getpeername`/`shutdown` + `read`/`write`/`ppoll`）与 `/proc/net`。
- [x] 100% 自研终端网络工具 **`/bin/ping`**、**`/bin/nc`**、**`/bin/wget`** 与 **`/bin/nettest`**，实测跑通公网 DNS 解析（`example.com`）、ICMP Ping、TCP 双向流与多段 MSS HTTP 下载直写 `/tmp` 与 Ext2 `/disk`（`e2fsck -fn` 零错误）。

---

## 阶段架构文档（Architecture Docs）

> **强制规范**：每完成一个 Phase，必须同步编写对应的 `docs/phaseN.md`（覆盖动机、设计权衡、架构图、代码拆解、先进思想、踩坑与验证）。

- 完整索引：[docs/README.md](./docs/README.md)
- 已归档：[Phase 0](./docs/phase0.md) · [Phase 1](./docs/phase1.md) · [Phase 2](./docs/phase2.md) · [Phase 3](./docs/phase3.md) · [Phase 4](./docs/phase4.md) · [Phase 5](./docs/phase5.md) · [Phase 6](./docs/phase6.md) · [Phase 7](./docs/phase7.md) · [Phase 8](./docs/phase8.md) · [Phase 9](./docs/phase9.md) · [Phase 10](./docs/phase10.md)

---

## 5. 目录结构

```text
myos/
├── Makefile                    # 构建、BusyBox 获取、Ext2 镜像与 QEMU 启动/调试入口
├── PLAN.md                     # 本开发计划书
├── README.md                   # 项目说明与快速开始
├── docs/                       # 各 Phase 架构与工程设计文档（phase0.md .. phaseN.md）
├── linker.ld                   # RISC-V 内核链接脚本 (0x80200000)
├── src/
│   ├── boot/                   # entry.S 启动汇编
│   ├── arch/riscv64/           # sbi.c、smp.c/smp_entry.S、trap_entry.S/trap.c、switch.S、fpu.S
│   ├── drivers/                # uart.c、tty.c、plic.c、virtio_blk.c、virtio_net.c
│   ├── mm/                     # dtb.c、pmm.c（含引用计数）、vmm.c（Sv39/CoW）、kmalloc.c
│   ├── proc/                   # sched.c、elf.c（ELF64/static-PIE/auxv）、syscall.c
│   ├── fs/                     # vfs.c、initramfs.c/initramfs_blob.S、pipe.c、bcache.c（LRU 块缓存）、ext2.c
│   ├── net/                    # net.c（Ethernet/ARP/IPv4/ICMP/UDP）、tcp.c（TCP 状态机）、socket.c（VFS Socket）
│   ├── lib/                    # kprintf.c、string.c、spinlock.c
│   ├── include/                # 各子系统头文件与 CSR/SBI/ABI 定义
│   └── kernel/                 # kmain.c 与系统初始化
└── user/                       # crt0.S、ulib（含 DNS 解析）、user.ld、binary（自研 SOTA Shell）、sysmon（TUI）、ping/nc/wget、ttytest/smptest/nettest 及自研工具（echo/ls/cat/wc/grep/forktest/phase5test/phase9test）
```

---

## 6. 推荐学习与参考资料

- **RISC-V Privileged Architecture Specification** —— 官方特权级架构手册（S-Mode CSR、Sv39 分页、Trap、FPU 状态机）
- **OpenSBI & RISC-V SBI Specification v2.0/v3.0** —— `TIME`/`SRST`/`HSM`/`IPI`/`RFNC` 标准调用规范
- **Linux Kernel `arch/riscv` & `include/uapi/asm-generic/unistd.h`** —— RISC-V64 系统调用号、ELF `auxv`、`termios` 与 `/proc` ABI
- **VirtIO Specification v1.2 (Modern MMIO v2)** —— VirtIO-Blk 与 VirtIO-Net 驱动实现规范
- **xv6-riscv** (MIT 6.1810) —— 精简优雅的 RISC-V 多核调度与锁机制参考
- **OSDev Wiki - RISC-V** ([wiki.osdev.org/RISC-V](https://wiki.osdev.org/RISC-V)) —— QEMU `virt` 与 OpenSBI 实战指南

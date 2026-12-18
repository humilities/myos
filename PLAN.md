# MyOS 操作系统开发计划书

## 1. 项目愿景与定位

**MyOS** 是一个以“兴趣驱动、边做边学”为目标的实验性 **x86_64** 操作系统。  
不追求大而全的生产级复杂度，而是专注于用清晰、简洁的 **C 语言 + 少量汇编**，亲手跑通从开机引导、内存管理、多任务调度到用户态 Shell 的完整内核链路。

核心原则：
1. **小步快跑**：每个阶段都有可在 QEMU 中直接看到效果的可运行里程碑。
2. **现代简洁**：跳过繁琐的 16 位实模式 BIOS 折腾，直接基于现代引导协议（推荐 **Limine**）进入 64 位长模式（Long Mode）。
3. **可调试性强**：早期优先打通串口（COM1）日志输出与 GDB 远程调试，避免“黑屏猜 Bug”。

---

## 2. 技术栈选型

| 模块 | 推荐方案 | 说明 |
| :--- | :--- | :--- |
| **目标架构** | `x86_64` | 资料最丰富，QEMU 模拟速度快，调试生态成熟 |
| **开发语言** | C (C11/C17) + x86_64 汇编 (NASM / GAS) | C 负责内核主体逻辑，汇编仅用于引导入口、GDT/IDT 加载与上下文切换 |
| **引导程序** | **Limine** (推荐) / GRUB (Multiboot2) | Limine 直接帮内核进入 64 位长模式、提供物理内存映射与 Framebuffer，省去大量样板代码 |
| **构建工具** | `Make` / `CMake` + `xorriso` | 用于编译链接并打包可启动的 `.iso` 镜像 |
| **虚拟机** | **QEMU** (`qemu-system-x86_64`) | 启动快，支持 `-serial stdio` 和 `-s -S` 配合 GDB 单步调试 |
| **编译器** | `x86_64-elf-gcc` 或 `clang` + `lld` | 建议使用 WSL2 (Ubuntu) 或 MSYS2 搭建工具链，体验最佳 |

---

## 3. 开发环境准备（Windows 推荐方案）

在 Windows 下开发 OS，最顺畅的方式是使用 **WSL2 (Ubuntu)** 编译内核，并在 WSL2 或 Windows 侧运行 QEMU：

```bash
# WSL2 (Ubuntu) 示例依赖安装
sudo apt update
sudo apt install -y build-essential nasm xorriso mtools qemu-system-x86 gdb git
# 如果使用 clang + lld 交叉编译（无需自己编译 gcc 交叉工具链）：
sudo apt install -y clang lld
```

---

## 4. 分阶段开发路线图（Milestones）

### Phase 0：点火起飞 —— Hello Kernel（预计 1~2 周）
**目标**：构建出第一个可被 QEMU 启动的 64 位内核镜像，并在屏幕和串口打印输出。
- [ ] 配置 `Makefile` 与链接脚本 `linker.ld`（Higher-Half Kernel，内核映射到高地址）。
- [ ] 接入 Limine 引导协议，获取 Framebuffer 信息。
- [ ] 实现串口驱动（`COM1: 0x3F8`），实现简易 `kprintf`。
- [ ] 在 Framebuffer 上绘制像素 / 简单点阵字体，在屏幕上打印 `Hello, MyOS!`。

### Phase 1：建立秩序 —— 硬件描述与中断系统（预计 1~2 周）
**目标**：让内核能够响应硬件事件（时钟、键盘）并捕获 CPU 异常。
- [ ] 初始化 **GDT**（全局描述符表）与 **TSS**（任务状态段）。
- [ ] 初始化 **IDT**（中断描述符表），编写通用 ISR/IRQ 桩函数。
- [ ] 捕获并打印 CPU 异常（如 `#PF` 页错误、`#GP` 一般保护错误、`#DE` 除零），输出寄存器现场（Panic 界面）。
- [ ] 配置 **PIC (8259A)** 或 **APIC**，开启 **PIT / APIC Timer** 时钟中断。
- [ ] 实现基础 **PS/2 键盘驱动**，能将按键扫描码转换为 ASCII 并在屏幕回显。

### Phase 2：掌控内存 —— 物理与虚拟内存管理（预计 2~3 周）
**目标**：安全地管理物理内存与虚拟地址空间，提供动态内存分配能力。
- [ ] 解析 Limine 提供的 Memory Map，实现 **PMM**（物理页框分配器，推荐 Bitmap 或 Free List）。
- [ ] 实现 **VMM**（4 级分页管理 PML4/PDPT/PD/PT），支持 `map_page` / `unmap_page`。
- [ ] 实现内核堆分配器（`kmalloc` / `kfree`，前期可用简单空闲链表或 Slab 简化版）。
- [ ] 编写内存测试：验证缺页异常捕获、页表隔离与动态内存申请释放。

### Phase 3：动起来 —— 多任务与调度器（预计 2~3 周）
**目标**：从单线程内核进化为支持多任务并发的内核。
- [ ] 定义线程控制块（TCB / `struct thread`）与内核栈。
- [ ] 用汇编实现上下文切换函数 `switch_to(prev, next)`。
- [ ] 实现基于时钟中断的抢占式 **时间片轮转（Round-Robin）调度器**。
- [ ] 实现基础同步原语：自旋锁（Spinlock）与关中断保护，防止多任务竞争。

### Phase 4：迈向用户态 —— 文件系统与 ELF 程序（预计 3~4 周）
**目标**：在 Ring 3 用户态运行独立编译的程序，实现系统调用。
- [ ] 实现 **VFS**（虚拟文件系统）抽象层与只读内存盘 **InitRD**（如 TAR/USTAR 格式，极易解析）。
- [ ] 实现 **ELF64** 可执行文件加载器，解析 Program Header 并映射到用户地址空间。
- [ ] 配置 `syscall` / `sysret`（或 `int 0x80`），实现基础系统调用：`sys_write`、`sys_read`、`sys_exit`、`sys_spawn`。
- [ ] 成功从 Ring 0 切换到 **Ring 3**，运行第一个用户态 `hello.elf`。

### Phase 5：可玩性扩展 —— Shell 与趣味项目（持续迭代）
**目标**：让 MyOS 真正“好玩”起来！可按兴趣自由选择方向：
- [ ] **命令行 Shell**：实现一个交互式终端，支持 `ls`、`cat`、`clear`、`uname`、`ps` 等命令。
- [ ] **小游戏**：在 Framebuffer 上做一个内核/用户态的《贪吃蛇》或《俄罗斯方块》。
- [ ] **磁盘与读写文件系统**：接入 ATA PIO / AHCI 驱动，支持 FAT32 或 Ext2。
- [ ] **图形界面（GUI）**：基于双缓冲 Framebuffer 实现鼠标指针、简单窗口管理器。

---

## 5. 规划目录结构

```text
myos/
├── Makefile            # 构建与 QEMU 运行入口
├── PLAN.md             # 本开发计划书
├── README.md           # 项目说明
├── limine.conf         # Limine 引导配置
├── src/
│   ├── boot/           # 引导相关与汇编入口
│   ├── arch/x86_64/    # GDT, IDT, 分页, 上下文切换等架构相关代码
│   ├── drivers/        # 串口, 键盘, 时钟, Framebuffer 等驱动
│   ├── mm/             # PMM, VMM, kmalloc
│   ├── proc/           # 进程/线程与调度器
│   ├── fs/             # VFS 与 InitRD / 文件系统
│   ├── lib/            # 内核态基础库 (kprintf, string, bitmap 等)
│   └── kernel/         # kmain 与核心初始化逻辑
└── user/               # 用户态测试程序与简易 Shell
```

---

## 6. 推荐学习与参考资料

- **OSDev Wiki** ([wiki.osdev.org](https://wiki.osdev.org/)) —— OS 开发的百科全书
- **Limine Bare Bones** —— 基于 Limine 引导 64 位内核的最小模板
- **《Operating Systems: Three Easy Pieces》(OSTEP)** —— 理解调度、虚拟内存与并发的经典教材
- **Intel® 64 and IA-32 Architectures Software Developer Manuals** —— 查阅分页、GDT/IDT 寄存器位域的权威手册

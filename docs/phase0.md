# Phase 0：点火起飞 —— S-Mode、OpenSBI 与 NS16550A UART

## 1. 我们为什么要做这个 Phase

任何操作系统开发的第一道门槛都是“**让第一行自己写的代码在裸机/虚拟机上跑起来，并能看见输出**”。没有可观测的串口日志、`kprintf`、`panic()` 和基础内存/字符串库，后续所有异常调试、分页配置和调度器排错都会变成盲人摸象。

Phase 0 的核心目标：
- 在 QEMU `virt` 机器的 **RISC-V 64 S-Mode（Supervisor Mode）** 下稳定启动；
- 建立干净的链接脚本、启动汇编与初始内核栈；
- 打通最可靠的底层字符输出通道（NS16550A UART + OpenSBI 控制台能力）；
- 提供内核 freestanding 环境必需的 `kprintf`、`panic` 和 `string.h` 基础原语。

---

## 2. 为什么这样设计

### 为什么选 RISC-V 64 + OpenSBI，而不是传统 x86 实模式 / BIOS？
- **传统 x86 方案**需要手写 16 位实模式 MBR 引导扇区 → 开启 A20 地址线 → 配置 GDT 进入 32 位保护模式 → 再配置临时页表进入 64 位长模式，前几百行代码全在偿还 40 年的历史包袱。
- **现代 RISC-V + OpenSBI 方案**直接把硬件复位、M-Mode 固件和 PMP 保护交给 QEMU 内置的 **OpenSBI**，内核以标准的 **ELF64 / S-Mode** 形态直接从 `0x80200000` 启动，把 100% 精力集中在操作系统本身。

### 为什么直接驱动 NS16550A UART，而不是只靠 SBI Console ecall？
- 早期 OpenSBI `legacy console_putchar` 扩展已被标记为废弃（Deprecated）；
- 直接操作 QEMU `virt` 规范的 **NS16550A UART MMIO (`0x10000000`)** 更接近真实驱动模型，也为 Phase 1 开启 PLIC 外部接收中断和 Phase 7 实现完整 TTY 打下基础。

---

## 3. 整体架构与关键数据流

```text
+-------------------------------------------------------------------+
|  QEMU virt 复位 (PC = 0x1000)                                     |
|    └─> 内置 OpenSBI (M-Mode, 0x80000000 - 0x8005ffff, PMP 保护)   |
|          ├─ 初始化硬件、构建 DTB (0x87e00000)                      |
|          └─ mret 进入 S-Mode: PC = 0x80200000                     |
|               a0 = hartid, a1 = dtb_addr                          |
+-------------------------------------------------------------------+
                                  |
                                  v
+-------------------------------------------------------------------+
|  src/boot/entry.S (_start)                                        |
|    ├─ 清零 .bss 段 (_bss_start .. _bss_end)                       |
|    ├─ 设置初始内核栈 sp = _stack_top (16 KiB, 16-byte 对齐)        |
|    └─ 保持 a0=hartid, a1=dtb_addr，跳转至 kmain(hartid, dtb_addr) |
+-------------------------------------------------------------------+
                                  |
                                  v
+-------------------------------------------------------------------+
|  src/kernel/kmain.c (kmain)                                       |
|    ├─ uart_init() -> MMIO 0x10000000 (8N1, FIFO, IER RX 使能)      |
|    └─ print_banner() -> kprintf 输出内核段布局、SBI 版本与启动信息  |
+-------------------------------------------------------------------+
```

内核物理内存布局（`linker.ld`）：

```text
0x80000000  [ OpenSBI M-Mode 固件 (PMP 保护，内核不可访问) ]
0x80200000  [ .text   (4K 对齐, _text_start .. _text_end, KEEP .text.entry) ]
            [ .rodata (4K 对齐, _rodata_start .. _rodata_end) ]
            [ .data   (4K 对齐, _data_start .. _data_end) ]
            [ .bss    (4K 对齐, NOLOAD, _bss_start .. _bss_end) ]
            [ .stack  (4K 对齐, 16 KiB boot stack, _stack_bottom .. _stack_top) ]
_kernel_end [ 4K 对齐，后续由 PMM 元数据与空闲页接管 ]
```

---

## 4. 核心代码实现拆解

- **`Makefile`**：
  - 使用 `-ffreestanding -fno-builtin -fno-stack-protector -fno-pie -fno-pic -mcmodel=medany -march=rv64gc -mabi=lp64 -Wall -Wextra -Werror` 构建内核；
  - 自动探测 `riscv64-unknown-elf-gcc` 或 `riscv64-linux-gnu-gcc`，复用系统交叉工具链。
- **`linker.ld`**：
  - `BASE_ADDRESS = 0x80200000`，严格遵循 OpenSBI S-Mode 加载约定；
  - **关键设计**：`.text`、`.rodata`、`.data`、`.bss`、`.stack` 全部按 **4 KiB 页对齐**，提前为 Phase 2 的 Sv39 **W^X 细粒度页权限**（代码 R+X、只读数据 R、数据 R+W）做好铺垫；
  - 丢弃 `.comment`、`.eh_frame`、`.note.*`，保持内核映像精简。
- **`src/boot/entry.S`**：
  - 保存 OpenSBI 传入的 `a0 (hartid)` 与 `a1 (dtb_addr)`，设置 16 字节对齐栈指针 `_stack_top`，清零 `.bss` 段后调用 `kmain(hartid, dtb_addr)`。
- **`src/drivers/uart.c` & `src/include/drivers/uart.h`**：
  - 配置 NS16550A（`UART0_BASE = 0x10000000UL`）：开启 DLAB 设置分频 `0x0003`（38400 baud）→ 设为 8N1 → 使能并清空 RX/TX FIFO → 使能 `UART_IER_RX_ENABLE`；
  - `uart_putc()` 轮询 `UART_LSR_THRE` 发送字节，`uart_puts()` 将 `\n` 转为 `\r\n`。
- **`src/lib/kprintf.c` & `src/lib/string.c`**：
  - 在无标准库环境下提供格式化输出（`%d/%u/%ld/%lu/%x/%lx/%p/%s/%c`）、`panic()` 以及 `memcpy`/`memset`/`memcmp`/`strlen`/`strcmp`/`strncmp`/`strncpy`。

---

## 5. 运用了哪些现代先进思想

1. **特权级与固件解耦（OpenSBI M/S 分离）**：不重复造轮子处理板级复位，像现代 Linux RISC-V 内核一样依赖标准化 SBI 固件接口，天然具备跨平台（QEMU / 真实开发板）可移植性。
2. **页对齐段布局（W^X 前置设计）**：早在 Phase 0 就强制所有段按 `4096` 字节对齐，避免后期开启虚拟内存时出现“同一物理页混杂代码和数据”的安全隐患。
3. **高标准编译纪律**：从第一行代码起强制 `-Wall -Wextra -Werror` 与 `-mcmodel=medany`（支持后续高半区虚拟地址映射与物理直映）。

---

## 6. 踩过的坑与验证方式

- **环境踩坑：`qemu-system-riscv64: No such file or directory`**：
  - 在 Ubuntu 26.04（WSL2）中，安装 `qemu-system-misc` 不再包含 RISC-V 目标模拟器；正确包名为 **`qemu-system-riscv`**。已在 `README.md` 与 `PLAN.md` 同步修正。
- **验证方式**：
  - `make && make run` 在 QEMU `virt` 上启动，终端稳定输出 OpenSBI 版本、`hartid`、`dtb address` 以及 `.text`/`.rodata`/`.data`/`.bss` 起止地址。
  - 当前阶段产物为后续所有 Phase 的基础底座，在每次 `make clean && make` 回归中持续保持零警告编译。

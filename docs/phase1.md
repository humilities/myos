# Phase 1：特权级与中断系统 —— Trap、OpenSBI 时钟与 PLIC

## 1. 我们为什么要做这个 Phase

只有轮询输出还不是操作系统——一个真正能掌控硬件的内核，必须具备：
- **同步异常捕获能力**（非法指令、缺页、`ebreak` 等），能在出错时打印完整寄存器现场而不是静默重启；
- **周期性时钟中断**（Timer Tick），为后续抢占式调度器、睡眠唤醒、`nanosleep` 和超时 `ppoll` 提供心跳；
- **外部设备中断（PLIC）**，让 UART 接收字符走中断驱动而不是死循环轮询浪费 CPU；
- **基础交互调试控制台**，方便在内核态直接敲命令查看状态、触发自检和通过 OpenSBI 关机。

---

## 2. 为什么这样设计

- **Direct 模式 `stvec` + 统一汇编入口**：RISC-V 的 `stvec` 支持 Direct（所有 Trap 跳同一个入口）和 Vectored（按中断号偏移跳转）。Direct 模式最简洁、现场保存只有一份代码，配合 C 语言 `trap_handler(struct trap_frame *tf)` 分发非常清晰，这也是 Linux/xv6 的经典做法。
- **OpenSBI v0.2+ 现代扩展（`TIME` / `SRST`）而非直接写 M-Mode `CLINT`**：在 RISC-V 规范中 `CLINT` 的 `MTIME`/`MTIMECMP` 寄存器属于 M-Mode，S-Mode 内核不应越权直接访问；调用标准 SBI `SBI_EXT_TIME` 设置下一次时钟中断、调用 `SBI_EXT_SRST` 实现干净关机，才符合现代规范。
- **288 字节严格 16 字节对齐的 `trap_frame`**：完整保存 `x1~x31` 与 `sstatus`/`sepc`/`stval`/`scause` 共 35 个 64 位字段加 8 字节 `_pad`（`36 * 8 = 288`，满足 RV64 ABI 16 字节栈对齐要求）。

---

## 3. 整体架构与关键数据流

```text
                    异步中断 (scause[63] = 1) / 同步异常 (scause[63] = 0)
                                        |
                                        v
                     [硬件自动置 sepc / scause / stval / sstatus.SPP]
                                        |
                                        v
                         stvec -> trap_vector (trap_entry.S)
                           ├─ 分配 288B trap_frame (sp -= 288)
                           ├─ 保存 x1..x31 + sstatus/sepc/stval/scause
                           └─ mv a0, sp; call trap_handler(tf)
                                        |
                +-----------------------+-----------------------+
                |                                               |
                v                                               v
        is_irq == 1 (中断)                              is_irq == 0 (异常)
         ├─ IRQ_S_TIMER (5): g_ticks++                   ├─ EXC_BREAKPOINT (3):
         │   └─ sbi_set_timer(rdtime()+INTERVAL)         │   识别 2B/4B 指令长度并 sepc += len
         ├─ IRQ_S_EXT (9): plic_claim(hartid)            └─ 其他未处理异常:
         │   └─ UART0_IRQ (10) -> uart_handle_irq()          dump_trap_frame() + panic()
         │   └─ plic_complete(hartid, irq)
         └─ IRQ_S_SOFT (1): clear sip.SSIE
                                        |
                                        v
                         trap_return: 恢复寄存器与 CSR -> sret
```

---

## 4. 核心代码实现拆解

- **`src/arch/riscv64/trap_entry.S` & `src/include/arch/riscv64/trap.h`**：
  - `struct trap_frame` 与汇编偏移一一严格对应（`ra=0`, `sp=8`, ..., `t6=240`, `sstatus=248`, `sepc=256`, `stval=264`, `scause=272`, `_pad=280`）。
  - Phase 1 建立了 S-Mode Trap 路径，Phase 4 在同一份文件中无痛扩展了 `sscratch` 双态栈切换逻辑。
- **`src/arch/riscv64/trap.c`**：
  - `trap_init(hartid)`：写入 `sscratch = 0` 与 `stvec = (uintptr_t)trap_vector`（4 字节对齐，Direct 模式低 2 位为 `00`）。
  - `handle_timer_irq()`：递增 `g_ticks`，通过 `sbi_set_timer(rdtime() + TIMER_INTERVAL)` 重装下一次时钟中断（Phase 1 初始 10 Hz，Phase 7 升级至 100 Hz）。
  - `handle_external_irq()`：执行标准 PLIC Claim → Dispatch → Complete 三步协议。
  - **RV64C 压缩指令细节**：处理 `ebreak` 异常恢复时，读取 `*(uint16_t *)tf->sepc`，用 `(inst_low & 0x3) == 0x3` 判断是 4 字节标准指令还是 2 字节压缩指令 `c.ebreak`，精准推进 `tf->sepc`。
- **`src/arch/riscv64/sbi.c`**：
  - 封装标准 RISC-V SBI 调用约定：`a7 = eid`, `a6 = fid`, `a0~a5 = args`, `ecall` 后返回 `a0 (error)` 和 `a1 (value)`。
  - 实现 `SBI_EXT_BASE` 版本探测、`SBI_EXT_TIME` 定时与 `SBI_EXT_SRST` 系统关机。
- **`src/drivers/plic.c`**：
  - 遵循 QEMU `virt` PLIC 映射，S-Mode 上下文编号为 `2 * hartid + 1`：
    - 优先级寄存器：`PLIC_BASE + irq * 4`
    - S-Mode 使能位：`PLIC_BASE + 0x2080 + hart * 0x100 + (irq / 32) * 4`
    - S-Mode 阈值寄存器：`PLIC_BASE + 0x201000 + hart * 0x2000`
    - S-Mode Claim/Complete：`PLIC_BASE + 0x201004 + hart * 0x2000`
  - 开启 `UART0_IRQ = 10`（优先级 `1`），阈值设为 `0`。
- **`src/drivers/uart.c`**：
  - 新增环形接收缓冲 `g_rx_buf`，`uart_handle_irq()` 在中断上下文抽干 RBR FIFO，避免丢失字符。

---

## 5. 运用了哪些现代先进思想

1. **标准 SBI 接口抽象（替代私有寄存器硬编码）**：使用现代 `SBI_EXT_TIME` / `SBI_EXT_SRST`（兼容 OpenSBI v0.2~v3.0），与 Linux 内核保持一致。
2. **中断上下文最小化原则**：UART 中断只负责把字节搬入环形缓冲并唤醒等待者，不做复杂解析或长时间计算。
3. **自验证内核意识**：内置 `ebreak` 自检（区分 16 位 `c.ebreak` 与 32 位 `ebreak`）、`ticks`、`regs`、`halt` 命令，把“可调试性”直接编进内核。

---

## 6. 踩过的坑与验证方式

- **压缩指令（RVC）导致 `sepc += 4` 越界**：RV64GC 下 GCC 会将内联 `ebreak` 编译成 2 字节的 `c.ebreak`（`0x9002`）。如果盲目写 `sepc += 4`，会跳过下一条合法指令导致崩溃。通过检查指令最低两位 `inst_low & 0x3` 彻底解决。
- **验证方式**：
  - 启动日志确认 `stvec`、`PLIC configured (UART0 IRQ=10 enabled)`、`SBI timer armed`、`S-Mode interrupts enabled`。
  - 交互执行 `ebreak` 验证精确捕获并恢复打印 `[test] ebreak self-test passed!`；执行 `ticks`、`regs` 验证时钟递增与 CSR 正常；执行 `halt` 验证 OpenSBI 正常关机。

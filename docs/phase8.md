# Phase 8：多核 SMP —— OpenSBI HSM、`tp` Per-CPU 与远程 TLB Shootdown

## 1. 我们为什么要做这个 Phase

在 Phase 0–7 中，MyOS 虽然已经拥有 Sv39 CoW 虚拟内存、惰性 FPU、完整 TTY、自研旗舰 Shell `/bin/binary` 和 `sysmon` TUI，但仍然只运行在单核（`-smp 1`）上。现代操作系统必须真正驾驭多核并行硬件：
- 启动并调度多个硬件线程（QEMU `-smp 4`）；
- 从根本上保证多核场景下的 **自旋锁互斥、中断嵌套状态隔离、跨核迁移 `tp` 安全**；
- 解决多核虚拟内存最经典的难题——**远程 TLB 一致性（Remote TLB Shootdown）**；
- 让用户态可观测真实多核状态（`/proc/cpuinfo`、`/proc/tasks` `CPU` 列、`cpus` 命令与 `sysmon` 多核视图）。

---

## 2. 为什么这样设计

- **为什么用 OpenSBI `SBI_EXT_HSM` 启动从核，而不是传统核间“唤醒邮箱”？**
  - 在现代 RISC-V 规范中，从核启动与生命周期管理统一由标准 **`SBI_EXT_HSM` (`0x48534D`)** 托管。调用 `sbi_hart_start(hartid, secondary_entry, &g_boot_args[idx])` 即可让 M-Mode OpenSBI 干净地把指定从核拉入 S-Mode 并传入 `a0=hartid, a1=opaque`，一套代码兼容任意启动核号（实测中 OpenSBI 经常随机选 `hart 1` 或 `hart 3` 作 Boot Hart！）。
- **为什么用 `tp` 寄存器存放 Per-CPU `struct cpu *`？**
  - 这正是现代 Linux RISC-V 内核的标准方案：内核态下 `mycpu()` 只需 **1 条指令** `mv %0, tp`，无需通过 `hartid` 查表或调用 SBI。
  - **关键设计**：在 U-Mode 下 `tp` 仍归用户态 TLS 使用！我们复用 `struct trap_frame` 原有的 8 字节对齐槽位（偏移 `280`）作为 `kernel_tp`，并在 `trap_entry.S` 中严格区分 U-Mode 与 S-Mode 返回路径，确保任务跨核迁移后 `tp` 永远指向**当前正在执行的 CPU**！
- **为什么采用 `SBI_EXT_RFNC` 远程 TLB Shootdown + `vmm_flush_tlb_local_all()` 双路径？**
  - 在 `schedule_locked()` 持有 `g_sched_lock` 切换进程 `satp` 时，只需刷本核 TLB（`vmm_flush_tlb_local_all()`），避免持调度锁跨核同步引发死锁；
  - 在 CoW `fork()`、CoW 写缺页、`mprotect`、`unmap`、`brk`、`munmap` 和 `execve`（均不持 `g_sched_lock`）时，调用 `vmm_flush_tlb_page()` / `vmm_flush_tlb_all()`，通过 **`SBI_EXT_RFNC` (`sbi_remote_sfence_vma`)** 同步失效所有其他在线核心的 TLB，彻底杜绝跨核脏页表缓存！
- **为什么现阶段先保留全局 `g_sched_lock`（SMP-Safe 单队列）而非立即上复杂 Per-CPU Work-Stealing？**
  - 遵循渐进式工程原则：单全局 `g_sched_lock` 天然实现 4 核自动负载均衡与零栈释放竞态（旧任务在 `switch_to` 期间仍被 `g_sched_lock` 保护，直到新任务在目标栈上释放锁后才能被其他核选中或回收），先确保绝对正确性，后续需要更高扩展性时再演进至 Per-CPU Runqueue + Work-Stealing。

---

## 3. 整体架构与关键数据流

### 多核 HSM 启动流程（支持任意 Boot Hart）

```text
Boot Hart (如 hart 0/1/3)
  ├─ cpu_init_boot(boot_hartid) -> 初始化 g_cpus[0], 设置 tp = &g_cpus[0]
  ├─ dtb_parse()                -> 解析 /cpus/cpu@* 获取全部 hart_ids & riscv,isa
  ├─ sched_init()               -> 初始化 g_idle_tasks[0]
  └─ smp_boot_secondaries()
       ├─ 对每个非 Boot Hart (idx = 1..3):
       │    ├─ pmm_alloc_pages(2) 分配 8 KiB 从核栈
       │    ├─ sched_init_cpu_idle(idx, stack, 8K)
       │    ├─ 填写 g_boot_args[idx] = { stack_top, kernel_satp, &g_cpus[idx] }
       │    └─ sbi_hart_start(hartid, secondary_entry, &g_boot_args[idx])
       └─ 等待所有从核置位 g_cpus[idx].online = true

Secondary Hart (smp_entry.S -> smp_secondary_main)
  ├─ 关中断 -> 加载 sp / satp / tp -> sfence.vma
  ├─ trap_init_hart() / plic_init_hart(hartid) / sie |= SEIE|SSIE / timer_init_hart()
  ├─ __sync_synchronize(); c->online = true;
  └─ 开中断 -> sched_idle_loop() (无任务时 wfi，被 IPI / Timer 唤醒)
```

### 跨核迁移安全的双态 `tp` 不变量（`trap_entry.S`）

```text
[U-Mode]  tp = 用户态 TLS,  tf->kernel_tp(280) = 上次所在 CPU 的 struct cpu*
    |
    |-- trap_vector (SPP==0):
    |     sd tp, 24(sp)        (保存用户 TLS)
    |     ld tp, 280(sp)       (恢复当前 CPU 的 kernel struct cpu*)
    v
[S-Mode]  tp = 当前 CPU struct cpu*
    |     (若期间发生阻塞/抢占并迁移到 CPU B: switch_to 不动 tp，返回时仍在 CPU B!)
    |-- .Lret_to_kernel (SPP==1):
    |     【故意不执行 ld tp, 24(sp)】 -> 保护 CPU B 的 tp 不被 CPU A 覆盖!
    |
    |-- trap_return to U-Mode (SPP==0):
          sd tp, 280(sp)       (写入“当前”CPU B 的 tp，迁移安全!)
          ld tp, 24(sp)        (恢复用户 TLS)
          sret
```

### 远程 TLB Shootdown 与 Resched IPI

```text
  enqueue_task / task_wakeup / task_kill ──> smp_send_resched_ipi_others()
                                                └─ SBI_EXT_IPI (fid=0) -> 唤醒 wfi 从核

  CoW / mprotect / unmap / brk / execve  ──> vmm_flush_tlb_page / _all
                                                ├─ 本地 sfence.vma
                                                └─ SBI_EXT_RFNC (fid=1) -> 远程核同步失效 TLB
```

---

## 4. 核心代码实现拆解

- **DTB 多核探测（`src/include/mm/dtb.h`, `src/mm/dtb.c`）**：
  - `struct boot_mem_info` 新增 `num_harts`、`hart_ids[MAX_BOOT_HARTS]`、`isa_str[64]`；
  - 解析 `/cpus` 节点的 `#address-cells` 与所有 `cpu@*` 子节点的 `reg` / `riscv,isa`（跳过 `cpu-map` 并去重）。
- **OpenSBI 现代多核扩展（`src/include/arch/riscv64/sbi.h`, `src/arch/riscv64/sbi.c`）**：
  - `SBI_EXT_IPI (0x735049)`：`sbi_send_ipi()`；
  - `SBI_EXT_RFNC (0x52464E43)`：`sbi_remote_fence_i()`、`sbi_remote_sfence_vma()`；
  - `SBI_EXT_HSM (0x48534D)`：`sbi_hart_start()`、`sbi_hart_get_status()`。
- **Per-CPU 与从核引导（`src/include/arch/riscv64/cpu.h`, `src/arch/riscv64/smp_entry.S`, `src/arch/riscv64/smp.c`）**：
  - `struct cpu` 保存 `cpu_id`、`hartid`、`online`、`noff`、`intena`、`current`、`idle`、`ticks`、`ipis`、`switches`、`boot_stack`；
  - `smp.c` 维护 `g_cpus[MAX_CPUS]`、`g_tlb_shootdowns`、`/proc/cpuinfo` 格式化与 `cpus` 控制台表格。
- **Trap 与双态 `tp`（`src/include/arch/riscv64/trap.h`, `src/arch/riscv64/trap_entry.S`, `src/arch/riscv64/trap.c`）**：
  - `struct trap_frame` 偏移 `280` 命名为 `kernel_tp`；
  - `handle_external_irq()` 使用 `mycpu()->hartid`；`handle_timer_irq()` 仅在 `cpu_id() == 0` 递增全局 `g_ticks`；`IRQ_S_SOFT` 处理 IPI 并在 `idle` 态且 `irq_noff() == 0` 时触发调度。
- **多核自旋锁（`src/include/lib/spinlock.h`, `src/lib/spinlock.c`）**：
  - `noff`/`intena` 迁入 `mycpu()`；
  - `struct spinlock` 增加 `owner_cpu`，仅当 `lk->locked != 0 && lk->owner_cpu == cpu_id()` 时判定为递归死锁，避免多核正常争用误报 panic。
- **VMM / 调度器 / 锁审计（`src/mm/vmm.c`, `src/proc/sched.c`, `src/drivers/tty.c`, `src/fs/vfs.c`）**：
  - `vmm.c` 区分本地 `vmm_flush_tlb_local_all()` 与带 `SBI_EXT_RFNC` 远程广播的 `vmm_flush_tlb_all()` / `vmm_flush_tlb_page()`；
  - `sched.c` 改为每核 `g_idle_tasks[MAX_CPUS]` 与 `mycpu()->current/idle`；`enqueue_task()` 在锁内设置 `pgid = pid` 并解锁后发送 IPI；`ps` 与 `/proc/tasks` 新增 `CPU` 列并展示 `idle/0..idle/3`；
  - `tty.c` 新增 `g_tty_tx_lock` 防止 4 核并发 `tty_write()` 撕裂 ANSI 转义序列；`vfs.c` 为 `tmpfs` 读写/截断补齐 `g_vfs_lock` 并挂载 `/proc/cpuinfo`。
- **用户态与测试（`user/sysmon.c`, `user/smptest.c`, `src/kernel/kmain.c`, `Makefile`）**：
  - `Makefile` 默认切至 **`-smp 4`**；
  - `sysmon` 顶部新增 `CPUs: 4` 并在任务表展示 `CPU` 列；
  - 新增内核 `smp_self_test()`（4 并发核线程 + 锁/原子计数校验 + IPI/TLB shootdown 校验 + 零泄漏）与用户态 `/bin/smptest`（4 核并行 CoW 写 + `mmap`/`munmap` + 算力压测）。

---

## 5. 运用了哪些现代先进思想

1. **Linux RISC-V `tp` Per-CPU 架构**：单条寄存器指令 O(1) 获取当前核状态，结合 `trap_frame.kernel_tp` 实现跨核迁移零开销保护。
2. **标准 OpenSBI HSM / IPI / RFNC 协同**：不依赖私有的 CLINT M-Mode 寄存器直写，完全走标准现代 RISC-V SBI 扩展。
3. **本地/远程 TLB 刷新分层**：上下文切换 `satp` 仅做本地 `sfence.vma`，页表修改做全核远程 Shootdown，兼顾一致性与零死锁。
4. **锁所有权诊断（`owner_cpu`）与输出串行化（`g_tty_tx_lock`）**：精准区分“他核争用”与“本核递归死锁”，消除多核终端 ANSI 输出交错撕裂。

---

## 6. 踩过的坑与验证方式

- **真实 Bug：`smp_cpu(idx)` 在 `g_ncpus++` 前返回 `NULL` 导致从核缺页崩溃**：
  - **现象**：首次 `-smp 4` 启动时 4 核全部被 HSM 拉起，但从核刚进入 `schedule_locked()` 就触发 Load Page Fault（`stval = 0x130`, `tp = 0x803be198`）。
  - **定位**：用 `riscv64-linux-gnu-addr2line` 精确定位到 `schedule_locked()` 访问 `prev->state`（`prev == NULL`）。根因是 `smp_boot_secondaries()` 在 `g_ncpus++` 之前调用了 `sched_init_cpu_idle(idx, ...)`，而 `smp_cpu(idx)` 判断 `idx >= g_ncpus` 返回了 `NULL`，导致 `g_cpus[idx].idle` 未赋值！
  - **修复**：`smp_cpu(idx)` 边界检查改为 `idx >= MAX_CPUS`。修复后一次性通过全部 4 核测试。
- **验证方式（WSL2 QEMU `-smp 4`）**：
  - `make clean && make`：`-Wall -Wextra -Werror` **零警告、零错误**；
  - 实测中 OpenSBI 随机以 `hart 0`/`hart 1`/`hart 3` 作 Boot Hart，均稳定拉起 **`4/4 harts online`**；
  - **10 项启动自检全部通过**（`ebreak` / `mm` / `sched` / `forktest` / `phase5test` / `busybox` / `ttytest` / `binary -c` / 内核 `smp_self_test` / 用户 `/bin/smptest`），零 PMM 与堆泄漏；
  - `cpus` 实测输出（单次启动快照）：4 核均 `online=yes`，各有 85~102 ticks、35~66 IPIs、22~47 switches，**`remote TLB shootdowns (SBI_EXT_RFNC): 348`**；
  - `ps` 展示 `CPU` 列与 `idle/0..idle/3`；`sysmon --once` 正确显示 `CPUs: 4` 与 `CPU` 列（实测 `sysmon` 运行在 CPU 2，`kconsole` 睡在 CPU 0）；
  - `/bin/binary` 内 `cat /proc/cpuinfo` 输出完整 4 个 `processor`（`hart 0..3`, `sv39`）；并行 `ash` 子壳 `p1..p4` 全部正常返回；
  - 全程 **零 `unsupported syscall` / `PANIC` / `user-fault`**，`/usr/sbin/e2fsck -fn build/disk.img` **0 错误**（`13/1024 files, 76/1024 blocks`）。

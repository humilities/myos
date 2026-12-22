# Phase 3：动起来 —— 类 Linux 进程模型、自旋锁与抢占式调度

## 1. 我们为什么要做这个 Phase

有了中断和虚拟内存，CPU 依然只会顺序执行一条控制流。要进入多任务世界并支撑后续的 `fork` / `execve` / 管道阻塞与 Shell，内核必须具备：
- 统一的线程/进程控制块抽象（`struct task_struct`）；
- 可在时钟中断中打断当前任务、切换到另一个任务的**抢占式调度器**；
- 在并发与中断场景下绝不竞态或死锁的同步原语（**关中断自旋锁**）；
- 无丢失唤醒（Lost-Wakeup-Free）的**睡眠/唤醒**机制。

---

## 2. 为什么这样设计

- **为什么 `switch_to` 只保存 14 个寄存器（而不是全部 32 个）？**
  - 遵循 RISC-V 调用约定（Calling Convention），进入 `switch_to(prev, next)` 时，调用者保存寄存器（`t0~t6`, `a0~a7`）已由编译器或外层 `trap_entry.S` 保存；汇编层只需保存/恢复被调用者保存寄存器 `ra`, `sp`, `s0~s11` 共 14 个字段（112 字节），极大降低上下文切换开销——这也是 Linux 与 xv6 的经典设计。
- **为什么需要支持嵌套计数的关中断 `spinlock`（xv6 模式）？**
  - 单核抢占式内核下，如果任务 A 持有 `g_pmm_lock` 时被时钟中断打断，中断处理程序又尝试获取同一把锁，就会立刻自旋死锁；如果两把锁嵌套获取，简单地“开/关中断”会在释放内层锁时过早恢复中断。
  - 采用 xv6 经典的 `irq_push_off()` / `irq_pop_off()`（维护嵌套深度 `noff` 与最外层进入前的 `intena` 状态），只有在 `noff` 归零且原本中断是开启的，才真正恢复 `SSTATUS_SIE`。
- **为什么 `task_sleep(chan, lk)` 必须接受外部锁参数 `lk`？**
  - 经典的 **Lost Wakeup（丢失唤醒）** 竞态：如果调用者先释放条件锁 `lk` 再调用 `sleep`，唤醒者可能恰好插在两步之间发出 `wakeup`，导致睡眠者永远睡死。
  - 解决方案：在 `task_sleep` 内部先获取 `g_sched_lock`，再释放 `lk`，把“释放条件锁”与“标记 `TASK_SLEEPING`”变为不可分割的原子操作。

---

## 3. 整体架构与关键数据流

### 任务状态机

```text
                kthread_create / user_spawn / task_fork
                                  |
                                  v
                            [TASK_RUNNABLE]
                              |         ^
               schedule_locked|         | 时间片耗尽 / sched_yield()
                              v         |
                            [TASK_RUNNING]
                           /              \
       task_sleep()       /                \ task_exit()
       task_sleep_ticks()/                  \
                        v                    v
                [TASK_SLEEPING]         [TASK_ZOMBIE]
                        |                    |
           task_wakeup()|                    | task_wait() / sched_reap_orphans()
           或 wake_tick |                    v
                        +-> [TASK_RUNNABLE]  释放内核栈/页表/task_struct
```

### `switch_to` 栈切换视角

```text
任务 A 内核栈                                 任务 B 内核栈
+---------------------+                      +---------------------+
| trap_frame / locals |                      | kthread_bootstrap / |
| schedule_locked     |                      | 上次 switch_to 返回点 |
+---------------------+  -- switch_to -->    +---------------------+
prev->context.sp, ra                         next->context.sp, ra
                                             (ret 后直接跳入 B 的 ra!)
```

---

## 4. 核心代码实现拆解

- **`src/include/proc/task.h`**：
  - `MAX_TASKS = 64`，`TASK_KSTACK_PAGES = 2`（每个任务独立 8 KiB 内核栈）。
  - `struct task_context` 严格对齐 `switch.S` 的 14 个 64 位寄存器。
  - `struct task_struct` 统一建模内核线程与用户进程：包含 `pid`/`ppid`/`pgid`、`state`、`kstack`、`satp`/`user_pgtbl`、`trap_frame`、`context`、`sleep_chan`/`wake_tick`、`total_ticks`/`switches`、`parent`。
- **`src/arch/riscv64/switch.S`**：
  - 仅 47 行纯汇编：`sd ra/sp/s0~s11, offset(a0)` → `ld ra/sp/s0~s11, offset(a1)` → `ret`。
- **`src/lib/spinlock.c` & `src/include/lib/spinlock.h`**：
  - 维护 `g_irq_noff` 和 `g_irq_intena`；
  - 使用原子 `__atomic_test_and_set` / `__atomic_clear`，并内置递归加锁检测（`spin_lock: recursive acquire '<name>'`），第一时间暴露死锁 bug。
  - 把 `kprintf`、`pmm`、`kmalloc`、`uart` 全部升级为自旋锁保护的线程安全实现。
- **`src/proc/sched.c`**：
  - `g_idle_task`（PID 0）：复用启动内核栈，负责孤儿进程回收（`sched_reap_orphans`）和空闲时执行 `wfi` 节能降耗。
  - `kthread_bootstrap()`：新线程首次通过 `switch_to` 进入时仍持有 `g_sched_lock`，它负责显式设定 `irq_set_intena(true)` 并释放 `g_sched_lock`，然后调用入口函数 `cur->entry(cur->entry_arg)`，返回后自动 `task_exit(0)`。
  - `schedule_locked()`：切换前严格校验 `irq_noff() == 1`；保存 `saved_intena`（保存在旧任务的内核栈上！），若 `satp` 变化则切换页表并刷新 TLB。
  - `pick_next_locked()`：从 `g_rr_cursor + 1` 开始环形扫描 `MAX_TASKS`，公平轮转所有 `TASK_RUNNABLE` 任务。
  - `sched_on_tick()`：唤醒 `now >= wake_tick` 的定时睡眠任务，递增当前任务 `total_ticks`，扣减 `time_slice`，归零且存在其他可运行任务时触发抢占。

---

## 5. 运用了哪些现代先进思想

1. **最小化上下文切换（Callee-Saved Only）**：仅切换 14 个寄存器，避免在每次调度时无谓保存/恢复 32 个整数和 32 个浮点寄存器。
2. **xv6 锁不变式与中断嵌套模型**：`irq_noff` 嵌套计数 + `schedule_locked()` 入口断言 `irq_noff() == 1`，从机制上杜绝“带着多把锁切换上下文”的灾难性 Bug。
3. **原子条件睡眠（Lost-Wakeup Prevention）**：`task_sleep(chan, lk)` 通过交接锁顺序（acquire `g_sched_lock` → release `lk`）根除丢失唤醒竞态。
4. **孤儿进程收养与 `wfi` 空闲省电**：进程退出时自动将未退出的子进程过继给 PID 0 `idle` 回收资源，避免僵尸进程永久泄漏；无任务可跑时关中断检测后执行 `wfi` 避免空转。

---

## 6. 踩过的坑与验证方式

- **Bug 1：`kconsole` 在打印 `myos>` 后彻底卡死**：
  - **排查过程**：通过 GDB `make debug` 单步跟踪，发现 `pick_next_locked()` 循环条件误写为 `offset < MAX_TASKS`。当 `g_rr_cursor == 1` 且只有 PID 1 可运行时，环绕扫描漏掉了 `idx == g_rr_cursor` 自身，导致错误切回 `idle`。
  - **修复**：改为 `offset <= MAX_TASKS`，覆盖完整一圈。
- **Bug 2：执行 `ps` 触发 `spin_lock: recursive acquire 'kprintf'` 崩溃**：
  - **排查过程**：`sched_print_tasks()` 误用了当时 `kprintf` 尚未支持的左对齐格式 `%-5d`，引发可变参数读取错位和缺页异常；而异常打印又再次调用 `kprintf` 申请 `g_kprintf_lock`，触发递归锁断言！
  - **修复**：改为支持的 `%5d`/`%8s` 右对齐格式。
- **验证方式**：
  - `sched_self_test()` 每次启动双核式并发运行 `worker_a` / `worker_b` 争抢共享计数（校验 `a_iters + b_iters == shared_sum` 且均 `> 0` 证明真实抢占与互斥锁生效），再验证 `sleeper` 睡眠/唤醒退出码 `42` 以及 PMM/堆 **零泄漏**。

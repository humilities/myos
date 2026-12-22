# Phase 4：类 Linux 核心 —— 双态 Trap、VFS、ELF64 与 U-Mode 系统调用

## 1. 我们为什么要做这个 Phase

前 3 个 Phase 所有代码都运行在 S-Mode（最高内核特权级）里，一个指针越界就能把整个系统带崩。真正现代的操作系统必须在 **U-Mode（用户态）** 与 **S-Mode（内核态）** 之间建立铜墙铁壁般的隔离，并提供标准化的**文件系统抽象（VFS）**、**程序加载器（ELF64）** 和 **POSIX / Linux 系统调用 ABI**，让独立编译的用户态程序安全运行。

---

## 2. 为什么这样设计

- **为什么用 `sscratch` 双态不变量，而不是另写一套 U-Mode 向量表？**
  - 在 `trap_entry.S` 中严格维护一条不变量：
    - 在 **S-Mode** 执行时：`sscratch == 0`；
    - 在 **U-Mode** 执行时：`sscratch == 当前任务的 kstack_top`。
  - 进入 Trap 的第一条指令就是原子的 `csrrw sp, sscratch, sp`：如果交换后的 `sp != 0`，说明来自 U-Mode 且我们已经拿到了安全的内核栈；如果 `sp == 0`，说明来自 S-Mode，再换回来继续用当前内核栈。**仅用 3 条指令即可完成零风险特权级栈切换**。
- **为什么每进程页表只共享内核 L2 表项 `[2..511]`，且安全拷贝不依赖 `sstatus.SUM`？**
  - 将用户虚拟地址限制在 `< 2 GiB`（`USER_ADDR_MAX = 0x7FFFFFFF`，仅占 L2 索引 `0` 和 `1`），内核直接共享 `[2..511]` 的 L2 项，进程切换无需拷贝内核映射；
  - `copy_from_user` / `copy_to_user` / `copy_str_from_user` 显式软件遍历用户页表并校验 `PTE_V | PTE_U`（及 `PTE_R`/`PTE_W`），再通过内核直映访问物理页。这样既避免恶意用户指针读取内核内存，也不必临时开启危险的 `SSTATUS_SUM`。
- **为什么直接对齐 Linux `riscv64` 系统调用号？**
  - 使用 `include/uapi/asm-generic/unistd.h` 的标准编号（如 `SYS_read=63`, `SYS_write=64`, `SYS_openat=56`, `SYS_clone=220`, `SYS_execve=221`），未来无需转译层即可与标准 POSIX/Linux 生态无缝对话。
- **为什么选用 USTAR `initramfs`（而非一开始就啃复杂硬盘驱动）？**
  - 把 `build/initramfs.tar` 通过 `.incbin`（`initramfs_blob.S`）直接链接进内核映像，解耦“文件系统 + 用户态启动”与“块设备驱动”的复杂度，让 VFS、ELF64 和用户态程序先快速闭环。

---

## 3. 整体架构与关键数据流

### 用户态系统调用全链路

```mermaid
sequenceDiagram
    participant U as U-Mode 进程 (sscratch=kstack_top)
    participant ASM as trap_entry.S
    participant T as trap_handler(tf)
    participant S as syscall_dispatch(tf)

    U->>ASM: ecall (a7=syscall_nr, a0..a5=args)
    ASM->>ASM: csrrw sp, sscratch, sp (切换至内核栈)
    ASM->>T: 保存 288B trap_frame, 清 sscratch=0
    T->>T: tf->sepc += 4 并开启 SSTATUS_SIE
    T->>S: 分发系统调用 (copy_from_user / copy_to_user)
    S-->>T: 返回值写入 tf->a0
    T->>T: 关 SSTATUS_SIE, 检查 pending signals
    T->>ASM: trap_return: 重新停放 kstack_top 到 sscratch
    ASM-->>U: 恢复 user_sp 并 sret 返回 U-Mode
```

### 每进程 Sv39 用户空间布局

| 虚拟地址范围 | 区域 | 权限 / 标志 | 说明 |
| :--- | :--- | :--- | :--- |
| `0x7FFFFFFF` | `USER_ADDR_MAX` | 边界 | 限制在 L2 表项 `[0..1]`（`< 2 GiB`） |
| `0x7F000000` 向下 | 用户栈 (`USER_STACK_TOP`) | `U + R + W` | 初始 16 KiB（Phase 6 按需扩至 1 MiB） |
| `0x40000000` 向上 | `USER_MMAP_BASE` | 按 `prot` 设定 | 匿名 / 文件 `mmap` 映射区 |
| `brk_start .. brk_cur` | 用户堆区 | `U + R + W` | `sys_brk` 动态伸缩 |
| `0x00010000+` | ELF64 `PT_LOAD` 段 | `.text` R+X / `.rodata` R / `.data+.bss` R+W | 可执行代码与数据段 |
| `0x00000000` | 空指针保护页 | 未映射 | `NULL` 解引用立即触发缺页 |

---

## 4. 核心代码实现拆解

- **`src/arch/riscv64/trap_entry.S` & `src/arch/riscv64/trap.c`**：
  - 双态 `sscratch` 切换；`trap_return_from(tf)` 供新用户进程首次 `user_bootstrap()` 直接 `sret` 降权进入 U-Mode；
  - 区分用户态异常与内核态异常：U-Mode 缺页/非法指令仅打印 `[user-fault]` 并终止该进程（`task_exit(-11)`），**绝不 panic 拖垮内核**！
- **`src/fs/vfs.c` & `src/include/fs/vfs.h`**：
  - 核心抽象：`struct vnode`（内存目录树节点，`ino`/`type`/`size`/`ops`/`priv`）、`struct vnode_ops`（`read`/`write`/`truncate`/`create`/`close`）、`struct file`（`vnode`/`offset`/`flags`/`refcount`）与每进程 `fds[MAX_FDS]`（默认打开 `0/1/2` 指向 `/dev/console`）。
  - 挂载 `/dev/console`、`/dev/null`、`/dev/zero` 与虚拟 `/proc/version`、`/proc/uptime`、`/proc/meminfo`；实现 `vfs_getdents64()` 输出 Linux 标准变长 `struct linux_dirent64`。
- **`src/fs/initramfs.c` & `src/fs/initramfs_blob.S`**：
  - 用 `.incbin` 内嵌 USTAR 归档，启动时解析 `ustar` 魔数与八进制文件大小，直接将只读文件 `priv` 指向归档内存零拷贝挂载到 VFS。
- **`src/proc/elf.c`**：
  - 解析 ELF64 (`EM_RISCV = 243`) `PT_LOAD` 段，严格校验虚拟地址范围防越界，映射至用户页表并按 `PF_R`/`PF_W`/`PF_X` 设置独立权限；初始化用户栈放置 `argc`/`argv` 并返回入口 `entry` 与 `brk_start`。
- **`src/proc/syscall.c` & `src/include/proc/syscall.h`**：
  - 第一批核心系统调用：`openat (56)`、`close (57)`、`read (63)`、`write (64)`、`getdents64 (61)`、`exit (93)`、`getpid (172)`、`getppid (173)`、`brk (214)`、`munmap (215)`、`clone (220)`、`execve (221)`、`mmap (222)`、`wait4 (260)`、`sched_yield (124)`。
- **`user/` 独立用户空间**：
  - `user/crt0.S`（`_start` 入口）、`user/user.ld`、`user/ulib.h`/`ulib.c`（裸 `ecall` 封装 + `uprintf` + 字符串/内存工具）；
  - 独立程序：`hello`、`ls`、`cat`、`forktest`（全面校验 `fork`/`execve`/`wait4`/`brk`/`mmap`/`/proc`）。

---

## 5. 运用了哪些现代先进思想

1. **`sscratch` 原子双态切换**：RISC-V 官方推荐的零开销特权级栈切换模型，无需额外硬件 TSS/RSP0。
2. **故障隔离（Fault Containment）**：用户态进程崩溃只杀自己并回收页表与内核栈，内核稳如泰山。
3. **显式软件安全拷贝（不依赖 `SUM`）**：比盲目置位 `sstatus.SUM` 更安全，从机制上封堵内核态误解引用用户指针的漏洞类。
4. **Linux `riscv64` 原生 ABI 对齐**：从系统调用号、结构体布局（`linux_dirent64`）到 `ecall` 参数寄存器，直接与上游 Linux 保持一致。

---

## 6. 踩过的坑与验证方式

- **系统调用期间开中断**：如果 `EXC_ECALL_U` 处理期间一直关中断，那么任何阻塞读（如等串口输入或管道）都会锁死整个系统。通过在 `syscall_dispatch(tf)` 前后显式 `csr_set(sstatus, SSTATUS_SIE)` / `csr_clear(sstatus, SSTATUS_SIE)`，实现可抢占、可中断的系统调用。
- **验证方式**：
  - 每次启动运行 `user_self_test()`（`/bin/forktest`），覆盖 `fork`、`execve`、`wait4` 退出码 `77`、`brk`/`mmap`、`/etc/motd`、`/proc/version` 读取，并强制校验测试前后 PMM 空闲页数完全相等（**zero PMM leaks**）。

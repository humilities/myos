# Phase 6：SOTA Linux RISC-V64 ABI —— CoW、惰性 FPU 与 static-PIE

## 1. 我们为什么要做这个 Phase

如果只是做“教学级内核”，`fork` 暴力拷贝所有物理页、忽略浮点寄存器、只支持静态固定地址 `ET_EXEC` 也能糊弄过去。但现代操作系统的核心工程水准体现在：
- **极速零浪费的进程创建**：写时复制（Copy-on-Write）`fork()` + 按需增长用户栈；
- **零无效开销的硬件浮点支持**：基于 `sstatus.FS` 状态机的惰性脏状态 RV64D FPU 切换；
- **现代二进制加载能力**：支持 ASLR/PIE 时代的 **`ET_DYN` static-PIE** ELF64 与完整 Linux `auxv` 辅助向量；
- **真正的 ABI 兼容性**：用真实 Linux 发行版二进制作为冷酷的“试金石”，检验我们的内核设计与现代 Linux `riscv64` ABI 是否真正严丝合缝。

---

## 2. 为什么这样设计

- **为什么做 CoW `fork()` 而不是深拷贝？**
  - Shell 执行任何外部命令都是 `fork()` + 立刻 `execve()`。如果每次 `fork` 都深拷贝几百页内存，刚拷贝完就被 `execve` 全部扔掉，属于巨大浪费。
  - 通过 PMM 页引用计数（`g_refcnt`）和 Sv39 硬件保留位 **`PTE_COW`（RSW bit 8）**，父子进程共享同一物理页并同时标为只读；只有真正发生写入时，才在 Store Page Fault 里按页拷贝一份私有副本。
- **为什么采用“惰性脏状态”FPU 切换（而不是每次上下文切换无条件保存/恢复 32 个浮点寄存器）？**
  - 大多数内核线程与纯整数程序根本不用 FPU；每次 `switch_to` 强行执行 32 条 `fsd` + 32 条 `fld` 会白白增加 260+ 字节内存流量与延迟。
  - 利用 RISC-V 硬件自带的 **`sstatus.FS` 两比特状态机**（`Off / Initial / Clean / Dirty`）：硬件只要执行过浮点指令就会自动置位 `FS = Dirty`。我们在切换时**仅在 `FS == Dirty` 时保存**，仅在该任务 `fpu_used == true` 时恢复，做到精确无损且几乎零开销。
- **为什么保留一份 Alpine BusyBox 1.38.0？**
  - 它**不是** MyOS 的主力 Shell（主力是自研的 `/bin/binary`），而是我们的**外部 Linux ABI 回归测试基准**——能一行源码不改直接运行官方 musl static-PIE 二进制，直接证明我们的 `auxv`、`tp` TLS、FPU、CoW 和 35+ 系统调用实现完全可靠。

---

## 3. 整体架构与关键数据流

### Copy-on-Write (CoW) `fork()` 生命周期

```text
fork() -> vmm_clone_user_pagetable(parent_pt)
  ├─ 对每个可写用户页 (PTE_W):
  │    清除 PTE_W, 置位 PTE_COW (bit 8)
  │    父/子页表同时映射同一 PA
  │    pmm_ref_inc(pa)  (refcnt: 1 -> 2)
  └─ 执行 sfence.vma 刷新 TLB

任意一方写入该页 -> Store/AMO Page Fault (scause = 15)
  └─ vmm_handle_cow_fault(pt, va)
       ├─ 若 refcnt == 1 (另一方已释放/先拷贝):
       │    直接清 PTE_COW、恢复 PTE_W，零拷贝原地升级！
       └─ 若 refcnt > 1:
            pmm_alloc_page() 分配新页 -> memcpy 4 KiB
            更新 PTE 指向新页 (清 PTE_COW, 置 PTE_W)
            pmm_free_page(old_pa) (old refcnt: 2 -> 1)
            vmm_flush_tlb_page(va)
```

### Linux 16 字节对齐初始用户栈布局（`elf_setup_user_stack`）

```text
高地址 USER_STACK_TOP (0x7F000000)
+------------------------------------+
| 16B 随机种子 (AT_RANDOM 指向此处)   |
| AT_EXECFN 可执行文件路径字符串      |
| envp[] 字符串内容 / argv[] 字符串   |
+------------------------------------+
| auxv[]: AT_PHDR, AT_PHENT, AT_PHNUM|
|   AT_PAGESZ, AT_ENTRY, AT_HWCAP,   |
|   AT_CLKTCK, AT_RANDOM, AT_EXECFN, |
|   ..., AT_NULL                     |
| NULL                               |
| envp[0..N-1] 指针数组              |
| NULL                               |
| argv[0..argc-1] 指针数组           |
| argc (uint64_t)                    |  <-- 初始 sp (严格 16 字节对齐!)
+------------------------------------+
低地址 (向下按需生长至 USER_STACK_MAX_SIZE = 1 MiB)
```

---

## 4. 核心代码实现拆解

- **`src/mm/pmm.c`**：
  - 引入 `static uint16_t *g_refcnt` 数组（每页 2 字节，紧随 `g_bitmap` 放置）；
  - 新增 `pmm_ref_inc(pa)`、`pmm_get_ref(pa)`；`pmm_free_page()` 改为递减引用计数，仅当归零时才真正清位图归还物理页。
- **`src/mm/vmm.c` & `src/include/mm/vmm.h`**：
  - `PTE_COW = (1UL << 8)`（Sv39 规范保留给软件的 RSW 字段）；
  - `vmm_clone_user_pagetable()` 实现 CoW 页共享；
  - `vmm_handle_user_page_fault(pt, va, is_store)` 统一处理两类现代缺页：
    1. **CoW 写缺页**：调 `vmm_handle_cow_fault()`；
    2. **用户栈按需增长**：若故障地址落在 `[USER_STACK_TOP - USER_STACK_MAX_SIZE, USER_STACK_TOP)`（最大 1 MiB）且未映射，自动分配并清零新栈页映射。
  - **关键安全细节**：`copy_to_user()` 在内核态写用户地址时若遇到 `PTE_COW` 页，**主动触发 `vmm_handle_cow_fault()`**，防止内核替子进程写 `read()` 缓冲时误修改父进程内存！
  - 新增 `vmm_mprotect()` 动态修改页权限并刷新 TLB。
- **`src/arch/riscv64/fpu.S` & `src/proc/sched.c`**：
  - `fpu_save` / `fpu_restore` 临时打开 `sstatus.FS = Initial`，保存/恢复 `f0~f31`（256 B）与 `fcsr`（4 B），最后原样还原调用者 `sstatus`；
  - `schedule_locked()` 与 `task_fork()` 中仅在 `FS == SSTATUS_FS_DIRTY` 时刷出浮点寄存器，确保 `fork` 后子进程也能继承父进程最新浮点状态。
- **`src/proc/elf.c`**：
  - 支持 `ET_EXEC` 与 **`ET_DYN`（static-PIE，自动加载至 `load_bias = 0x00100000`）**，计算重定位后的 `entry`、`phdr_vaddr` 与 `brk_start`；
  - 构造完整 16 字节对齐 Linux 初始栈与 17 项 `auxv` 辅助向量。
- **`src/proc/syscall.c` & `src/fs/vfs.c`**：
  - 扩展 `tmpfs` 支持 `mkdir`/`unlink`/`rmdir`/`rename`；
  - 补全 35+ Linux `riscv64` 系统调用：`fcntl`/`ioctl`/`mkdirat`/`unlinkat`/`renameat(2)`/`ftruncate`/`faccessat(2)`/`fchdir`/`lseek`/`readv`/`writev`/`ppoll`/`readlinkat`/`newfstatat`/`fstat`/`set_tid_address`/`set_robust_list`/`nanosleep`/`clock_gettime`/`rt_sigprocmask`/UID-GID/PGID-SID/`uname`/`umask`/`sysinfo`/`mprotect`/`prlimit64`/`getrandom`/`sync`、`MAP_FIXED`/文件映射 `mmap` 与 `WNOHANG` `wait4`。

---

## 5. 运用了哪些现代先进思想

1. **Copy-on-Write (CoW) 虚拟内存**：利用页表软件位 RSW 与物理页引用计数，实现 `fork()` 毫秒级创建与“refcnt==1 原地升级”优化。
2. **Demand Paging（按需分页）**：用户栈不再一次性预留 1 MiB 物理内存，初始仅分配 16 KiB，实际用到哪页才分配哪页。
3. **Lazy-Dirty Hardware FPU Switching**：借力硬件 `sstatus.FS` 脏位追踪，避免整数进程上下文切换的浮点开销。
4. **Static-PIE + `auxv` 现代可执行协议**：直接对齐现代 musl/Linux 安全二进制启动规范，不再受限于老式固定地址加载。

---

## 6. 踩过的坑与验证方式

- **下载镜像超时**：`dl-cdn.alpinelinux.org` 在本地网络偶发超时，`Makefile` 将主源切至清华 TUNA 镜像并保留官方源作 fallback，`.cache/busybox` 加入 `.gitignore` 防止误提交二进制。
- **CoW 与 `copy_to_user` 的隐蔽联动**：内核态直接通过直映写入用户页不会触发硬件 Store Page Fault，如果不主动在 `copy_to_user` 中检查 `PTE_COW`，就会污染共享父进程的页面。通过在 `copy_to_user` 写前触发 `vmm_handle_cow_fault` 彻底堵住。
- **验证方式**：
  - `user_self_test()` 验证 CoW `fork` 后子进程改写 `g_shared = 999` 不影响父进程且零 PMM 泄漏；
  - `busybox_self_test()` 使用 Alpine BusyBox 1.38.0 原生执行 `uname -a`、`seq 1 10 | awk`（验证 RV64D 浮点与管道，`awk_sum=55`）、`sha256sum`（与宿主机哈希逐位一致）、`/tmp` 增删改、Ext2 写入与 `free`，**零 `unsupported syscall` 日志**；
  - `e2fsck -fn build/disk.img` 0 错误且重启后 `/disk/bb_persist.txt` 持久化读回成功。

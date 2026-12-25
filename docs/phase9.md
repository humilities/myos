# Phase 9：完整 Ext2 嵌套目录/CRUD、LRU Block Cache 与动态 `/proc` 可观测性

## 1. 我们为什么要做这个 Phase（Motivation）

在 Phase 5 中，MyOS 首次接通了 VirtIO-Blk MMIO v2 与可读写 Ext2（挂载于 `/disk`），但当时为了尽快打通持久化闭环，存储子系统存在几个明显短板：
- **目录扁平且不可删改**：`ext2_mount` 只扫描根目录（inode 2）下的常规文件，忽略子目录；`vfs_mkdir_at` / `vfs_unlink_at` / `vfs_rename_at` 只对 `/tmp` (`tmpfs`) 放行，在 `/disk` 上直接返回 `-EROFS`。
- **无块缓存（直穿磁盘）**：每一次部分块读写、位图扫描、Superblock/BGD 更新和 inode 读写都直接同步触发 VirtIO-Blk MMIO I/O，写放大与延迟都远高于现代内核。
- **单调的静态 `/proc`**：仅提供 `/proc/version`、`uptime`、`meminfo`、`tasks`、`cpuinfo`，缺少 Linux 标准的动态 **`/proc/<pid>/*`**、`/proc/stat`、`/proc/loadavg` 和 `/proc/interrupts`，导致发行版原生 `ps` / `top` 无法运行，也无法从终端直观观察多核中断分布与页表映射。

Phase 9 的目标是把存储路径与内核可观测性升级到**接近现代 Linux 的工程水准**：补齐 Ext2 多级目录与完整增删改、构建 **LRU Write-Back Block Cache**、支持单间接块大文件与任意长度 `ftruncate`，并在 `/proc` 中暴露零陈旧状态的动态进程与系统指标。

---

## 2. 为什么这样设计（Design Rationale & 权衡对比）

| 设计维度 | 简单/教学方案 | Phase 9 选用的 SOTA 方案 | 权衡理由 |
| :--- | :--- | :--- | :--- |
| **块缓冲策略** | 每次读写直接调用 `virtio_blk_read/write_block`（或 Write-Through） | **64 槽位 × 4 KiB LRU Write-Back Block Cache**（哈希链表 O(1) 查找 + 双向 LRU 链表 + 脏块回写 + `bcache_sync()`） | 合并热点元数据/部分块写操作，实测命中率 **98.4%**；`SYS_sync` 与 `halt` 显式刷盘保证 `e2fsck -fn` 零错误 |
| **新块分配写** | `alloc_block` 后先读磁盘再清零 | **`bcache_get_zero()`（Zero-Read-Allocate）** | 新分配块无需触发一次无效的磁盘读取，直接标记 `valid=true, dirty=true` |
| **Ext2 目录与文件接口** | 在 `vfs.c` 中硬编码 `if (is_ext2)` 分支 | 在 `struct vnode_ops` 中抽象 `mkdir`/`unlink`/`rename`/`truncate_len` | VFS 层对 `tmpfs` 与 `ext2` 一视同仁，跨文件系统 `rename` 天然返回 `-EXDEV` |
| **锁顺序设计** | 持有 `g_vfs_lock` 调用 `ext2` | **严格单向锁序**：`g_ext2_lock -> g_bcache_lock -> g_blk_lock`；调用底层 FS 回调前释放 `g_vfs_lock` | 杜绝死锁与跨核等待磁盘 I/O 时阻塞无关 VFS 路径查找 |
| **间接块深度** | 实现单/双/三重间接块 | 仅实现 **12 直接块 + 单间接块（`i_block[12]`）** | 4 KiB 块下仅单间接块即可寻址 4 MiB（已覆盖当前 4 MiB 磁盘镜像 100% 容量），避免死代码 |
| **`/proc/<pid>/*` 生命周期** | 随 `fork`/`exit` 维护静态 VFS 树节点 | **动态 `vnode` + `is_dynamic`/`refcount`（`vnode_put`）** | 零进程创建/销毁额外开销；关闭 `struct file` 或 `vnode_put()` 时立即释放 |
| **`/proc/<pid>/maps` 数据源** | 额外维护影子 VMA 链表 | 直接在 `g_sched_lock` 下遍历真实 **Sv39 `user_pgtbl` 叶子 PTE** 并合并相邻同权区间 | 与硬件页表 100% 一致，绝不存在状态漂移或重复记录 |

---

## 3. 整体架构与关键数据流

### 3.1 存储子系统分层与单向锁序

```mermaid
flowchart TD
    U["用户态（/bin/binary · phase9test · BusyBox）"]
    SYS["系统调用分发（openat / mkdirat / unlinkat / renameat / ftruncate / sync）"]
    VFS["VFS 抽象层（vnode_ops · 释放 g_vfs_lock 后派发）"]
    TMP["tmpfs（/tmp 内存树）"]
    EXT2["Ext2 驱动（嵌套目录 · CRUD · 单间接块 · g_ext2_lock）"]
    BC["LRU Block Cache（64 x 4 KiB · 哈希表 + 双向 LRU · g_bcache_lock）"]
    VBLK["VirtIO-Blk MMIO v2（同步轮询 DMA · g_blk_lock）"]
    DISK["build/disk.img（4 MiB Ext2 · e2fsck -fn 0 错误）"]

    U --> SYS
    SYS --> VFS
    VFS --> TMP
    VFS --> EXT2
    EXT2 --> BC
    BC -->|"Miss 读盘 / 淘汰回写 / sync"| VBLK
    VBLK --> DISK
```

### 3.2 动态 `/proc` 查找与读取时序

```mermaid
sequenceDiagram
    participant App as "用户进程（ps / top / cat）"
    participant VFS as "VFS（vfs_lookup / vfs_getdents64）"
    participant Sched as "调度器（sched.c）"
    participant PT as "Sv39 页表（user_pgtbl）"

    App->>VFS: "openat(/proc) + getdents64"
    VFS->>Sched: "sched_list_pids()"
    Sched-->>VFS: "返回实时 PID 列表（0, 1, ...）"
    VFS-->>App: "静态文件 + self/ + 动态 <pid>/ 目录项"

    App->>VFS: "openat(/proc/self/maps)"
    VFS->>VFS: "proc_lookup_dynamic() 分配动态 vnode (ref=1)"
    App->>VFS: "read()"
    VFS->>Sched: "sched_format_proc_maps(pid)"
    Sched->>PT: "遍历 L2[0..1] -> L1 -> L0 叶子 PTE 并合并同权区间"
    PT-->>Sched: "输出 [stack] / [heap] / [anon] / exec_path 区间"
    Sched-->>App: "返回真实页表映射文本"
    App->>VFS: "close() -> vnode_put() 释放动态 vnode"
```

### 3.3 磁盘与缓存核心数据结构布局

| 组件 | 关键参数 / 布局 | 说明 |
| :--- | :--- | :--- |
| **`bcache_buf`** | `BCACHE_SLOTS = 64`、`BCACHE_BUCKETS = 64`、`BCACHE_MAX_BLK = 4096 B` | 每槽位独立调用 `pmm_alloc_page()` 分配 4 KiB 物理页（总缓冲池 **256 KiB**），不占内核 `.bss` |
| **Ext2 目录项** | `inode (4B)` + `rec_len (2B)` + `name_len (1B)` + `file_type (1B)` + `name[]` | 4 字节对齐；删除非首项时并入前驱 `rec_len` 避免碎片，删除首项时置 `inode = 0` |
| **Ext2 `i_blocks`** | 以 **512 B 扇区** 为单位（每 4 KiB 块占 8 扇区） | 数据块与单间接块均计入；`truncate_len` 与 `unlink` 按精确数递减并在间接块全空时释放间接块本身 |
| **`/proc/<pid>/stat`** | 严格对齐 Linux 39 字段（`pid (comm) state ppid pgrp ... vsize rss ... processor`） | 第 14/15 字段为真实 `utime`/`stime`，第 24 字段为实时 `rss_pages`，第 39 字段为 `last_cpu` |
| **`/proc/meminfo`** | `MemTotal` / `MemFree` / `MemAvailable` / `Buffers` / `Cached` / `SwapTotal` / `SwapFree` | `Buffers` 直接反映 LRU Block Cache 当前有效块占用（256 KiB） |

---

## 4. 核心代码实现拆解

### 4.1 LRU Block Cache
- [bcache.h](file:///d:/c/myos/src/include/fs/bcache.h)、[bcache.c](file:///d:/c/myos/src/fs/bcache.c)：
  - `g_hash[BCACHE_BUCKETS]` 按 `block_idx % BCACHE_BUCKETS` 做链式哈希查找，`g_lru_head` / `g_lru_tail` 维护 MRU 到 LRU 双向链表。
  - `bcache_acquire_internal(block_idx, block_size, zero_fill)`：命中时 `refcount++` 并移至 MRU 头部；未命中时从 `g_lru_tail` 反向寻找首个 `refcount == 0` 的槽位作为 victim，若为脏块则先回写磁盘再复用。
  - `bcache_sync()` 遍历缓冲池回写所有 `valid && dirty` 块并累加 `sync_calls` / `writebacks`；`bcache_format_stats()` 输出 `/proc/bcache` 与调试控制台 `bcache` 命令的格式化文本。

### 4.2 Ext2 嵌套目录、CRUD 与间接块
- [ext2.h](file:///d:/c/myos/src/include/fs/ext2.h)、[ext2.c](file:///d:/c/myos/src/fs/ext2.c)：
  - **全面接入 `bcache`**：`flush_super_locked`、`read_inode_locked`、`write_inode_locked`、位图分配/释放、间接块查找与文件读写全部走 `bcache_get` / `bcache_get_zero` / `bcache_mark_dirty` / `bcache_release`。
  - **完整目录操作**：新增 `dir_find_entry_locked`、`dir_remove_entry_locked`、`dir_is_empty_locked`、`dir_update_dotdot_locked` 与 `free_inode_locked`；`dir_add_entry_locked` 通过 `get_data_block_locked` 扩展，可突破直接块限制。
  - **跨目录 `rename` 不变量**：禁止把目录移入自身子孙（`is_vnode_descendant`）；跨父目录移动目录时同步更新其 `..` 项并精确调整旧/新父目录的 `i_links_count`。
  - **递归挂载**：`mount_dir_recursive(parent_vn, dir_ino, depth)` 在启动时递归构建 `/disk` 下的子目录与文件 VFS 节点（最大深度 `EXT2_MAX_DEPTH = 16` 防恶意镜像栈溢出）。
  - **任意长度截断**：`ext2_file_truncate_len(vn, new_len)` 清零末块尾部，释放多余数据块，并在 `keep_blocks <= 12` 且无剩余间接指针时释放 `i_block[12]`。

### 4.3 VFS 插件化与动态 `/proc`
- [vfs.h](file:///d:/c/myos/src/include/fs/vfs.h)、[vfs.c](file:///d:/c/myos/src/fs/vfs.c)：
  - 扩展 `struct vnode_ops`（`mkdir`、`unlink`、`rename`、`truncate_len`），新增 `vfs_attach_child`、`vfs_detach_and_free_child`、`vfs_move_child` 供底层文件系统在释放自身锁后同步更新内存目录树。
  - 新增 `proc_lookup_dynamic()` 与 `vnode_put()`，支持 `/proc/self/*` 与 `/proc/<pid>/*`（`status`、`cmdline`、`stat`、`maps`），并在 `vfs_getdents64()` 中动态拼接 `/proc` 下的 `self/` 与实时 PID 目录。
  - [syscall.c](file:///d:/c/myos/src/proc/syscall.c)：在 `sys_chdir`、`sys_faccessat`、`sys_newfstatat` 结束路径调用 `vnode_put(vn)` 防泄漏；`SYS_sync` 接入 `ext2_sync()`。

### 4.4 Per-CPU 记账、Sv39 映射与测试套件
- [cpu.h](file:///d:/c/myos/src/include/arch/riscv64/cpu.h)、[trap.c](file:///d:/c/myos/src/arch/riscv64/trap.c)：新增 `user_ticks`、`sys_ticks`、`idle_ticks`、`uart_irqs`、`ext_irqs` 统计；`handle_timer_irq(from_user)` 精确区分用户态/内核态/空闲时间片。
- [task.h](file:///d:/c/myos/src/include/proc/task.h)、[sched.c](file:///d:/c/myos/src/proc/sched.c)：在 `task_struct` 保存 NUL 分隔的 `cmdline`、`utime`/`stime`/`start_tick`；实现 `sched_format_proc_{status,cmdline,stat,maps}`、`sched_format_system_stat`、`sched_format_loadavg`、`sched_format_interrupts`。
- [initramfs.c](file:///d:/c/myos/src/fs/initramfs.c)：补充 `rmdir`、`sync`、`ps`、`top` 四个 BusyBox ABI 基准测试别名（主力交互体验仍为自研 `/bin/binary` 与 `/bin/sysmon`）。
- [kmalloc.c](file:///d:/c/myos/src/mm/kmalloc.c)：将 `INITIAL_HEAP_PAGES` 从 16（64 KiB）上调至 32（128 KiB），防止启动阶段加载 `/bin/forktest` ELF 时触发一次堆扩容误报。
- [ulib.h](file:///d:/c/myos/user/ulib.h)、[ulib.c](file:///d:/c/myos/user/ulib.c)、[phase9test.c](file:///d:/c/myos/user/phase9test.c)、[kmain.c](file:///d:/c/myos/src/kernel/kmain.c)：补齐用户态文件操作包装与启动自检 `phase9_self_test()`；新增控制台 `bcache`、`sync`、`phase9test` 命令，并在 `halt` 关机前自动调用 `ext2_sync()`。

---

## 5. 运用了哪些现代先进思想

1. **哈希 + 双向 LRU 回写式缓冲池（Linux Page/Buffer Cache & xv6 `bcache`）**：O(1) 块索引、`refcount` 防并发淘汰、`bcache_get_zero()` 零读分配与显式 `sync` 回写屏障。
2. **面向对象 VFS 派发（Linux `inode_operations`）**：将 `mkdir`/`unlink`/`rename`/`truncate_len` 解耦为函数指针，核心 VFS 不感知具体磁盘格式。
3. **无陈旧状态的页表自省（Single Source of Truth）**：`/proc/<pid>/maps` 与 `VmRSS` 直接从 Sv39 硬件页表计算，杜绝影子 VMA 列表不同步问题。
4. **Ephemereal 动态 procfs 节点**：仅在路径访问期间构造带引用计数的虚拟 `vnode`，避免进程生命周期与 VFS 树耦合。
5. **严格的跨层单向锁序**：通过先释放 `g_vfs_lock` 再进 `ext2`、以及 `g_ext2_lock -> g_bcache_lock -> g_blk_lock` 的铁律消除多核死锁风险。

---

## 6. 踩过的坑与验证方式

### 6.1 真实 Bug 复盘

| 现象 | 根因分析 | 修复方案 |
| :--- | :--- | :--- |
| **`usertest: PMM page leak (31522 -> 31508)`**（相差 14 页） | `sizeof(struct vnode)` 增加 8 B 与新增 `/proc` 节点后，原有 16 页（64 KiB）初始堆刚好不足以容纳 `/bin/forktest`（53,504 B）的 ELF 临时缓冲，`grow_heap` 一次性向 PMM 申请了 14 页（56 KiB） | 将 `INITIAL_HEAP_PAGES` 调至 `32UL`（128 KiB），并在 `user_self_test()` 中同时校验 `k_after.used_bytes == k_before.used_bytes` |
| **`e2fsck -fn` Pass 1 报告 `Inode 14..19 was part of the orphaned inode list`**（Pass 2–5 全部 0 错误） | 用 `debugfs -R 'stat <14>'` 检查发现 `dtime: 0x00000002`：由于 `ext2_now_sec()` 返回开机秒数（`1..2`），恰好落入 `[1, s_inodes_count=1024]` 区间，被 `e2fsck` 误判为 Ext3/4 orphan 链表指针 | 在 `ext2_now_sec()` 中加上合理 Unix 纪元基准 `1700000000U`，并保持释放后的 `i_mode`/`i_links_count`/`i_blocks` 归零 |
| **控制台单行命令被截断** | `kmain.c` 中 `CMD_BUF_SIZE` 为 128 B，过长的 `busybox ash -c '...'` 测试命令在 127 B 处被截断导致引号未闭合 | 在自研主力 Shell `/bin/binary` 中逐行交互执行多级目录与 `mv`/`sync` 持久化测试 |

### 6.2 WSL2 QEMU（`-smp 4`）与 `e2fsck -fn` 验证结果

- **编译检查**：`make clean && make` 全内核与 13 个自研用户态程序 `-Wall -Wextra -Werror` **零警告、零错误**。
- **启动自检（11 项全通）**：`ebreak`、`mmtest`、`schedtest`、`usertest`（零 PMM/堆泄漏）、`phase5test`、`phase9test`（嵌套目录 + `rename` + 72 KiB 单间接块大文件 + `ftruncate 72K->50K` + 300 KiB 淘汰压测 + `sys_sync` + 动态 `/proc`）、`bbtest`、`ttytest`、`bintest`、`smptest` 全部通过，全程 **0** `PANIC` / `user-fault` / `unsupported syscall`。
- **实测 LRU Block Cache 指标**：
  - `phase9test` 结束：`hits=11901, misses=191, evict=127, wb=113`
  - 进入控制台执行 `bcache`：`Capacity: 64 blocks, Valid: 64, Hits: 11915, Misses: 192, HitRate: 98.4%, Evictions: 128, Writebacks: 113, SyncCalls: 1`
- **实测动态 `/proc` 输出**：
  - `/proc/interrupts`：4 核 Timer（`176 / 177 / 177 / 146`）、PLIC UART0（`4 / 0 / 0 / 0`）、IPI（`46 / 50 / 55 / 57`）、RFNC TLB Shootdown（`348`）。
  - `/proc/stat`：实时 `cpu0..cpu3` 的 user/sys/idle 滴答数、`intr 898`、`ctxt 124`、`processes 41`。
  - `/proc/self/maps`：`00010000-00012000 r-xp 00000000 00:00 0  /bin/cat`、`7effc000-7f000000 rw-p 00000000 00:00 0  [stack]`。
  - 原生 BusyBox `ps` 与 `top -n 1 -b` 零修改正常运行并显示真实 `RSS` / `CPU` / `Buffers: 256K` / `Load average`。
- **双次重启持久化与 `e2fsck -fn`**：
  - Boot 1 在 `/bin/binary` 中创建 `/disk/persist/sub`、写入 `saved_phase9`、重命名为 `kept.txt` 并执行 `sync` + `halt`。
  - `/usr/sbin/e2fsck -fn build/disk.img`：**`rc=0`，Pass 1–5 零错误**（`16/1024 files, 79/1024 blocks`）。
  - Boot 2 重启后自动递归挂载 `/disk/persist/sub/kept.txt` 并读回 `saved_phase9`，再次 `e2fsck -fn`：**`rc=0`，零错误**。

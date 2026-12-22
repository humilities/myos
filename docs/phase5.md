# Phase 5：POSIX 交互与持久化存储 —— 管道、信号、VirtIO-Blk v2 与 Ext2

## 1. 我们为什么要做这个 Phase

Phase 4 跑通了孤立的用户态程序，但还缺少真实 Unix 系统的三大灵魂：
1. **进程间协作（IPC）与控制**：管道 `|`、重定向 `<`/`>`、`cwd` 目录切换与信号（`Ctrl-C`）；
2. **可写内存文件系统（`tmpfs`）**：让程序能在 `/tmp` 自由创建、截断、追加临时文件；
3. **断电不丢数据的持久化存储**：驱动虚拟硬盘并接入真实可读写文件系统（Ext2），让文件跨越 QEMU 重启依然存在。

---

## 2. 为什么这样设计

- **为什么用现代 VirtIO-Blk MMIO v2（`-global virtio-mmio.force-legacy=false`）？**
  - Legacy v1 VirtIO 已被 VirtIO 1.2 规范淘汰；直接实现现代 **MMIO v2 Split Virtqueue**（独立 `desc` / `avail` / `used` 环形缓冲寄存器、标准 `ACKNOWLEDGE → DRIVER → FEATURES_OK → DRIVER_OK` 握手流程），代码更干净且符合当今业界标准。
- **为什么选择 Ext2 而不是自己发明一个玩具文件系统？**
  - 自研玩具 FS 只能自己验证自己，无法用工业级工具校验正确性；
  - 实现真正的 **Ext2**（Superblock、Block Group Descriptor、Block/Inode Bitmap、Inode 表、12 个直接块 + 单级间接块），可以直接用 Linux 官方的 **`mkfs.ext2`** 生成磁盘镜像，并在每次运行后用 **`/usr/sbin/e2fsck -fn build/disk.img`** 做严格的一致性体检！
- **为什么用 `vfs_resolve_path` 统一做路径规范化？**
  - 统一处理相对路径、`.`、`..` 和重复 `/`，避免各文件系统和系统调用各自解析路径引发安全漏洞或不一致。

---

## 3. 整体架构与关键数据流

### VirtIO-Blk MMIO v2 一次扇区读写的 3-描述符请求链

```text
  CPU / virtio_blk.c                          QEMU VirtIO-Blk 设备 (0x10001000)
  +---------------------------+               +------------------------------+
  | desc[0]: virtio_blk_req   | -- NEXT -->   | 读取 type (IN/OUT) + sector  |
  | desc[1]: 512B data buf    | -- NEXT -->   | DMA 读/写扇区载荷            |
  | desc[2]: 1B status byte   |  (WRITE)      | 写入完成状态 (0 = OK)        |
  +---------------------------+               +------------------------------+
        |                                                    ^
        +-- 写入 avail.ring[idx], __sync_synchronize()       |
        +-- avail.idx++, 写 VIRTIO_MMIO_QUEUE_NOTIFY --------+
        +-- 轮询 used.idx 前进，校验 status == 0
```

### POSIX 管道数据流（`cmd1 | cmd2`）

```text
[子进程1: cmd1]  fd=1 (dup3) --> pipe->w_vn --+
                                              |  1 KiB 环形缓冲 + spinlock
                                              |  read_chan / write_chan
[子进程2: cmd2]  fd=0 (dup3) <-- pipe->r_vn --+  readers / writers 引用计数
  * 关键规则: 父进程必须关闭管道两端，否则 cmd2 永远等不到 writers==0 的 EOF！
```

### Ext2 磁盘布局（4 MiB, 4 KiB block, 1024 blocks, 1024 inodes）

```text
Block 0: [ Superblock (偏移 1024B, 魔数 0xEF53) ]
Block 1: [ Block Group Descriptor Table ]
         [ Block Bitmap | Inode Bitmap | Inode Table (256B/inode) ]
         [ 数据块区: 根目录项 (EXT2_ROOT_INO=2) + 文件直接块(0..11) + 一级间接块(12) ]
```

---

## 4. 核心代码实现拆解

- **`src/fs/pipe.c` & `src/include/fs/pipe.h`**：
  - `PIPE_BUF_SIZE = 1024U`，维护 `readers` 和 `writers` 引用计数；
  - 读端遇到 `count == 0 && writers == 0` 返回 `0`（EOF）；写端遇到 `readers == 0` 返回 `-EPIPE (-32)`；缓冲区空/满时调用 `task_sleep` 阻塞并由对端 `task_wakeup`。
- **`src/fs/vfs.c`**：
  - 新增 `vfs_resolve_path(cwd, input, out, out_size)` 规范化 `.`/`..`；
  - 在 `/tmp` 挂载可写 `tmpfs`（动态 `krealloc` 扩容），实现 `O_CREAT`、`O_TRUNC`、`O_APPEND`。
- **`src/drivers/virtio_blk.c`**：
  - 扫描 QEMU `virt` 的 8 个 VirtIO-MMIO 槽位（`0x10001000..0x10008000`，步长 `0x1000`），识别魔数 `0x74726976`（`"virt"`）与设备 ID `2`（Block）；
  - 使用恒等映射的静态 DMA 缓冲（`g_req_hdr` / `g_req_data` / `g_req_status`），保证在任意用户进程 `satp` 页表下发起磁盘读写都不会地址翻译错误；
  - 受 `g_blk_lock` 保护，配合 `__sync_synchronize()` 内存屏障。
- **`src/fs/ext2.c`**：
  - `ext2_mount("/disk")`：校验魔数 `0xEF53`，读取 Superblock、BGD 与根目录（inode 2），将已有文件注册到 VFS `/disk/*`；
  - 实现块/inode 位图分配与释放、inode 读写、12 直接块 + 单级间接块寻址、目录项追加以及 `O_CREAT`/`O_TRUNC`/`O_APPEND` 实时落盘。
- **`src/proc/syscall.c` & `src/proc/sched.c`**：
  - 新增 `getcwd (17)`、`dup (23)`、`dup3 (24)`、`chdir (49)`、`pipe2 (59)`、`kill (129)`、`rt_sigaction (134)`；
  - 为 `task_struct` 增加 `cwd`、`pending_signals`、`sig_handlers[32]`，实现 `SIGINT`/`SIGKILL`/`SIGTERM`/`SIGCHLD` 与前台进程 `Ctrl-C`。
- **用户态工具（`user/`）**：
  - 编写自研交互式 Shell `sh`（Phase 7 已演进为 `binary`）、`echo`、`wc`、`grep` 与 `phase5test`。

---

## 5. 运用了哪些现代先进思想

1. **Modern VirtIO MMIO v2 Split Virtqueue**：抛弃 Legacy v1，使用标准现代虚拟设备握手与描述符链 DMA 协议。
2. **工业级文件系统格式 + 外部 `e2fsck` 验证**：用真实 `mkfs.ext2` 与 `e2fsck -fn` 给内核存储代码当“裁判”，绝不自欺欺人。
3. **一切皆文件的 VFS 统一**：管道、`tmpfs`、Ext2、`/dev`、`/proc` 全都挂在统一的 `vnode_ops` 接口下，`cat`/`wc`/`grep` 无需关心数据来自内存、硬盘还是管道。

---

## 6. 踩过的坑与验证方式

- **Bug 1：重启测试时 `cat /disk/persist.txt` 返回 `-ENOENT` 且目录出现重复 `p5.txt`**：
  - **根因**：`ext2_mount()` 遍历根目录项时指针 `ent` 直接指向共享缓冲 `g_blk_buf`，而循环体内调用 `read_inode_locked()` 覆盖了同一块 `g_blk_buf`，导致后续读到的 `ent->inode`/`ent->name_len` 全是脏数据！
  - **修复**：在 `ext2_mount()` 中使用独立的 `dir_buf[EXT2_MAX_BLOCK]` 保存目录块内容，彻底消除缓冲别名冲突。
- **Bug 2：重定向测试 `cat < /tmp/note.txt` 报错 `usage: cat <path>`**：
  - **修复**：更新 `user/cat.c`，当 `argc < 2` 时从 `STDIN_FD` 读取，符合标准 Unix 行为。
- **Bug 3：脚本批量向串口注入长命令时被截断**：
  - **根因**：原 `UART_RX_BUF_SIZE` 只有 `128` 字节导致突发输入溢出；扩至 `512U`（Phase 7 进一步扩至 `2048U`）。
- **验证方式**：
  - `phase5_self_test()`（`/bin/phase5test`）覆盖管道、重定向、信号、`tmpfs` 与 Ext2 读写；
  - 跨重启持久化验证（一次启动写入 `/disk/persist.txt`，第二次启动读回校验）；
  - `/usr/sbin/e2fsck -fn build/disk.img` 报告 **0 错误**（`13/1024 files, 76/1024 blocks`）。

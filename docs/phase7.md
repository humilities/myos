# Phase 7：现代 Linux TTY 子系统、自研 `binary` Shell 与 `sysmon` TUI

## 1. 我们为什么要做这个 Phase

在 Phase 7 之前，串口输入只是“裸字节转发”——没有 `termios`、没有行规程、`ppoll` 只是立即返回的假实现、自研 Shell 没有行编辑/补全/语法高亮。在**终端优先 / 无头极致体验（Terminal-First）** 的项目定位下，我们必须：
1. 在内核里造出**真正的现代 Linux TTY 子系统与阻塞式 I/O 多路复用**；
2. 汲取 Fish / Zsh 等现代 Shell 的杰出思想，**从零打造属于 MyOS 自己的旗舰 Shell `/bin/binary`**；
3. 打造纯终端下的 ANSI/VT100 彩色系统监控仪表盘 **`/bin/sysmon`**。

---

## 2. 为什么这样设计

- **为什么把时钟升级到 100 Hz？**
  - 早期 10 Hz（100 ms/tick）精度太粗糙：终端编辑器识别 `ESC` 键与方向键序列 `ESC [ A` 的经典窗口只有 **50 ms**。升到 **100 Hz（10 ms/tick）** 并设 `DEFAULT_TIME_SLICE = 2`（20 ms 时间片），既能让 `ppoll` 毫秒级超时精准可靠，又不会让虚拟机的时钟中断负担过重。
- **为什么需要独立的行规程（Line Discipline）与 `g_poll_seq`？**
  - 将“底层 UART 硬件收发”与“终端语义（回显、退格、删词、`Ctrl-C`/`Ctrl-D`、Raw/Canonical 模式）”解耦，正是 Unix/Linux TTY 架构的精髓；
  - 阻塞 `ppoll` / `pselect6` 采用 **`g_poll_seq` 序列号机制**：扫描 FD 前抓拍序列号，睡前在 `g_poll_lock` 下核对序列号未变，从数学上彻底消灭“刚扫描完就来了数据，随后永远睡死”的丢失唤醒竞态。
- **为什么自己重写 `binary` Shell，而不是把 BusyBox `ash` 当主角？**
  - 我们坚持的 SOTA 是**学习顶尖系统的思想并自己实现**，而不是把现成第三方工具包一层。`binary` 零外部 libc 依赖，完全构建在我们自己的 `termios`、`ppoll`、`faccessat`、`getdents64`、`setpgid` 和 `TIOCSPGRP` 之上，却拥有 Fish 级别的实时语法高亮、幽灵自动补全和真实 POSIX 作业控制！

---

## 3. 整体架构与关键数据流

### TTY 与多路复用数据流

```text
  QEMU 终端按键 -> NS16550A RBR -> PLIC IRQ 10 -> uart_handle_irq()
                                                       |
                            +--------------------------+--------------------------+
                            | tty_is_attached() == true                           | false (kconsole)
                            v                                                     v
                     tty_rx_bytes()                                          g_rx_buf (2048B)
               [Line Discipline 状态机]                                           |
          ├─ ISIG: ^C -> flush + task_kill_pgrp(SIGINT)                           v
          ├─ ICANON: VERASE/VKILL/VWERASE/VEOF(^D)/\n -> cooked_buf        tty_kconsole_getc()
          └─ RAW: 字节直入 cooked_buf (按 VMIN/VTIME 读取)
                            |
                            +--> task_wakeup(&rx_chan) + poll_notify() (g_poll_seq++)
                            v
                 [tty_read() / do_poll(): ppoll & pselect6]
```

### 严格单向锁序（零死锁保障）

```text
uart_handle_irq() 不持有 g_uart_rx_lock 调用 tty_rx_bytes()
    => 锁序永远是: g_tty.lock -> g_uart_rx_lock -> g_sched_lock (绝不反向!)
poll_notify() 递增 g_poll_seq 并释放 g_poll_lock 后再调 task_wakeup()
    => 与 poll_sleep_until() 配合实现零丢失唤醒！
```

---

## 4. 核心代码实现拆解

### 内核态
- **`src/include/arch/riscv64/trap.h` & `src/proc/sched.c`**：
  - `TIMER_FREQ_HZ = 100ULL`，`DEFAULT_TIME_SLICE = 2U`；
  - 新增 `SIGQUIT (3)`、`SIGTSTP (20)`、`SIGWINCH (28)`、`task_setpgid`/`task_getpgid`/`task_kill_pgrp`、`task_has_pending_signal`、`task_sleep_timeout`、`poll_get_seq`/`poll_notify`/`poll_sleep_until`、`sched_format_tasks`（供 `/proc/tasks` 使用）；
  - 修复 POSIX 语义：`execve` 重置非 `SIG_IGN` 用户信号处理函数；`SIGINT` 有用户 handler 时不清杀进程，而是消费信号让阻塞 syscall 返回 `-EINTR`；`user_spawn()` 注入 `TERM=xterm-256color`/`PATH=/bin`/`HOME=/tmp`/`LINES=24`/`COLUMNS=80`。
- **`src/include/drivers/tty.h` & `src/drivers/tty.c`**：
  - 精确对齐 Linux `riscv64` ABI：`struct linux_termios`（36 B）、`struct linux_termios2`（44 B）、`struct linux_winsize`；
  - 缓冲：`line_buf[512]`、`cooked_buf[2048]`、`eof_pending`；支持 Canonical（`VERASE`/`VKILL`/`VWERASE`/`VEOF`/`ECHOCTL`）与 Raw（完整 `VMIN`/`VTIME` 语义）以及 `OPOST`/`ONLCR`/`OCRNL`；
  - 完整实现 `TCGETS`/`TCSETS(W/F)`/`TCGETS2`/`TCSETS2(W/F)`/`TCFLSH`/`TIOCGWINSZ`/`TIOCSWINSZ`/`TIOCGPGRP`/`TIOCSPGRP`/`TIOCSCTTY`/`TIOCGSID`/`FIONREAD`/`TIOCOUTQ`；
  - 懒排空 `tty_drain_uart_locked()`：在 `tty_attach()` 前到达串口的突发字节会被按需逐字节拉入当前 `termios` 行规程，避免提前吞掉后续给 `kconsole` 的命令（如 `halt`）。
- **`src/drivers/uart.c`**：
  - `UART_RX_BUF_SIZE` 扩至 `2048U`，移除旧的硬编码 `0x03` 截获逻辑，全部交给 TTY `ISIG` 统一管理。
- **`src/fs/vfs.c`、`src/fs/pipe.c`、`src/proc/syscall.c`**：
  - `vnode_ops` 新增 `poll` 回调；挂载 `/dev/console`、`/dev/tty`、`/dev/ttyS0` 和 `/proc/tasks`；
  - `pipe.c` 实现 `pipe_poll_read`/`pipe_poll_write`、`poll_notify()` 与 `-EINTR`；
  - `syscall.c` 新增 `SYS_pselect6 (72)` 与 `EINTR (4)`，用共享阻塞函数 `do_poll()` 驱动 `ppoll`/`pselect6`；支持 `O_NONBLOCK` 返回 `-EAGAIN`、`kill(-pgid)` 与 32 字节完整 `kernel_sigaction`；`vfs_ftruncate()` 支持 `tmpfs` 任意非负长度。

### 用户态（100% 自研，零外部 libc）
- **`user/crt0.S`**：修复 `_start`，按 Linux 初始栈 `[argc][argv...][NULL][envp...][NULL][auxv...]` 准确向 `main(argc, argv, envp)` 传递 `a0`/`a1`/`a2`。
- **`user/ulib.h` & `user/ulib.c`**：补齐 `termios`/`winsize`/`pollfd`/`timespec`/`utsname`/`sysinfo` 及 `ioctl`/`fcntl`/`ppoll`/`pselect6`/`clock_gettime`/`nanosleep`/`uname`/`sysinfo`/`faccessat`/`setpgid` 封装，修复 32 字节 `sys_sigaction`。
- **`user/binary.c`（`/bin/binary` — 自研旗舰 SOTA Shell，由旧 `sh.c` 演进）**：
  - Raw 模式交互行编辑器（启动子进程前自动切回规范 `termios`，退出干净恢复）；
  - **Fish 风格实时语法高亮**：命令绿/红（通过 `sys_faccessat` 与 `PATH` 实时探测）、操作符品红、引号黄、`$VAR`/`$?` 青、参数亮青、存在路径下划线；
  - **幽灵自动补全（Ghost Autosuggestion）**：暗灰显示最近历史匹配后缀，行尾 `→`/`Ctrl-E`/`Ctrl-F` 一键采纳；
  - **智能 Tab 补全**：命令位补全 builtin / alias / `/bin/*`，参数位补全目录项（目录自动补 `/`，多候选彩色列表）；
  - **执行引擎与作业控制**：`;`/`&&`/`||` 链式执行、多级管道、`<`/`>`/`>>` 重定向、单/双引号、`$VAR`/`$?`、内联 `KEY=VAL`、`alias`、历史持久化（`/tmp/.binary_history`）、`-c` 脚本模式；子管道独立进程组（`setpgid` + `TIOCSPGRP`），`Ctrl-C` 0.02s 杀前台任务且 `binary` 存活。
- **`user/sysmon.c`（`/bin/sysmon` — ANSI 彩色仪表盘 TUI）**：
  - 支持 `--once` 快照与 Raw 备用屏 500 ms `ppoll` 实时刷新，显示 ASCII Logo、终端尺寸、运行时间、彩色 RAM 进度条与可排序/高亮的任务表（`t`/`p`/`r`/`↑`/`↓`/`q`）。
- **`user/ttytest.c`（`/bin/ttytest`）**：Phase 7 自动化回归测试。

---

## 5. 运用了哪些现代先进思想

1. **Unix 分层解耦（硬件驱动 ↔ 行规程 ↔ 多路复用 ↔ 用户态编辑器）**：每一层职责单一、接口正交，既能服务 `binary`/`sysmon`，也能通过标准 Linux ABI 服务 BusyBox `vi`/`less`/`stty`。
2. **序列号防丢失唤醒（Generation Counter Poll）**：用 `g_poll_seq` + `poll_sleep_until` 把复杂的 FD 唤醒队列收敛成几十行无死锁、无竞态的优雅实现。
3. **Fish/Zsh 现代 Shell 人机工程**：把“实时语义反馈（语法高亮）+ 预测性交互（幽灵补全）+ 严格 POSIX 作业控制”全部浓缩在零依赖的 C11 单文件 `binary.c` 中。
4. **Split-ESC 超时解码**：在 `binary` 和 `sysmon` 中都对单独到达的 `0x1B` 做 50~80 ms `ppoll` 探测，兼容慢速串口与分包 PTY 输入。

---

## 6. 踩过的坑与验证方式

- **Bug 1：`sysmon` 首次运行因 `uprintf` 不支持 `%5d`/`%6lu` 崩溃**：
  - 改为在 `user/sysmon.c` 中编写专用 `print_u64_right(val, width)` 右对齐输出，彻底规避格式错位。
- **Bug 2：慢速 PTY 逐字节发送 `\x1b[B` 导致 `sysmon` 误判为单独 `Esc` 退出**：
  - 在 `sysmon.c` 为 `0x1B` 和 `0x1B [` 加上 80 ms `ppoll` 等待后续字节，完美区分方向键与单按 `Esc`。
- **Bug 3：`user/crt0.S` 遗漏 `a2 = envp` 传递**：
  - 让 `binary` 无法接收父进程注入的环境变量。按 Linux 初始栈布局用 5 条 RV64 汇编指令精确算出 `envp` 并传入 `main`。
- **验证方式**：
  - `make clean && make`：`-Wall -Wextra -Werror` 零警告、零错误；
  - 8 项启动自检全部通过（含 `ttytest` 与 `binary_self_test`）；
  - Python PTY 全量交互测试全部通过：
    - `binary` 语法高亮（绿/红）、`Ctrl-C` 取消编辑行、`;`/`&&`/`||`/引号/`$VAR`/`$?`/`>`/`>>`/3 级管道、`cd -`、`↑` 历史、幽灵自动补全（`→` 采纳）、Tab 补全（`/etc/motd`、`sysmon`）、POSIX 作业控制 **`Ctrl-C` 0.02s 终止 `sleep 20` 且 `binary` 存活**、`Ctrl-D` 干净退出；
    - `sysmon --once` 与交互式备用屏 TUI 通过；
    - BusyBox ABI 兼容回归：`stty -a`、`Ctrl-D` EOF、`Ctrl-C` 杀 `sleep 30`、`vi /tmp/vitest.txt`（`:wq`）、`ash` 方向键历史/Tab、`less` 全部通过；
    - 全程 **零 `unsupported syscall` / `PANIC` / `user-fault`**，`/usr/sbin/e2fsck -fn build/disk.img` **0 错误**。

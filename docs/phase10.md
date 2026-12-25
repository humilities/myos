# Phase 10：VirtIO-Net MMIO v2 网卡、自研 TCP/IP 协议栈与 POSIX Socket

## 1. 我们为什么要做这个 Phase（Motivation）

在 Phase 0–9 中，MyOS 已经具备 4 核 SMP、Sv39 CoW 虚拟内存、Linux TTY 行规程、自研旗舰 Shell `/bin/binary`、彩色仪表盘 `/bin/sysmon`、带 LRU Block Cache 的完整 Ext2 持久化存储与动态 `/proc`，但仍是一台**信息孤岛（离线单机）**。

Phase 10 是原定 10 阶段 SOTA 终端优先路线图的收官之作：
- **接通现代虚拟网卡**：通过 **VirtIO-Net MMIO v2**（配合 PLIC 外部中断驱动 RX）对接 QEMU SLIRP 用户态网络，真正接入宿主网络与公网。
- **从零自研分层协议栈**：不引入第三方 lwIP/uIP，亲手实现 **Ethernet → ARP → IPv4 → ICMP / UDP / DNS → 完整 TCP 状态机**，并无缝融入 VFS 文件描述符体系。
- **在纯终端实现真实联网**：提供 Linux `riscv64` 标准 POSIX Socket 系统调用，并从零编写自研终端网络工具 **`/bin/ping`**、**`/bin/nc`**、**`/bin/wget`** 与 **`/bin/nettest`**，打通 DNS 域名解析、ICMP Ping、TCP 双向流与 HTTP 文件下载落盘（`/tmp` 与 `/disk`）。

---

## 2. 为什么这样设计（Design Rationale & 权衡对比）

| 设计维度 | 简单/教学方案 | Phase 10 选用的 SOTA 方案 | 权衡理由 |
| :--- | :--- | :--- | :--- |
| **驱动模式** | Legacy VirtIO v1 + 纯轮询 RX | **Modern VirtIO MMIO v2（12 字节 `virtio_net_hdr`）+ PLIC 硬件中断驱动 RX + `netd` 后台线程兜底** | 符合 VirtIO 1.2 规范；数据包到达立刻由 PLIC 中断唤醒阻塞进程，零轮询空转；`netd` 每 50 ms 驱动 TCP RTO 重传与 `TIME_WAIT` 回收，避免在时钟中断中执行重锁操作 |
| **并发与锁序** | 为每层单独加锁导致 RX/TX 互锁死锁 | **严格无环锁序**：`g_net_lock -> g_vnet_tx_lock`，`g_vnet_rx_lock` 为叶子锁；释放 `g_vnet_rx_lock` 后再调 `net_rx_frame()`；释放 `g_net_lock` 后再唤醒等待者 | 4 核 SMP 下 PLIC RX 中断、用户态 `sendto`/`recvfrom`、`netd` 定时器三路并发绝不死锁 |
| **环回（Loopback）实现** | 在 `net_send_ipv4_locked()` 中直接递归调用 `ipv4_rx_locked()` | **16 槽位软件环回队列 `g_lo_ring` + `net_flush_loopback()`** | 彻底避免自锁递归与栈溢；让 `127.0.0.1` 的 TCP 握手、`fork` 父子双向回显与 UDP `ppoll` 可在纯单机环境确定性测试 |
| **冷启动 ARP 丢包防护** | ARP 未命中直接丢弃首包 | **双保险**：阻塞前预解析 `net_resolve_arp()` + 单包挂起缓冲 `g_arp_pending`（ARP Reply 到达后立即补发） | 无论是 `ping`、DNS UDP 还是 TCP `SYN`，冷 ARP 缓存下首个报文都不会丢失 |
| **Socket 与 VFS 集成** | 独立的 socket fd 表，无法 `read`/`write`/`ppoll` | **引入 `VNODE_SOCKET` 动态 `vnode`**：Socket 即普通 `struct file` | 天然支持 `read`/`write`/`close`（引用计数）、`O_NONBLOCK`、`fcntl` 与 `ppoll`/`pselect6`（驱动 `/bin/nc` 双向多路复用） |
| **DNS 解析分层** | 把 DNS 写死进内核态 | **内核专注 UDP/TCP 传输，用户态 `ulib.c` 实现 RFC 1035 DNS A 记录解析（含 `0xC0` 名称压缩指针）** | 遵循 Unix/Linux 职责分离哲学（类似 glibc/musl `res_query`），内核保持精简干净 |

---

## 3. 整体架构与关键数据流

### 3.1 分层网络协议栈与 VFS Socket 架构

```mermaid
flowchart TD
    U["用户态工具（/bin/ping · /bin/nc · /bin/wget · /bin/nettest）"]
    DNS["ulib RFC 1035 DNS 解析器（UDP 10.0.2.3:53）"]
    SYS["Linux RISC-V64 Socket Syscalls（198..210 / 242 / read / write / ppoll）"]
    VFS["VFS VNODE_SOCKET 桥接层（socket.c）"]
    L4I["ICMP（Echo Req/Reply）"]
    L4U["UDP（每 Socket 8 槽数据报队列）"]
    L4T["TCP 状态机（16 KiB RX 环 + 8 KiB TX 重传 + Backlog）"]
    L3["IPv4 路由与 RFC 1071 校验和（10.0.2.15/24 · GW 10.0.2.2）"]
    LO["软件环回队列 g_lo_ring（127.0.0.1 / 10.0.2.15）"]
    L2["Ethernet + 16 项 ARP 缓存 + Pending 挂起包"]
    DRV["VirtIO-Net MMIO v2（Queue 0 RX 16x2KiB / Queue 1 TX）"]
    SLIRP["QEMU SLIRP 用户态网络（网关 10.0.2.2 · DNS 10.0.2.3 · 外网）"]

    U --> DNS
    U --> SYS
    DNS --> SYS
    SYS --> VFS
    VFS --> L4I
    VFS --> L4U
    VFS --> L4T
    L4I --> L3
    L4U --> L3
    L4T --> L3
    L3 -->|"127.0.0.1 / 本机 IP"| LO
    LO --> L3
    L3 --> L2
    L2 --> DRV
    DRV -->|"PLIC 外部中断 + DMA Virtqueue"| SLIRP
```

### 3.2 TCP 状态机（`src/net/tcp.c`）

```mermaid
stateDiagram-v2
    [*] --> TCP_CLOSED
    TCP_CLOSED --> TCP_LISTEN : "listen()"
    TCP_CLOSED --> TCP_SYN_SENT : "connect() 发 SYN"
    TCP_LISTEN --> TCP_SYN_RCVD : "收 SYN / 分配子 Socket 发 SYN+ACK"
    TCP_SYN_RCVD --> TCP_ESTABLISHED : "收 ACK / 唤醒 accept()"
    TCP_SYN_SENT --> TCP_ESTABLISHED : "收 SYN+ACK / 发 ACK"
    TCP_ESTABLISHED --> TCP_FIN_WAIT_1 : "close()/shutdown(SHUT_WR) 发 FIN"
    TCP_ESTABLISHED --> TCP_CLOSE_WAIT : "收 FIN / 发 ACK (read 返回 0 EOF)"
    TCP_FIN_WAIT_1 --> TCP_FIN_WAIT_2 : "收 FIN 的 ACK"
    TCP_FIN_WAIT_1 --> TCP_CLOSING : "同时收 FIN"
    TCP_FIN_WAIT_2 --> TCP_TIME_WAIT : "收 FIN / 发 ACK"
    TCP_CLOSING --> TCP_TIME_WAIT : "收 ACK"
    TCP_CLOSE_WAIT --> TCP_LAST_ACK : "close() 发 FIN"
    TCP_LAST_ACK --> TCP_CLOSED : "收 ACK"
    TCP_TIME_WAIT --> TCP_CLOSED : "netd 2s 超时回收"
```

### 3.3 关键硬件参数、缓冲区与系统调用布局

| 模块 / 项目 | 关键参数 / 编号 | 说明 |
| :--- | :--- | :--- |
| **VirtIO-Net MMIO v2** | `device_id = 1`、`version = 2`、PLIC `IRQ = 1 + slot` | 协商 `VIRTIO_NET_F_MAC` + `VIRTIO_F_VERSION_1`；12 字节 `virtio_net_hdr`；RX 队列 16 × 2048 B（8 PMM 页） |
| **SLIRP 默认网络配置** | IP `10.0.2.15/24`、GW `10.0.2.2`、DNS `10.0.2.3` | QEMU 启动参数：`-netdev user,id=net0 -device virtio-net-device,netdev=net0,bus=virtio-mmio-bus.1` |
| **TCP 缓冲与定时器** | `MSS = 1460 B`、`RX = 16 KiB`、`TX = 8 KiB`、`RTO = 400 ms`（指数退避 6 次）、`TIME_WAIT = 2 s` | 支持多段 MSS 拆分、重复/重叠序号裁剪与可靠超时重传 |
| **Linux Socket Syscalls** | `socket(198)`、`bind(200)`、`listen(201)`、`accept(202)`、`connect(203)`、`getsockname(204)`、`getpeername(205)`、`sendto(206)`、`recvfrom(207)`、`setsockopt(208)`、`getsockopt(209)`、`shutdown(210)`、`accept4(242)` | 完整对齐 `include/uapi/asm-generic/unistd.h` 与标准 Socket `errno`（88–115） |
| **内核可观测接口** | `/proc/net`、`/proc/interrupts`（`PLIC-virtio-net`）、控制台 `netinfo` / `ping` / `nettest` | 实时查看接口 MAC/IP、收发包与各协议统计、ARP 缓存、活跃 Socket 与网卡中断次数 |

---

## 4. 核心代码实现拆解

### 4.1 现代 VirtIO-Net MMIO v2 驱动
- [virtio_net.h](file:///d:/c/myos/src/include/drivers/virtio_net.h)、[virtio_net.c](file:///d:/c/myos/src/drivers/virtio_net.c)：
  - 扫描 `0x10001000..0x10008000` 探测 `VIRTIO_DEV_NET (1)` 并记录 `g_irq = 1 + slot`；读取硬件 MAC 地址，初始化 Queue 0（RX）与 Queue 1（TX）。
  - `virtio_net_send()` 在 `g_vnet_tx_lock` 下将 12 字节 `virtio_net_hdr`（描述符 0）与原始以太网帧（描述符 1）链式提交至 `txq` 并同步等待设备回写 `tx_used->idx`。
  - `virtio_net_poll_rx()` / `virtio_net_handle_irq()` 在 `g_vnet_rx_lock` 下取出完成帧并立即归还 RX 描述符，随后**释放锁再调用** `net_rx_frame()`。

### 4.2 分层网络核心（Ethernet / ARP / IPv4 / ICMP / UDP）
- [net.h](file:///d:/c/myos/src/include/net/net.h)、[net.c](file:///d:/c/myos/src/net/net.c)：
  - 端序无关的 RFC 1071 校验和 `net_checksum()` 与 TCP/UDP 伪首部校验和 `net_l4_checksum()`。
  - `arp_rx_locked()` 自动响应发往 `10.0.2.15` 的 ARP 请求、维护 16 槽 ARP 缓存并在收到目标 MAC 后立即刷出 `g_arp_pending_pkt`。
  - `net_send_ipv4_locked()` 根据目标 IP 走软件环回队列 `g_lo_ring` 或查路由/ARP 发往网卡；`icmp_rx_locked()` 响应外部 Echo Request 并分发 Echo Reply。
  - `net_daemon_thread` (`netd`) 每 5 ticks（50 ms）驱动 `virtio_net_poll_rx()`、`net_flush_loopback()` 与 `tcp_timer_step_locked()`。

### 4.3 TCP 状态机与 VFS Socket 桥接
- [socket.h](file:///d:/c/myos/src/include/net/socket.h)、[tcp.c](file:///d:/c/myos/src/net/tcp.c)、[socket.c](file:///d:/c/myos/src/net/socket.c)：
  - `tcp_rx_locked()` 实现 `LISTEN`/`SYN_SENT`/`SYN_RCVD`/`ESTABLISHED`/`FIN_WAIT_1`/`FIN_WAIT_2`/`CLOSE_WAIT`/`CLOSING`/`LAST_ACK`/`TIME_WAIT` 全流程与有符号序号差 `(int32_t)(a - b)` 回绕安全处理；无匹配连接时规范回复 `RST`。
  - `sock_create_file()` / `sock_wrap_existing()` 为 Socket 创建动态 `VNODE_SOCKET` 并绑定 `g_socket_vnode_ops`（`read`/`write`/`poll`/`close`）。
  - [syscall.h](file:///d:/c/myos/src/include/proc/syscall.h)、[syscall.c](file:///d:/c/myos/src/proc/syscall.c)：分发全部 13 个 Socket 系统调用，并扩展 `sys_read`/`sys_write`/`sys_lseek`/`fill_stat` 完整支持 `VNODE_SOCKET`（支持 `O_NONBLOCK` 与最高 4096 B 单次写 / 1500 B 单次读）。
  - [trap.c](file:///d:/c/myos/src/arch/riscv64/trap.c)、[cpu.h](file:///d:/c/myos/src/include/arch/riscv64/cpu.h)、[sched.c](file:///d:/c/myos/src/proc/sched.c)、[vfs.c](file:///d:/c/myos/src/fs/vfs.c)、[kmain.c](file:///d:/c/myos/src/kernel/kmain.c)：接入 VirtIO-Net PLIC 中断与 `net_irqs` 统计、注册 `/proc/net`、启动 `netd` 与开机 `net_self_test()`。

### 4.4 自研用户态网络工具与 DNS 解析
- [ulib.h](file:///d:/c/myos/user/ulib.h)、[ulib.c](file:///d:/c/myos/user/ulib.c)：新增 Socket 系统调用包装、`net_parse_ipv4()`、`net_format_ipv4()` 与 RFC 1035 UDP DNS 解析器 `net_dns_resolve()`。
- [ping.c](file:///d:/c/myos/user/ping.c)（`/bin/ping`）：支持 `-c` 次数、`-d` 指定 DNS、主机名自动解析与毫秒级 RTT 统计。
- [nc.c](file:///d:/c/myos/user/nc.c)（`/bin/nc`）：支持 TCP/UDP 客户端及 `-l -p` 监听模式，基于 `ppoll` 同时复用 `STDIN_FD` 与 Socket FD，并在标准输入 EOF 时优雅执行 `shutdown(SHUT_WR)`。
- [wget.c](file:///d:/c/myos/user/wget.c)（`/bin/wget`）：URL 解析、DNS 解析、HTTP/1.0 请求发送、`\r\n\r\n` 响应头剥离，支持 `-O` 保存到 `/tmp` 或 Ext2 `/disk`。
- [nettest.c](file:///d:/c/myos/user/nettest.c)（`/bin/nettest`）：自动化测试环回 UDP + `ppoll`、环回 TCP `listen`/`accept`/`fork`/`connect` 双向回显与 `/proc/net`。

---

## 5. 运用了哪些现代先进思想

1. **VirtIO 1.2 Modern MMIO Split Virtqueue**：摒弃老旧 Legacy MMIO v1，采用严格内存屏障（`fence iorw, iorw`）、12 字节统一网络头与中断驱动 RX 环形缓冲。
2. **Everything is a File（Unix/Linux VFS Socket 模型）**：Socket 复用 VFS `struct file` 引用计数、`ppoll` 事件唤醒序列号与 `O_NONBLOCK` 机制，无需为网络另造一套事件循环。
3. **原子条件睡眠防丢失唤醒**：所有阻塞 Socket 操作统一走 `task_sleep_timeout(net_wait_chan(), net_lock_ptr(), deadline)`，在 4 核 SMP 上彻底消除“检查队列为空 → 睡前 IRQ 到包”的竞态窗口。
4. **分层解耦与单一事实来源**：内核实现标准传输层与 POSIX Socket ABI，应用层协议（DNS / HTTP / Netcat / Ping）100% 放在用户态以零外部依赖自研实现。

---

## 6. 踩过的坑与验证方式

### 6.1 排错记录

| 现象 | 根因分析 | 修复方案 |
| :--- | :--- | :--- |
| `src/net/net.c` 编译报错 `implicit declaration of function 'rdtime'` | `rdtime()` 定义在 `arch/riscv64/csr.h`，`net.c` 与 `tcp.c` 仅包含了 `trap.h` | 在 `net.c` 与 `tcp.c` 顶部补充 `#include "arch/riscv64/csr.h"`，全项目 `-Wall -Wextra -Werror` 零警告通过 |

### 6.2 WSL2 QEMU（`-smp 4` + SLIRP）端到端实测结果

- **编译检查**：`make clean && make` 全内核与 17 个自研用户态程序 `-Wall -Wextra -Werror` **零警告、零错误**。
- **启动全套自检（12 项全通）**：包含 `[test] kernel ping 10.0.2.2 OK`、`[user] nettest PASSED!`、`[test] net self-test passed!` 以及此前全部 Phase 1–9 自检，全程 **0** `PANIC` / `user-fault` / `unsupported syscall`。
- **真实联网与终端工具实测（在自研主力 Shell `/bin/binary` 中执行）**：
  - **Gateway ICMP Ping**：`ping -c 2 10.0.2.2` → `2 packets transmitted, 2 received`。
  - **公网 UDP DNS + ICMP Ping**：`ping -c 1 example.com` → 通过 `10.0.2.3:53` 实时解析出 **`172.66.147.243`**，并收到真实回包 `40 bytes from 172.66.147.243: icmp_seq=1 time=1029 ms`（`1 packets transmitted, 1 received`）。
  - **TCP Netcat（经 SLIRP 访问 WSL2 TCP 回显服务）**：`echo hello_nc_slirp | nc 10.0.2.2 18081` → 收到 `ECHO_SLIRP:hello_nc_slirp` 并优雅 `FIN` 退出。
  - **HTTP 下载并直写 Ext2 `/disk`**：`wget -O /disk/dl.txt http://10.0.2.2:18080/hello.txt` → 返回 `HTTP/1.0 200 OK`，成功落盘并读回完整内容。
  - **多段 MSS 大文件 HTTP 下载**：`wget -O /tmp/large.txt http://10.0.2.2:18080/large.txt` → 18 ms 内完整接收 **`11776 bytes`（256 行）**，`wc` 校验字节数与行数 100% 一致。
- **内核统计与文件系统完整性**：
  - `netinfo`：`RX: 42 pkts (14554 B), TX: 45 pkts (2763 B), arp=2/2 icmp=4/4 udp=2/2 tcp=34/37 drop=0`，ARP 缓存命中 `10.0.2.2` 与 `10.0.2.3`，连接关闭后 **0 泄漏 Socket**。
  - `/proc/interrupts`：`NET: 28 0 0 0 PLIC-virtio-net`，证实 PLIC 硬件中断驱动 RX 正常工作。
  - `/usr/sbin/e2fsck -fn build/disk.img`：**`rc=0`，Pass 1–5 零错误**（`14/1024 files, 77/1024 blocks`，`/disk/dl.txt` 持久化完好）。

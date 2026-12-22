# Phase 2：掌控内存 —— DTB 解析、PMM、Sv39 虚拟内存与内核堆

## 1. 我们为什么要做这个 Phase

在开启虚拟内存之前，所有代码都裸跑在物理地址上，既没有内存隔离，也无法保护只读数据/代码段不被误写，更不知道机器到底有多少真实物理内存。

Phase 2 的目标：
- 不写死 RAM 大小，从 OpenSBI 传入的 **DTB（Flattened Device Tree）** 动态探测物理内存与时间基准频率；
- 建立 **4 KiB 页粒度物理页框分配器（PMM）**，精确避开 OpenSBI、内核镜像与 DTB 自身；
- 开启 RISC-V **Sv39 三级分页**，落实严格 **W^X（Write XOR Execute）** 权限与高半区直接映射；
- 提供 16 字节对齐、支持分裂与合并的内核动态堆分配器 **`kmalloc` / `kcalloc` / `krealloc` / `kfree`**。

---

## 2. 为什么这样设计

- **为什么必须解析 DTB？** 硬编码 `128 MiB` 在 `-m 256M` 或真实开发板上会立刻失效或越界。DTB 是现代 ARM64 / RISC-V / Linux 的标准硬件描述机制。
- **为什么采用“恒等映射 + 高半区直接映射”过渡？** 开启 `satp` 那一条指令前后，CPU 取指的 PC 仍在 `0x8020xxxx` 物理地址附近；先建立内核低地址恒等映射保障取指不断流，同时在 `KERNEL_DIRECT_MAP_BASE = 0xFFFFFFC000000000` 建立全物理 RAM 直映窗口，为后续遍历用户页表、DMA 和安全拷贝打基础。
- **为什么选用位图 PMM + 双向链表合并 `kmalloc`？**
  - 位图 PMM 对 128 MiB（32,768 页）只需 **4 KiB 位图**，逻辑极其直观、支持连续多页分配（`pmm_alloc_pages(n)`，例如 2 页连续内核栈），且 Phase 6 无痛叠加了 `uint16_t *g_refcnt` 引用计数数组。
  - `kmalloc` 采用带 `HEAP_MAGIC ("KMAL")` 校验的双向链表头结构，每次分配强制 16 字节对齐（满足 RV64 ABI），释放时自动向前/向后合并相邻空闲块，避免碎片化。

---

## 3. 整体架构与关键数据流

### Sv39 三级页表转换（39 位虚拟地址）

| 位范围 | `63 .. 39` | `38 .. 30` | `29 .. 21` | `20 .. 12` | `11 .. 0` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **字段** | 符号扩展 | `VPN[2]` | `VPN[1]` | `VPN[0]` | 页内偏移 `offset` |
| **宽度 / 说明** | 与 bit 38 相同 | 9 bit（L2 索引） | 9 bit（L1 索引） | 9 bit（L0 索引） | 12 bit（4 KiB） |

```mermaid
flowchart LR
    SATP["satp.PPN"] --> L2["L2 根页表 (VPN[2])"]
    L2 --> L1["L1 页表 (VPN[1])"]
    L1 --> L0["L0 页表 (VPN[0])"]
    L0 --> PA["4 KiB 物理页 + offset"]
```

### 虚拟地址空间布局

| 虚拟地址范围 | 区域 | 权限 / 标志 | 说明 |
| :--- | :--- | :--- | :--- |
| `0xFFFFFFC000000000` 起 | `KERNEL_DIRECT_MAP_BASE` | `R + W` | 物理 RAM 全量高半区直接映射 |
| `0x0000000080200000` 起 | 内核 `.text` | `R + X` | 严格 W^X（禁止写入） |
| `_rodata_start .. _rodata_end` | 内核 `.rodata` | `R` | 只读常量（禁止写与执行） |
| `_data_start .. _stack_top` | 内核 `.data / .bss / .stack` | `R + W` | 严格 W^X（禁止执行） |
| `0x0000000010000000` | UART0 MMIO | `R + W` | NS16550A 串口寄存器 |
| `0x0000000010001000 .. 0x10008fff` | VirtIO-MMIO 槽位 0..7 | `R + W` | 块/网络等现代 MMIO 外设 |
| `0x000000000C000000` 起 | PLIC MMIO | `R + W` | 平台级中断控制器 |

---

## 4. 核心代码实现拆解

- **`src/mm/dtb.c` & `src/include/mm/dtb.h`**：
  - 校验大端魔数 `0xD00DFEED`，顺序扫描 `FDT_BEGIN_NODE` / `FDT_PROP` / `FDT_END_NODE` token；
  - 提取 `model`、`memory` 节点的 `reg`（`ram_base`, `ram_size`）以及 `cpus` 下的 `timebase-frequency`（QEMU `virt` 为 `10 MHz`）；
  - 记录 `dtb_base` 与 `dtb_size`，供 PMM 标记为保留区域防止误分配。
- **`src/mm/pmm.c` & `src/include/mm/pmm.h`**：
  - 启动时将位图 `g_bitmap`（1 bit/page）与引用计数 `g_refcnt`（Phase 6 新增，2 B/page）紧贴 `_kernel_end` 放置；
  - **关键保护**：先全部标记为“已用”，再释放 `[g_usable_start, g_ram_end)`，然后把 DTB 所在区间 `[dtb_base, dtb_base + dtb_size)` 显式标记为“已用”，确保绝不会覆盖 OpenSBI (`0x80000000..0x8005ffff`)、内核或设备树。
  - 所有操作由 `spinlock g_pmm_lock` 保护（Phase 3 升级为线程安全）。
- **`src/mm/vmm.c` & `src/include/mm/vmm.h`**：
  - `vmm_walk(pt, va, alloc)`：按 `VPN[2] -> VPN[1] -> VPN[0]` 遍历三级页表，按需申请并清零中间页表页；
  - `vmm_map_page` / `vmm_map_range` / `vmm_unmap_page` / `vmm_translate`；
  - `vmm_init()`：完成所有 MMIO、内核 W^X 段与高半区直映后，构造 `satp = (8UL << 60) | (root_pa >> 12)`（模式 8 = Sv39），写入 `satp` 并执行 `sfence.vma zero, zero`。
- **`src/mm/kmalloc.c` & `src/include/mm/kmalloc.h`**：
  - 初始向 PMM 申请 `INITIAL_HEAP_PAGES = 16`（64 KiB），不足时按需扩容（最小 `4` 页，物理连续则自动与尾块合并）；
  - `struct heap_block` 内嵌魔数 `HEAP_MAGIC = 0x4B4D414C` 用于检测越界/重复释放；
  - `split_block()` 分裂多余空间，`kfree()` 双向合并相邻空闲块，并完整实现 `kcalloc` 与 `krealloc`。

---

## 5. 运用了哪些现代先进思想

1. **严格 W^X（Write XOR Execute）安全模型**：彻底杜绝内核中“既可写又可执行”的页面，大幅提高内存安全性。
2. **Linux 风格高半区直接映射（Direct Map）**：内核通过 `KERNEL_DIRECT_MAP_BASE + pa` 可在 O(1) 时间内访问任意物理页，无需反复临时映射。
3. **动态硬件发现（FDT/DTB）**：内核代码零硬编码内存容量，一套镜像自适应不同 QEMU `-m` 配置与真实 RISC-V SoC。
4. **魔数防护 + 内置自检**：`mm_self_test()` 每次启动自动验证 PMM 零泄漏、Sv39 映射/直映别名一致性、以及 `kmalloc`/`kcalloc`/`krealloc`/`kfree` 零泄漏。

---

## 6. 踩过的坑与验证方式

- **OpenSBI PMP 保护区间**：QEMU `virt` 上 OpenSBI v1.8 使用 PMP 锁住了 `0x80000000..0x8005ffff`，S-Mode 内核绝不能去映射或读取该区间，PMM 也必须从 `g_usable_start` 开始释放空闲页。
- **DTB 位置校验**：QEMU `virt` 将 9271 字节 DTB 放在 `0x87e00000`（RAM 尾部附近），若不显式 `mark_range_used` 会在分配大量页后被覆盖导致解析信息失真。
- **验证方式**：
  - `mm_self_test()` 每次启动打印 `[test] mm self-test passed!`；
  - 手动在控制台执行 `fault` 访问未映射地址 `0xFFFFFFDF00000000`，成功触发并捕获 **Sv39 Load Page Fault (`scause code=13`, `stval=0xFFFFFFDF00000000`)**；
  - 执行 `mem` 可实时查看 DTB、PMM、`satp` 与堆分配统计。

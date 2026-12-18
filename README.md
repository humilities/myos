# MyOS

一个从零开始构建的实验性 **x86_64** 操作系统，用于深入理解计算机底层原理、内核设计与系统编程。

## 项目文档

- [详细开发计划书 (PLAN.md)](./PLAN.md)

## 当前状态

- [x] 初始化项目仓库与开发计划书
- [ ] Phase 0: 搭建交叉编译环境与 Hello Kernel（Limine + QEMU）
- [ ] Phase 1: GDT / IDT 与基础中断、键盘/串口驱动
- [ ] Phase 2: 物理与虚拟内存管理（PMM / VMM / Heap）
- [ ] Phase 3: 多任务调度与系统调用
- [ ] Phase 4: VFS、ELF 加载与 Ring 3 用户态
- [ ] Phase 5: 简易 Shell 与趣味扩展

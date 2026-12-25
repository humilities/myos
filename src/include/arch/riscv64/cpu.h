#ifndef MYOS_ARCH_RISCV64_CPU_H
#define MYOS_ARCH_RISCV64_CPU_H

#include "mm/dtb.h"
#include "types.h"

#define MAX_CPUS 8

struct task_struct;

struct cpu {
    int cpu_id;
    uint64_t hartid;
    volatile bool online;

    /* Per-CPU interrupt nesting state for spinlocks */
    int noff;
    bool intena;

    /* Per-CPU scheduler state */
    struct task_struct *current;
    struct task_struct *idle;

    /* Per-CPU accounting */
    uint64_t ticks;
    uint64_t user_ticks;
    uint64_t sys_ticks;
    uint64_t idle_ticks;
    uint64_t uart_irqs;
    uint64_t net_irqs;
    uint64_t ext_irqs;
    uint64_t ipis;
    uint64_t switches;

    void *boot_stack;
};

static inline struct cpu *mycpu(void) {
    struct cpu *c;
    __asm__ volatile("mv %0, tp" : "=r"(c));
    return c;
}

static inline int cpu_id(void) {
    struct cpu *c = mycpu();
    return c ? c->cpu_id : 0;
}

void cpu_init_boot(uint64_t boot_hartid);
void smp_boot_secondaries(const struct boot_mem_info *info);
void smp_secondary_main(uint64_t hartid) __attribute__((noreturn));

struct cpu *smp_cpu(int idx);
int smp_num_cpus(void);
int smp_online_count(void);
uint64_t smp_tlb_shootdown_count(void);

void smp_send_resched_ipi_others(void);
void smp_handle_ipi(void);
void smp_tlb_shootdown_all(void);
void smp_tlb_shootdown_page(uintptr_t va);

size_t smp_format_cpuinfo(char *buf, size_t cap);
void smp_print_cpus(void);

#endif /* MYOS_ARCH_RISCV64_CPU_H */

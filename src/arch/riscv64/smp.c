#include "arch/riscv64/cpu.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/sbi.h"
#include "arch/riscv64/trap.h"
#include "drivers/plic.h"
#include "kprintf.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "proc/task.h"
#include "string.h"

extern void secondary_entry(void);

/* Layout MUST match src/arch/riscv64/smp_entry.S */
struct secondary_boot_args {
    uint64_t stack_top;
    uint64_t kernel_satp;
    uint64_t cpu_ptr;
};

static struct cpu g_cpus[MAX_CPUS];
static struct secondary_boot_args g_boot_args[MAX_CPUS];
static int g_ncpus = 1;
static volatile uint64_t g_tlb_shootdowns = 0;
static char g_isa_str[64] = "rv64imafdc";

static void set_tp(struct cpu *c) {
    __asm__ volatile("mv tp, %0" :: "r"(c) : "memory");
}

void cpu_init_boot(uint64_t boot_hartid) {
    memset(g_cpus, 0, sizeof(g_cpus));
    memset(g_boot_args, 0, sizeof(g_boot_args));
    g_ncpus = 1;
    g_tlb_shootdowns = 0;

    g_cpus[0].cpu_id = 0;
    g_cpus[0].hartid = boot_hartid;
    g_cpus[0].online = true;
    g_cpus[0].noff = 0;
    g_cpus[0].intena = false;
    set_tp(&g_cpus[0]);
}

void smp_boot_secondaries(const struct boot_mem_info *info) {
    if (!info) {
        return;
    }
    if (info->isa_str[0] != '\0') {
        strncpy(g_isa_str, info->isa_str, sizeof(g_isa_str) - 1);
        g_isa_str[sizeof(g_isa_str) - 1] = '\0';
    }

    uint64_t boot_hartid = g_cpus[0].hartid;
    uint64_t ksatp = vmm_kernel_satp();
    int started = 0;

    for (uint32_t i = 0; i < info->num_harts && g_ncpus < MAX_CPUS; i++) {
        uint64_t hartid = info->hart_ids[i];
        if (hartid == boot_hartid) {
            continue;
        }

        int idx = g_ncpus;
        void *stack = pmm_alloc_pages(TASK_KSTACK_PAGES);
        if (!stack) {
            kprintf("[smp ] failed to allocate stack for hart %lu\n", hartid);
            break;
        }

        g_cpus[idx].cpu_id = idx;
        g_cpus[idx].hartid = hartid;
        g_cpus[idx].online = false;
        g_cpus[idx].noff = 0;
        g_cpus[idx].intena = false;
        g_cpus[idx].boot_stack = stack;

        sched_init_cpu_idle(idx, stack, TASK_KSTACK_SIZE);

        g_boot_args[idx].stack_top = (uint64_t)((uintptr_t)stack + TASK_KSTACK_SIZE);
        g_boot_args[idx].kernel_satp = ksatp;
        g_boot_args[idx].cpu_ptr = (uint64_t)(uintptr_t)&g_cpus[idx];
        __sync_synchronize();

        long err = sbi_hart_start(hartid, (uintptr_t)secondary_entry,
                                  (uintptr_t)&g_boot_args[idx]);
        if (err != SBI_SUCCESS) {
            kprintf("[smp ] sbi_hart_start(hart=%lu) failed: %ld\n", hartid, err);
            pmm_free_pages(stack, TASK_KSTACK_PAGES);
            g_cpus[idx].boot_stack = NULL;
            continue;
        }

        g_ncpus++;
        started++;
    }

    if (started > 0) {
        /* Wait for all started secondary harts to mark themselves online */
        for (int idx = 1; idx < g_ncpus; idx++) {
            uint64_t spins = 0;
            while (!g_cpus[idx].online && spins < 50000000ULL) {
                __asm__ volatile("" ::: "memory");
                spins++;
            }
            if (!g_cpus[idx].online) {
                kprintf("[smp ] WARNING: hart %lu (cpu %d) timed out bringing up\n",
                        g_cpus[idx].hartid, idx);
            }
        }
    }

    kprintf("[smp ] brought up %d/%d harts online (boot hart=%lu)\n",
            smp_online_count(), g_ncpus, boot_hartid);
}

void smp_secondary_main(uint64_t hartid) {
    struct cpu *c = mycpu();
    c->hartid = hartid;
    c->current = c->idle;

    trap_init_hart();
    plic_init_hart(hartid);
    csr_set(sie, SIE_SEIE | SIE_SSIE);
    timer_init_hart();

    __sync_synchronize();
    c->online = true;
    __sync_synchronize();

    csr_set(sstatus, SSTATUS_SIE);
    sched_idle_loop();
}

struct cpu *smp_cpu(int idx) {
    if (idx < 0 || idx >= MAX_CPUS) {
        return NULL;
    }
    return &g_cpus[idx];
}

int smp_num_cpus(void) {
    return g_ncpus;
}

int smp_online_count(void) {
    int n = 0;
    for (int i = 0; i < g_ncpus; i++) {
        if (g_cpus[i].online) {
            n++;
        }
    }
    return n;
}

uint64_t smp_tlb_shootdown_count(void) {
    return g_tlb_shootdowns;
}

static uint64_t smp_other_harts_mask(void) {
    struct cpu *self = mycpu();
    uint64_t my_hart = self ? self->hartid : 0ULL;
    uint64_t mask = 0ULL;

    for (int i = 0; i < g_ncpus; i++) {
        if (g_cpus[i].online && g_cpus[i].hartid != my_hart && g_cpus[i].hartid < 64ULL) {
            mask |= (1ULL << g_cpus[i].hartid);
        }
    }
    return mask;
}

void smp_send_resched_ipi_others(void) {
    uint64_t mask = smp_other_harts_mask();
    if (mask != 0ULL) {
        sbi_send_ipi(mask, 0ULL);
    }
}

void smp_handle_ipi(void) {
    struct cpu *c = mycpu();
    if (c) {
        c->ipis++;
    }
}

void smp_tlb_shootdown_all(void) {
    uint64_t mask = smp_other_harts_mask();
    if (mask != 0ULL) {
        __sync_fetch_and_add(&g_tlb_shootdowns, 1ULL);
        sbi_remote_sfence_vma(mask, 0ULL, 0UL, (size_t)-1);
    }
}

void smp_tlb_shootdown_page(uintptr_t va) {
    uint64_t mask = smp_other_harts_mask();
    if (mask != 0ULL) {
        __sync_fetch_and_add(&g_tlb_shootdowns, 1ULL);
        sbi_remote_sfence_vma(mask, 0ULL, PAGE_ALIGN_DOWN(va), PAGE_SIZE);
    }
}

static void ci_append_char(char *buf, size_t cap, size_t *pos, char c) {
    if (*pos + 1 < cap) {
        buf[(*pos)++] = c;
        buf[*pos] = '\0';
    }
}

static void ci_append_str(char *buf, size_t cap, size_t *pos, const char *s) {
    while (*s) {
        ci_append_char(buf, cap, pos, *s++);
    }
}

static void ci_append_u64(char *buf, size_t cap, size_t *pos, uint64_t val) {
    char tmp[24];
    int i = 0;
    if (val == 0) {
        ci_append_char(buf, cap, pos, '0');
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (i > 0) {
        ci_append_char(buf, cap, pos, tmp[--i]);
    }
}

size_t smp_format_cpuinfo(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    size_t pos = 0;

    for (int i = 0; i < g_ncpus; i++) {
        if (!g_cpus[i].online) {
            continue;
        }
        ci_append_str(buf, cap, &pos, "processor\t: ");
        ci_append_u64(buf, cap, &pos, (uint64_t)g_cpus[i].cpu_id);
        ci_append_str(buf, cap, &pos, "\nhart\t\t: ");
        ci_append_u64(buf, cap, &pos, g_cpus[i].hartid);
        ci_append_str(buf, cap, &pos, "\nisa\t\t: ");
        ci_append_str(buf, cap, &pos, g_isa_str);
        ci_append_str(buf, cap, &pos, "\nmmu\t\t: sv39\n\n");
    }
    return pos;
}

void smp_print_cpus(void) {
    kprintf("  CPU  HART   ONLINE       TICKS        IPIS    SWITCHES  CURRENT\n");
    for (int i = 0; i < g_ncpus; i++) {
        struct cpu *c = &g_cpus[i];
        const char *cur_name = c->current ? c->current->name : "-";
        kprintf("%5d  %4lu  %7s  %10lu  %10lu  %10lu  %s\n",
                c->cpu_id, c->hartid,
                c->online ? "yes" : "no",
                c->ticks, c->ipis, c->switches, cur_name);
    }
    kprintf("  remote TLB shootdowns (SBI_EXT_RFNC): %lu\n", g_tlb_shootdowns);
}

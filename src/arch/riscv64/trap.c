#include "arch/riscv64/trap.h"
#include "arch/riscv64/cpu.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/sbi.h"
#include "drivers/plic.h"
#include "drivers/uart.h"
#include "drivers/virtio_net.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/vmm.h"
#include "proc/syscall.h"
#include "proc/task.h"

extern void trap_vector(void);

static volatile uint64_t g_ticks = 0;

static const char *exception_name(uint64_t code) {
    switch (code) {
        case EXC_INST_MISALIGNED:  return "Instruction address misaligned";
        case EXC_INST_ACCESS:      return "Instruction access fault";
        case EXC_ILLEGAL_INST:     return "Illegal instruction";
        case EXC_BREAKPOINT:       return "Breakpoint (ebreak)";
        case EXC_LOAD_MISALIGNED:  return "Load address misaligned";
        case EXC_LOAD_ACCESS:      return "Load access fault";
        case EXC_STORE_MISALIGNED: return "Store/AMO address misaligned";
        case EXC_STORE_ACCESS:     return "Store/AMO access fault";
        case EXC_ECALL_U:          return "Environment call from U-mode";
        case EXC_ECALL_S:          return "Environment call from S-mode";
        case EXC_INST_PAGE_FAULT:  return "Instruction page fault";
        case EXC_LOAD_PAGE_FAULT:  return "Load page fault";
        case EXC_STORE_PAGE_FAULT: return "Store/AMO page fault";
        default:                   return "Unknown exception";
    }
}

static void dump_trap_frame(const struct trap_frame *tf) {
    kprintf("  scause  = 0x%016lx  stval   = 0x%016lx\n", tf->scause, tf->stval);
    kprintf("  sepc    = 0x%016lx  sstatus = 0x%016lx\n", tf->sepc, tf->sstatus);
    kprintf("  ra      = 0x%016lx  sp      = 0x%016lx\n", tf->ra, tf->sp);
    kprintf("  gp      = 0x%016lx  tp      = 0x%016lx\n", tf->gp, tf->tp);
    kprintf("  a0      = 0x%016lx  a1      = 0x%016lx\n", tf->a0, tf->a1);
    kprintf("  a2      = 0x%016lx  a3      = 0x%016lx\n", tf->a2, tf->a3);
    kprintf("  a4      = 0x%016lx  a5      = 0x%016lx\n", tf->a4, tf->a5);
    kprintf("  a6      = 0x%016lx  a7      = 0x%016lx\n", tf->a6, tf->a7);
    kprintf("  t0      = 0x%016lx  t1      = 0x%016lx\n", tf->t0, tf->t1);
    kprintf("  s0      = 0x%016lx  s1      = 0x%016lx\n", tf->s0, tf->s1);
}

static void handle_external_irq(void) {
    uint64_t hartid = mycpu()->hartid;
    uint32_t irq = plic_claim(hartid);
    if (irq == 0) {
        return;
    }

    mycpu()->ext_irqs++;
    if (irq == UART0_IRQ) {
        mycpu()->uart_irqs++;
        uart_handle_irq();
    } else if (virtio_net_is_ready() && irq == virtio_net_irq()) {
        mycpu()->net_irqs++;
        virtio_net_handle_irq();
    } else {
        kprintf("[plic] hart %lu unhandled external IRQ %u\n", hartid, irq);
    }

    plic_complete(hartid, irq);
}

static void handle_timer_irq(bool from_user) {
    mycpu()->ticks++;
    if (cpu_id() == 0) {
        g_ticks++;
    }
    sbi_set_timer(rdtime() + TIMER_INTERVAL);
    if (irq_noff() == 0 && sched_on_tick(from_user)) {
        sched_yield();
    }
}

void trap_init_hart(void) {
    /* Invariant: sscratch == 0 while executing in S-Mode */
    csr_write(sscratch, 0);
    /* Direct mode: lower 2 bits of stvec are 00 (trap_vector is 4-byte aligned) */
    csr_write(stvec, (uintptr_t)trap_vector);
}

void trap_init(uint64_t hartid) {
    UNUSED(hartid);
    trap_init_hart();
}

void timer_init_hart(void) {
    sbi_set_timer(rdtime() + TIMER_INTERVAL);
    csr_set(sie, SIE_STIE);
}

void timer_init(void) {
    g_ticks = 0;
    timer_init_hart();
}

uint64_t timer_get_ticks(void) {
    return g_ticks;
}

void trap_handler(struct trap_frame *tf) {
    uint64_t is_irq = tf->scause & SCAUSE_INTERRUPT_MASK;
    uint64_t code   = tf->scause & SCAUSE_CODE_MASK;
    bool from_user  = (tf->sstatus & SSTATUS_SPP) == 0;

    if (from_user && task_current()) {
        task_current()->trap_frame = tf;
    }

    if (is_irq) {
        switch (code) {
            case IRQ_S_TIMER:
                handle_timer_irq(from_user);
                break;
            case IRQ_S_EXT:
                handle_external_irq();
                break;
            case IRQ_S_SOFT:
                csr_clear(sip, SIE_SSIE);
                smp_handle_ipi();
                if (sched_is_running() && irq_noff() == 0 &&
                    mycpu()->current == mycpu()->idle) {
                    sched_yield();
                }
                break;
            default:
                kprintf("[trap] unexpected interrupt: cause=%lu\n", code);
                break;
        }
        if ((tf->sstatus & SSTATUS_SPP) == 0) {
            task_check_signals(tf);
        }
        return;
    }

    /* System call from U-Mode */
    if (code == EXC_ECALL_U) {
        tf->sepc += 4ULL;
        /* Allow timer/UART interrupts during blocking syscalls */
        csr_set(sstatus, SSTATUS_SIE);
        syscall_dispatch(tf);
        csr_clear(sstatus, SSTATUS_SIE);
        task_check_signals(tf);
        return;
    }

    /* Handle breakpoint gracefully so we can verify exception recovery */
    if (code == EXC_BREAKPOINT && (tf->sstatus & SSTATUS_SPP) != 0) {
        uint16_t inst_low = *(const uint16_t *)(uintptr_t)tf->sepc;
        uint64_t inst_len = ((inst_low & 0x3U) == 0x3U) ? 4ULL : 2ULL;
        kprintf("[trap] caught %s at sepc=0x%016lx (len=%lu), resuming...\n",
                exception_name(code), tf->sepc, inst_len);
        tf->sepc += inst_len;
        return;
    }

    /* Resolve CoW and demand-paged stack faults from U-Mode */
    if (from_user && (code == EXC_LOAD_PAGE_FAULT || code == EXC_STORE_PAGE_FAULT)) {
        struct task_struct *cur = task_current();
        if (cur && cur->user_pgtbl &&
            vmm_handle_user_page_fault(cur->user_pgtbl, tf->stval,
                                       code == EXC_STORE_PAGE_FAULT) == 0) {
            return;
        }
    }

    /* Terminate offending U-Mode process instead of panicking the kernel */
    if ((tf->sstatus & SSTATUS_SPP) == 0) {
        struct task_struct *cur = task_current();
        kprintf("[user-fault] pid=%d (%s): %s (code=%lu) sepc=0x%016lx stval=0x%016lx\n",
                cur ? cur->pid : -1, cur ? cur->name : "?",
                exception_name(code), code, tf->sepc, tf->stval);
        task_exit(-11);
    }

    kprintf("\n[trap] UNHANDLED EXCEPTION: %s (code=%lu)\n",
            exception_name(code), code);
    dump_trap_frame(tf);
    panic("Fatal S-Mode exception");
}

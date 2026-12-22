#include "lib/spinlock.h"
#include "arch/riscv64/cpu.h"
#include "arch/riscv64/csr.h"
#include "kprintf.h"

void push_off(void) {
    bool old = (csr_read(sstatus) & SSTATUS_SIE) != 0;
    csr_clear(sstatus, SSTATUS_SIE);
    struct cpu *c = mycpu();
    if (c->noff == 0) {
        c->intena = old;
    }
    c->noff++;
}

void pop_off(void) {
    if ((csr_read(sstatus) & SSTATUS_SIE) != 0) {
        panic("pop_off: called with interrupts enabled");
    }
    struct cpu *c = mycpu();
    if (c->noff < 1) {
        panic("pop_off: cpu %d nesting underflow (%d)", c->cpu_id, c->noff);
    }
    c->noff--;
    if (c->noff == 0 && c->intena) {
        csr_set(sstatus, SSTATUS_SIE);
    }
}

int irq_noff(void) {
    return mycpu()->noff;
}

bool irq_get_intena(void) {
    return mycpu()->intena;
}

void irq_set_intena(bool enabled) {
    mycpu()->intena = enabled;
}

void spin_init(struct spinlock *lk, const char *name) {
    lk->locked = 0U;
    lk->owner_cpu = -1;
    lk->name = name;
}

void spin_lock(struct spinlock *lk) {
    push_off();
    int me = cpu_id();
    if (lk->locked != 0U && lk->owner_cpu == me) {
        panic("spin_lock: cpu %d recursive acquire '%s'", me, lk->name ? lk->name : "?");
    }
    while (__sync_lock_test_and_set(&lk->locked, 1U) != 0U) {
        /* spin */
    }
    __sync_synchronize();
    lk->owner_cpu = me;
}

void spin_unlock(struct spinlock *lk) {
    if (lk->locked == 0U) {
        panic("spin_unlock: lock '%s' not held", lk->name ? lk->name : "?");
    }
    lk->owner_cpu = -1;
    __sync_synchronize();
    __sync_lock_release(&lk->locked);
    pop_off();
}

bool spin_holding(const struct spinlock *lk) {
    return lk && (lk->locked != 0U) && (lk->owner_cpu == cpu_id());
}

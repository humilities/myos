#include "lib/spinlock.h"
#include "arch/riscv64/csr.h"
#include "kprintf.h"

/* Single-hart interrupt nesting state */
static int g_noff = 0;
static bool g_intena = false;

void push_off(void) {
    bool old = (csr_read(sstatus) & SSTATUS_SIE) != 0;
    csr_clear(sstatus, SSTATUS_SIE);
    if (g_noff == 0) {
        g_intena = old;
    }
    g_noff++;
}

void pop_off(void) {
    if ((csr_read(sstatus) & SSTATUS_SIE) != 0) {
        panic("pop_off: called with interrupts enabled");
    }
    if (g_noff < 1) {
        panic("pop_off: nesting underflow (%d)", g_noff);
    }
    g_noff--;
    if (g_noff == 0 && g_intena) {
        csr_set(sstatus, SSTATUS_SIE);
    }
}

int irq_noff(void) {
    return g_noff;
}

bool irq_get_intena(void) {
    return g_intena;
}

void irq_set_intena(bool enabled) {
    g_intena = enabled;
}

void spin_init(struct spinlock *lk, const char *name) {
    lk->locked = 0U;
    lk->name = name;
}

void spin_lock(struct spinlock *lk) {
    push_off();
    if (lk->locked != 0U) {
        panic("spin_lock: recursive acquire '%s'", lk->name ? lk->name : "?");
    }
    while (__sync_lock_test_and_set(&lk->locked, 1U) != 0U) {
        /* spin */
    }
    __sync_synchronize();
}

void spin_unlock(struct spinlock *lk) {
    if (lk->locked == 0U) {
        panic("spin_unlock: lock '%s' not held", lk->name ? lk->name : "?");
    }
    __sync_synchronize();
    __sync_lock_release(&lk->locked);
    pop_off();
}

bool spin_holding(const struct spinlock *lk) {
    return lk && (lk->locked != 0U);
}

#ifndef MYOS_LIB_SPINLOCK_H
#define MYOS_LIB_SPINLOCK_H

#include "types.h"

struct spinlock {
    volatile uint32_t locked;
    volatile int owner_cpu;
    const char *name;
};

#define SPINLOCK_INIT(n) { .locked = 0U, .owner_cpu = -1, .name = (n) }

void push_off(void);
void pop_off(void);
int irq_noff(void);
bool irq_get_intena(void);
void irq_set_intena(bool enabled);

void spin_init(struct spinlock *lk, const char *name);
void spin_lock(struct spinlock *lk);
void spin_unlock(struct spinlock *lk);
bool spin_holding(const struct spinlock *lk);

#endif /* MYOS_LIB_SPINLOCK_H */

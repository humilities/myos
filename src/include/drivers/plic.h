#ifndef MYOS_DRIVERS_PLIC_H
#define MYOS_DRIVERS_PLIC_H

#include "types.h"

/* QEMU virt machine PLIC base address */
#define PLIC_BASE 0x0C000000UL

void plic_init(void);
void plic_init_hart(uint64_t hartid);
void plic_enable_irq(uint64_t hartid, uint32_t irq, uint32_t priority);
uint32_t plic_claim(uint64_t hartid);
void plic_complete(uint64_t hartid, uint32_t irq);

#endif /* MYOS_DRIVERS_PLIC_H */

#include "drivers/plic.h"

/* QEMU virt PLIC register offsets (hart h S-mode context = 2*h + 1) */
#define PLIC_PRIORITY(irq)        (PLIC_BASE + (uint64_t)(irq) * 4UL)
#define PLIC_SENABLE(hart, word)  (PLIC_BASE + 0x2080UL + (hart) * 0x100UL + (uint64_t)(word) * 4UL)
#define PLIC_STHRESHOLD(hart)     (PLIC_BASE + 0x201000UL + (hart) * 0x2000UL)
#define PLIC_SCLAIM(hart)         (PLIC_BASE + 0x201004UL + (hart) * 0x2000UL)

static inline void mmio_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

static inline uint32_t mmio_read32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

void plic_init(void) {
    /* Global PLIC initialization hook (per-IRQ priorities set via plic_enable_irq) */
}

void plic_init_hart(uint64_t hartid) {
    /* Accept all interrupts with priority > 0 for this hart's S-mode context */
    mmio_write32(PLIC_STHRESHOLD(hartid), 0U);
}

void plic_enable_irq(uint64_t hartid, uint32_t irq, uint32_t priority) {
    if (irq == 0 || irq >= 1024) {
        return;
    }
    mmio_write32(PLIC_PRIORITY(irq), priority);

    uint32_t word = irq / 32U;
    uint32_t bit  = irq % 32U;
    uintptr_t reg = PLIC_SENABLE(hartid, word);
    mmio_write32(reg, mmio_read32(reg) | (1U << bit));
}

uint32_t plic_claim(uint64_t hartid) {
    return mmio_read32(PLIC_SCLAIM(hartid));
}

void plic_complete(uint64_t hartid, uint32_t irq) {
    mmio_write32(PLIC_SCLAIM(hartid), irq);
}

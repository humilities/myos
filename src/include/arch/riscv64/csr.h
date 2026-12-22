#ifndef MYOS_ARCH_RISCV64_CSR_H
#define MYOS_ARCH_RISCV64_CSR_H

#include "types.h"

/* satp mode bits (RV64) */
#define SATP_MODE_BARE (0UL << 60)
#define SATP_MODE_SV39 (8UL << 60)

/* sstatus bits */
#define SSTATUS_SIE        (1UL << 1)  /* Supervisor Interrupt Enable */
#define SSTATUS_SPIE       (1UL << 5)  /* Previous SIE */
#define SSTATUS_SPP        (1UL << 8)  /* Previous Privilege (0=U, 1=S) */
#define SSTATUS_FS_MASK    (3UL << 13) /* Floating-point Unit Status */
#define SSTATUS_FS_OFF     (0UL << 13)
#define SSTATUS_FS_INITIAL (1UL << 13)
#define SSTATUS_FS_CLEAN   (2UL << 13)
#define SSTATUS_FS_DIRTY   (3UL << 13)

/* sie / sip bits */
#define SIE_SSIE (1UL << 1)      /* Supervisor Software Interrupt */
#define SIE_STIE (1UL << 5)      /* Supervisor Timer Interrupt */
#define SIE_SEIE (1UL << 9)      /* Supervisor External Interrupt */

/* scause definitions (RV64) */
#define SCAUSE_INTERRUPT_MASK (1UL << 63)
#define SCAUSE_CODE_MASK      (~SCAUSE_INTERRUPT_MASK)

/* Interrupt cause codes */
#define IRQ_S_SOFT  1UL
#define IRQ_S_TIMER 5UL
#define IRQ_S_EXT   9UL

/* Synchronous exception cause codes */
#define EXC_INST_MISALIGNED  0UL
#define EXC_INST_ACCESS      1UL
#define EXC_ILLEGAL_INST     2UL
#define EXC_BREAKPOINT       3UL
#define EXC_LOAD_MISALIGNED  4UL
#define EXC_LOAD_ACCESS      5UL
#define EXC_STORE_MISALIGNED 6UL
#define EXC_STORE_ACCESS     7UL
#define EXC_ECALL_U          8UL
#define EXC_ECALL_S          9UL
#define EXC_INST_PAGE_FAULT  12UL
#define EXC_LOAD_PAGE_FAULT  13UL
#define EXC_STORE_PAGE_FAULT 15UL

#define csr_read(csr)                                         \
    ({                                                        \
        uint64_t __val;                                       \
        __asm__ volatile("csrr %0, " #csr : "=r"(__val));     \
        __val;                                                \
    })

#define csr_write(csr, val)                                   \
    ({                                                        \
        uint64_t __val = (uint64_t)(val);                     \
        __asm__ volatile("csrw " #csr ", %0" : : "r"(__val)); \
    })

#define csr_set(csr, val)                                     \
    ({                                                        \
        uint64_t __val = (uint64_t)(val);                     \
        __asm__ volatile("csrs " #csr ", %0" : : "r"(__val)); \
    })

#define csr_clear(csr, val)                                   \
    ({                                                        \
        uint64_t __val = (uint64_t)(val);                     \
        __asm__ volatile("csrc " #csr ", %0" : : "r"(__val)); \
    })

static inline uint64_t rdtime(void) {
    uint64_t val;
    __asm__ volatile("rdtime %0" : "=r"(val));
    return val;
}

#endif /* MYOS_ARCH_RISCV64_CSR_H */

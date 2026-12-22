#ifndef MYOS_ARCH_RISCV64_SBI_H
#define MYOS_ARCH_RISCV64_SBI_H

#include "types.h"

/* Standard SBI v0.2+ Extension IDs */
#define SBI_EXT_BASE 0x10L
#define SBI_EXT_TIME 0x54494D45L /* "TIME" */
#define SBI_EXT_IPI  0x735049L   /* "sPI"  */
#define SBI_EXT_RFNC 0x52464E43L /* "RFNC" */
#define SBI_EXT_HSM  0x48534DL   /* "HSM"  */
#define SBI_EXT_SRST 0x53525354L /* "SRST" */

/* Legacy SBI v0.1 Extension IDs (fallback) */
#define SBI_LEGACY_SET_TIMER       0x00L
#define SBI_LEGACY_CONSOLE_PUTCHAR 0x01L
#define SBI_LEGACY_SHUTDOWN        0x08L

/* SBI error codes */
#define SBI_SUCCESS           0L
#define SBI_ERR_NOT_SUPPORTED -2L

/* SRST reset types & reasons */
#define SBI_SRST_TYPE_SHUTDOWN   0U
#define SBI_SRST_REASON_NONE     0U

struct sbiret {
    long error;
    long value;
};

struct sbiret sbi_ecall(long ext, long fid,
                        uint64_t arg0, uint64_t arg1, uint64_t arg2,
                        uint64_t arg3, uint64_t arg4, uint64_t arg5);

void sbi_set_timer(uint64_t stime_value);
long sbi_send_ipi(uint64_t hart_mask, uint64_t hart_mask_base);
long sbi_remote_fence_i(uint64_t hart_mask, uint64_t hart_mask_base);
long sbi_remote_sfence_vma(uint64_t hart_mask, uint64_t hart_mask_base,
                           uintptr_t start_addr, size_t size);
long sbi_hart_start(uint64_t hartid, uintptr_t start_addr, uint64_t opaque);
long sbi_hart_get_status(uint64_t hartid);
void sbi_shutdown(void) __attribute__((noreturn));
long sbi_get_spec_version(void);

#endif /* MYOS_ARCH_RISCV64_SBI_H */

#ifndef MYOS_ARCH_RISCV64_SBI_H
#define MYOS_ARCH_RISCV64_SBI_H

#include "types.h"

/* Standard SBI v0.2+ Extension IDs */
#define SBI_EXT_BASE 0x10L
#define SBI_EXT_TIME 0x54494D45L /* "TIME" */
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
void sbi_shutdown(void) __attribute__((noreturn));
long sbi_get_spec_version(void);

#endif /* MYOS_ARCH_RISCV64_SBI_H */

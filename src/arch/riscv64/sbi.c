#include "arch/riscv64/sbi.h"

struct sbiret sbi_ecall(long ext, long fid,
                        uint64_t arg0, uint64_t arg1, uint64_t arg2,
                        uint64_t arg3, uint64_t arg4, uint64_t arg5) {
    register uint64_t a0 __asm__("a0") = arg0;
    register uint64_t a1 __asm__("a1") = arg1;
    register uint64_t a2 __asm__("a2") = arg2;
    register uint64_t a3 __asm__("a3") = arg3;
    register uint64_t a4 __asm__("a4") = arg4;
    register uint64_t a5 __asm__("a5") = arg5;
    register long a6 __asm__("a6") = fid;
    register long a7 __asm__("a7") = ext;

    __asm__ volatile("ecall"
                     : "+r"(a0), "+r"(a1)
                     : "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a6), "r"(a7)
                     : "memory");

    struct sbiret ret;
    ret.error = (long)a0;
    ret.value = (long)a1;
    return ret;
}

long sbi_get_spec_version(void) {
    struct sbiret ret = sbi_ecall(SBI_EXT_BASE, 0, 0, 0, 0, 0, 0, 0);
    if (ret.error != SBI_SUCCESS) {
        return 0;
    }
    return ret.value;
}

void sbi_set_timer(uint64_t stime_value) {
    struct sbiret ret = sbi_ecall(SBI_EXT_TIME, 0, stime_value, 0, 0, 0, 0, 0);
    if (ret.error == SBI_ERR_NOT_SUPPORTED) {
        sbi_ecall(SBI_LEGACY_SET_TIMER, 0, stime_value, 0, 0, 0, 0, 0);
    }
}

long sbi_send_ipi(uint64_t hart_mask, uint64_t hart_mask_base) {
    struct sbiret ret = sbi_ecall(SBI_EXT_IPI, 0, hart_mask, hart_mask_base, 0, 0, 0, 0);
    return ret.error;
}

long sbi_remote_fence_i(uint64_t hart_mask, uint64_t hart_mask_base) {
    struct sbiret ret = sbi_ecall(SBI_EXT_RFNC, 0, hart_mask, hart_mask_base, 0, 0, 0, 0);
    return ret.error;
}

long sbi_remote_sfence_vma(uint64_t hart_mask, uint64_t hart_mask_base,
                           uintptr_t start_addr, size_t size) {
    struct sbiret ret = sbi_ecall(SBI_EXT_RFNC, 1, hart_mask, hart_mask_base,
                                  (uint64_t)start_addr, (uint64_t)size, 0, 0);
    return ret.error;
}

long sbi_hart_start(uint64_t hartid, uintptr_t start_addr, uint64_t opaque) {
    struct sbiret ret = sbi_ecall(SBI_EXT_HSM, 0, hartid, (uint64_t)start_addr, opaque, 0, 0, 0);
    return ret.error;
}

long sbi_hart_get_status(uint64_t hartid) {
    struct sbiret ret = sbi_ecall(SBI_EXT_HSM, 2, hartid, 0, 0, 0, 0, 0);
    if (ret.error != SBI_SUCCESS) {
        return ret.error;
    }
    return ret.value;
}

void sbi_shutdown(void) {
    sbi_ecall(SBI_EXT_SRST, 0, SBI_SRST_TYPE_SHUTDOWN, SBI_SRST_REASON_NONE, 0, 0, 0, 0);
    /* Fallback to legacy SBI shutdown if SRST is unsupported */
    sbi_ecall(SBI_LEGACY_SHUTDOWN, 0, 0, 0, 0, 0, 0, 0);
    for (;;) {
        __asm__ volatile("wfi");
    }
}

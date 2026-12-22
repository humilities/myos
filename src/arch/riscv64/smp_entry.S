/*
 * MyOS Secondary Hart Entry (RISC-V 64 / OpenSBI HSM)
 *
 * OpenSBI starts each secondary hart in S-Mode with:
 *   a0 = hartid
 *   a1 = pointer to struct secondary_boot_args:
 *          0(a1): stack_top
 *          8(a1): kernel_satp
 *         16(a1): cpu_ptr (stored in tp)
 */

.section .text
.globl secondary_entry
.align 2
.type secondary_entry, @function
secondary_entry:
    /* Disable all supervisor interrupts during secondary bring-up */
    csrw sie, zero
    csrci sstatus, 0x2

    ld sp,  0(a1)
    ld t0,  8(a1)
    ld tp, 16(a1)

    /* Enable shared kernel Sv39 page table */
    sfence.vma zero, zero
    csrw satp, t0
    sfence.vma zero, zero

    /* Enter C secondary initialization (a0 = hartid) */
    call smp_secondary_main

.Lsec_halt:
    wfi
    j .Lsec_halt
.size secondary_entry, . - secondary_entry

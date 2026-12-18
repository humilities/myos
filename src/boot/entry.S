/*
 * MyOS S-Mode Boot Entry (RISC-V 64)
 *
 * OpenSBI jumps here at 0x80200000 in Supervisor Mode (S-Mode):
 *   a0 = hartid
 *   a1 = physical address of Flattened Device Tree (DTB)
 */

.section .text.entry
.globl _start
.type _start, @function
_start:
    /* Disable all supervisor interrupts during early boot */
    csrw sie, zero
    csrci sstatus, 0x2   /* clear SIE bit */

    /* Preserve OpenSBI boot arguments in callee-saved registers */
    mv s0, a0
    mv s1, a1

    /* Set up the 16 KiB boot kernel stack */
    la sp, _stack_top

    /* Zero out .bss section (8-byte aligned by linker.ld) */
    la t0, _bss_start
    la t1, _bss_end
.Lclear_bss:
    bgeu t0, t1, .Lbss_done
    sd zero, 0(t0)
    addi t0, t0, 8
    j .Lclear_bss

.Lbss_done:
    /* Restore hartid (a0) and dtb_addr (a1) and enter C kernel */
    mv a0, s0
    mv a1, s1
    call kmain

    /* Halt if kmain ever returns */
.Lhalt:
    wfi
    j .Lhalt
.size _start, . - _start

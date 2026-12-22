/*
 * Minimal RISC-V 64 user-space C runtime entry.
 * Follows Linux initial stack layout: [argc][argv...][NULL][envp...][NULL][auxv...]
 */
.section .text.entry
.globl _start
.type _start, @function
_start:
    ld   a0, 0(sp)
    addi a1, sp, 8
    slli a2, a0, 3
    add  a2, a1, a2
    addi a2, a2, 8
    call main
    /* Exit with main's return value (Linux SYS_exit = 93) */
    li a7, 93
    ecall
.Lspin:
    j .Lspin
.size _start, . - _start

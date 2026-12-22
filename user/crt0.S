/*
 * Minimal RISC-V 64 user-space C runtime entry.
 * Kernel sets a0 = argc, a1 = argv, sp = 16-byte aligned user stack.
 */
.section .text.entry
.globl _start
.type _start, @function
_start:
    call main
    /* Exit with main's return value (Linux SYS_exit = 93) */
    li a7, 93
    ecall
.Lspin:
    j .Lspin
.size _start, . - _start

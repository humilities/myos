/*
 * MyOS S-Mode / U-Mode Trap Vector (RISC-V 64)
 *
 * Invariant:
 *   - While executing in S-Mode: sscratch == 0
 *   - While executing in U-Mode: sscratch == current task's kstack_top
 *
 * On trap entry from U-Mode, `csrrw sp, sscratch, sp` atomically swaps in
 * the kernel stack pointer and parks user_sp in sscratch. On trap entry from
 * S-Mode, sscratch is 0, so we swap back and keep the active kernel stack.
 */

.section .text
.globl trap_vector
.align 2
.type trap_vector, @function
trap_vector:
    /* Swap sp and sscratch: non-zero => came from U-Mode */
    csrrw sp, sscratch, sp
    bnez  sp, .Lfrom_user
    /* Came from S-Mode: restore kernel sp and keep sscratch == 0 */
    csrrw sp, sscratch, sp

.Lfrom_user:
    addi sp, sp, -288

    /* Save general-purpose registers (original sp saved below) */
    sd ra,    0(sp)
    sd gp,   16(sp)
    sd tp,   24(sp)
    sd t0,   32(sp)
    sd t1,   40(sp)
    sd t2,   48(sp)
    sd s0,   56(sp)
    sd s1,   64(sp)
    sd a0,   72(sp)
    sd a1,   80(sp)
    sd a2,   88(sp)
    sd a3,   96(sp)
    sd a4,  104(sp)
    sd a5,  112(sp)
    sd a6,  120(sp)
    sd a7,  128(sp)
    sd s2,  136(sp)
    sd s3,  144(sp)
    sd s4,  152(sp)
    sd s5,  160(sp)
    sd s6,  168(sp)
    sd s7,  176(sp)
    sd s8,  184(sp)
    sd s9,  192(sp)
    sd s10, 200(sp)
    sd s11, 208(sp)
    sd t3,  216(sp)
    sd t4,  224(sp)
    sd t5,  232(sp)
    sd t6,  240(sp)

    /* Save sstatus and determine original sp based on SPP (bit 8 = 0x100) */
    csrr t0, sstatus
    sd   t0, 248(sp)
    andi t1, t0, 0x100
    bnez t1, .Lsave_kernel_sp

    /* From U-Mode: pull parked user_sp out of sscratch, clear sscratch = 0,
     * and restore this CPU's kernel struct cpu* into tp (user TLS stays at 24(sp)). */
    csrrw t0, sscratch, zero
    ld    tp, 280(sp)
    j     .Lstore_orig_sp

.Lsave_kernel_sp:
    addi t0, sp, 288

.Lstore_orig_sp:
    sd   t0, 8(sp)

    /* Save remaining trap CSRs */
    csrr t1, sepc
    csrr t2, stval
    csrr t3, scause
    sd   t1, 256(sp)
    sd   t2, 264(sp)
    sd   t3, 272(sp)

    /* Dispatch to C trap_handler(struct trap_frame *tf) */
    mv   a0, sp
    call trap_handler

    /* Fall through to trap_return */
.globl trap_return
.type trap_return, @function
trap_return:
    /* Disable SIE while updating sscratch and trap CSRs */
    csrci sstatus, 0x2

    /* Restore sstatus (with SIE cleared) and sepc */
    ld   t0, 248(sp)
    ld   t1, 256(sp)
    li   t2, -3           /* ~0x2: keep SIE cleared until sret */
    and  t0, t0, t2
    csrw sstatus, t0
    csrw sepc, t1

    /* Check SPP (bit 8 = 0x100): 0 => returning to U-Mode */
    andi t0, t0, 0x100
    bnez t0, .Lret_to_kernel

    /* Returning to U-Mode: park kernel stack top in sscratch and save
     * the *current* CPU's kernel struct cpu* (migration-safe). */
    addi t0, sp, 288
    csrw sscratch, t0
    sd   tp, 280(sp)

    ld ra,    0(sp)
    ld gp,   16(sp)
    ld tp,   24(sp)
    ld t0,   32(sp)
    ld t1,   40(sp)
    ld t2,   48(sp)
    ld s0,   56(sp)
    ld s1,   64(sp)
    ld a0,   72(sp)
    ld a1,   80(sp)
    ld a2,   88(sp)
    ld a3,   96(sp)
    ld a4,  104(sp)
    ld a5,  112(sp)
    ld a6,  120(sp)
    ld a7,  128(sp)
    ld s2,  136(sp)
    ld s3,  144(sp)
    ld s4,  152(sp)
    ld s5,  160(sp)
    ld s6,  168(sp)
    ld s7,  176(sp)
    ld s8,  184(sp)
    ld s9,  192(sp)
    ld s10, 200(sp)
    ld s11, 208(sp)
    ld t3,  216(sp)
    ld t4,  224(sp)
    ld t5,  232(sp)
    ld t6,  240(sp)

    /* Restore user sp last */
    ld sp,    8(sp)
    sret

.Lret_to_kernel:
    ld ra,    0(sp)
    ld gp,   16(sp)
    /* Do NOT restore tp (24(sp)) when returning to S-Mode so a kernel thread
     * migrated from CPU A to CPU B never clobbers CPU B's Per-CPU tp pointer. */
    ld t0,   32(sp)
    ld t1,   40(sp)
    ld t2,   48(sp)
    ld s0,   56(sp)
    ld s1,   64(sp)
    ld a0,   72(sp)
    ld a1,   80(sp)
    ld a2,   88(sp)
    ld a3,   96(sp)
    ld a4,  104(sp)
    ld a5,  112(sp)
    ld a6,  120(sp)
    ld a7,  128(sp)
    ld s2,  136(sp)
    ld s3,  144(sp)
    ld s4,  152(sp)
    ld s5,  160(sp)
    ld s6,  168(sp)
    ld s7,  176(sp)
    ld s8,  184(sp)
    ld s9,  192(sp)
    ld s10, 200(sp)
    ld s11, 208(sp)
    ld t3,  216(sp)
    ld t4,  224(sp)
    ld t5,  232(sp)
    ld t6,  240(sp)

    addi sp, sp, 288
    sret
.size trap_vector, . - trap_vector

.globl trap_return_from
.type trap_return_from, @function
trap_return_from:
    mv sp, a0
    j  trap_return
.size trap_return_from, . - trap_return_from

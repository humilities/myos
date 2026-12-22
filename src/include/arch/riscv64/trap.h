#ifndef MYOS_ARCH_RISCV64_TRAP_H
#define MYOS_ARCH_RISCV64_TRAP_H

#include "types.h"

/*
 * Saved register frame pushed by trap_entry.S.
 * Layout MUST stay strictly synchronized with trap_entry.S (36 * 8 = 288 bytes).
 */
struct trap_frame {
    uint64_t ra;      /*   0: x1  */
    uint64_t sp;      /*   8: x2  (original sp before trap) */
    uint64_t gp;      /*  16: x3  */
    uint64_t tp;      /*  24: x4  */
    uint64_t t0;      /*  32: x5  */
    uint64_t t1;      /*  40: x6  */
    uint64_t t2;      /*  48: x7  */
    uint64_t s0;      /*  56: x8  */
    uint64_t s1;      /*  64: x9  */
    uint64_t a0;      /*  72: x10 */
    uint64_t a1;      /*  80: x11 */
    uint64_t a2;      /*  88: x12 */
    uint64_t a3;      /*  96: x13 */
    uint64_t a4;      /* 104: x14 */
    uint64_t a5;      /* 112: x15 */
    uint64_t a6;      /* 120: x16 */
    uint64_t a7;      /* 128: x17 */
    uint64_t s2;      /* 136: x18 */
    uint64_t s3;      /* 144: x19 */
    uint64_t s4;      /* 152: x20 */
    uint64_t s5;      /* 160: x21 */
    uint64_t s6;      /* 168: x22 */
    uint64_t s7;      /* 176: x23 */
    uint64_t s8;      /* 184: x24 */
    uint64_t s9;      /* 192: x25 */
    uint64_t s10;     /* 200: x26 */
    uint64_t s11;     /* 208: x27 */
    uint64_t t3;      /* 216: x28 */
    uint64_t t4;      /* 224: x29 */
    uint64_t t5;      /* 232: x30 */
    uint64_t t6;      /* 240: x31 */
    uint64_t sstatus; /* 248 */
    uint64_t sepc;    /* 256 */
    uint64_t stval;   /* 264 */
    uint64_t scause;    /* 272 */
    uint64_t kernel_tp; /* 280: saved kernel struct cpu* while in U-Mode */
};

/* QEMU virt timebase is 10 MHz -> 10 ms per tick (100 Hz) */
#define TIMER_FREQ_HZ   100ULL
#define TIMEBASE_HZ     10000000ULL
#define TIMER_INTERVAL  (TIMEBASE_HZ / TIMER_FREQ_HZ)

void trap_init(uint64_t hartid);
void trap_init_hart(void);
void timer_init(void);
void timer_init_hart(void);
uint64_t timer_get_ticks(void);
void trap_handler(struct trap_frame *tf);
void trap_return_from(struct trap_frame *tf) __attribute__((noreturn));

#endif /* MYOS_ARCH_RISCV64_TRAP_H */

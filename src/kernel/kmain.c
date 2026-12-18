#include "arch/riscv64/csr.h"
#include "arch/riscv64/sbi.h"
#include "arch/riscv64/trap.h"
#include "drivers/plic.h"
#include "drivers/uart.h"
#include "kprintf.h"
#include "string.h"
#include "types.h"

extern char _kernel_start[];
extern char _text_start[];
extern char _text_end[];
extern char _rodata_start[];
extern char _rodata_end[];
extern char _data_start[];
extern char _data_end[];
extern char _bss_start[];
extern char _bss_end[];
extern char _kernel_end[];

#define CMD_BUF_SIZE 64U

static void print_banner(uint64_t hartid, uintptr_t dtb_addr) {
    long sbi_ver = sbi_get_spec_version();
    kprintf("\n");
    kprintf("==============================================\n");
    kprintf("   MyOS (RISC-V 64 / Linux-like Kernel)       \n");
    kprintf("   Phase 0 + Phase 1: Boot, Trap, Timer, PLIC \n");
    kprintf("==============================================\n");
    kprintf("[boot] hartid      : %lu\n", hartid);
    kprintf("[boot] dtb address : 0x%016lx\n", (uint64_t)dtb_addr);
    kprintf("[boot] SBI spec    : v%ld.%ld\n", (sbi_ver >> 24) & 0x7FL, sbi_ver & 0xFFFFFFL);
    kprintf("[mem ] kernel      : %p - %p\n", _kernel_start, _kernel_end);
    kprintf("[mem ]   .text     : %p - %p\n", _text_start, _text_end);
    kprintf("[mem ]   .rodata   : %p - %p\n", _rodata_start, _rodata_end);
    kprintf("[mem ]   .data     : %p - %p\n", _data_start, _data_end);
    kprintf("[mem ]   .bss      : %p - %p\n", _bss_start, _bss_end);
}

static void print_help(void) {
    kprintf("Available Phase 1 debug commands:\n");
    kprintf("  help      - Show this help message\n");
    kprintf("  ticks     - Show timer tick count and uptime\n");
    kprintf("  regs      - Inspect S-Mode CSR registers\n");
    kprintf("  ebreak    - Trigger a recoverable ebreak exception\n");
    kprintf("  panic     - Trigger a test kernel panic\n");
    kprintf("  halt      - Shut down via OpenSBI\n");
}

static void run_command(const char *cmd) {
    if (cmd[0] == '\0') {
        return;
    } else if (strcmp(cmd, "help") == 0) {
        print_help();
    } else if (strcmp(cmd, "ticks") == 0) {
        uint64_t ticks = timer_get_ticks();
        kprintf("ticks = %lu (uptime = %lu.%lu s, freq = %lu Hz)\n",
                ticks, ticks / TIMER_FREQ_HZ, ticks % TIMER_FREQ_HZ, TIMER_FREQ_HZ);
    } else if (strcmp(cmd, "regs") == 0) {
        kprintf("sstatus = 0x%016lx\n", csr_read(sstatus));
        kprintf("sie     = 0x%016lx\n", csr_read(sie));
        kprintf("stvec   = 0x%016lx\n", csr_read(stvec));
        kprintf("time    = %lu\n", rdtime());
    } else if (strcmp(cmd, "ebreak") == 0) {
        __asm__ volatile("ebreak");
        kprintf("[test] returned cleanly from ebreak!\n");
    } else if (strcmp(cmd, "panic") == 0) {
        panic("Manual panic triggered from debug console");
    } else if (strcmp(cmd, "halt") == 0 || strcmp(cmd, "poweroff") == 0) {
        kprintf("Shutting down via OpenSBI...\n");
        sbi_shutdown();
    } else {
        kprintf("Unknown command: '%s' (type 'help')\n", cmd);
    }
}

static void debug_console_loop(void) {
    char cmd[CMD_BUF_SIZE];
    size_t len = 0;

    kprintf("\nType 'help' for Phase 1 debug commands.\n");
    kprintf("myos> ");

    for (;;) {
        int ch = uart_rx_pop();
        if (ch < 0) {
            /*
             * Atomically check RX buffer with SIE disabled before wfi to avoid
             * missed wakeups; wfi still wakes when an enabled interrupt in sie
             * becomes pending, and re-enabling SIE immediately services it.
             */
            csr_clear(sstatus, SSTATUS_SIE);
            if (!uart_has_rx()) {
                __asm__ volatile("wfi");
            }
            csr_set(sstatus, SSTATUS_SIE);
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            kprintf("\n");
            cmd[len] = '\0';
            run_command(cmd);
            len = 0;
            kprintf("myos> ");
        } else if (ch == 0x7f || ch == '\b') {
            if (len > 0) {
                len--;
                uart_puts("\b \b");
            }
        } else if (ch >= 0x20 && ch < 0x7f) {
            if (len + 1 < CMD_BUF_SIZE) {
                cmd[len++] = (char)ch;
                uart_putc((char)ch);
            }
        }
    }
}

void kmain(uint64_t hartid, uintptr_t dtb_addr) {
    /* Phase 0: Serial console and early boot diagnostics */
    uart_init();
    print_banner(hartid, dtb_addr);

    /* Phase 1: Trap vector, PLIC external IRQ, and SBI timer IRQ */
    trap_init(hartid);
    kprintf("[init] trap vector installed (stvec=0x%016lx)\n", csr_read(stvec));

    plic_init();
    plic_init_hart(hartid);
    plic_enable_irq(hartid, UART0_IRQ, 1U);
    csr_set(sie, SIE_SEIE);
    kprintf("[init] PLIC configured (UART0 IRQ=%u enabled)\n", UART0_IRQ);

    timer_init();
    kprintf("[init] SBI timer armed (%lu Hz)\n", TIMER_FREQ_HZ);

    /* Enable global S-Mode interrupts */
    csr_set(sstatus, SSTATUS_SIE);
    kprintf("[init] S-Mode interrupts enabled (sstatus=0x%016lx, sie=0x%016lx)\n",
            csr_read(sstatus), csr_read(sie));

    /* Quick self-test: verify synchronous exception capture & recovery */
    kprintf("[test] triggering ebreak self-test...\n");
    __asm__ volatile("ebreak");
    kprintf("[test] ebreak self-test passed!\n");

    debug_console_loop();
}

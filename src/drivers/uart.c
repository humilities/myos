#include "drivers/uart.h"
#include "drivers/tty.h"
#include "lib/spinlock.h"
#include "proc/task.h"

/* NS16550A register offsets */
#define UART_RBR 0x00U /* Receiver Buffer Register (RO, DLAB=0) */
#define UART_THR 0x00U /* Transmitter Holding Register (WO, DLAB=0) */
#define UART_DLL 0x00U /* Divisor Latch Low (RW, DLAB=1) */
#define UART_IER 0x01U /* Interrupt Enable Register (RW, DLAB=0) */
#define UART_DLM 0x01U /* Divisor Latch High (RW, DLAB=1) */
#define UART_FCR 0x02U /* FIFO Control Register (WO) */
#define UART_LCR 0x03U /* Line Control Register (RW) */
#define UART_LSR 0x05U /* Line Status Register (RO) */

/* Register bits */
#define UART_IER_RX_ENABLE (1U << 0)
#define UART_FCR_ENABLE    (1U << 0)
#define UART_FCR_CLEAR_RX  (1U << 1)
#define UART_FCR_CLEAR_TX  (1U << 2)
#define UART_LCR_8N1       0x03U
#define UART_LCR_DLAB      (1U << 7)
#define UART_LSR_DR        (1U << 0)
#define UART_LSR_THRE      (1U << 5)

#define UART_RX_BUF_SIZE 2048U

static volatile uint8_t g_rx_buf[UART_RX_BUF_SIZE];
static volatile uint32_t g_rx_head = 0;
static volatile uint32_t g_rx_tail = 0;
static struct spinlock g_uart_rx_lock = SPINLOCK_INIT("uart_rx");
static int g_uart_rx_chan;

static inline volatile uint8_t *uart_reg(uint32_t offset) {
    return (volatile uint8_t *)(UART0_BASE + offset);
}

static inline void uart_write(uint32_t offset, uint8_t val) {
    *uart_reg(offset) = val;
}

static inline uint8_t uart_read(uint32_t offset) {
    return *uart_reg(offset);
}

void uart_init(void) {
    /* Disable interrupts during setup */
    uart_write(UART_IER, 0x00U);

    /* Enable DLAB and set baud rate divisor (38.4K baud on 1.8432 MHz clock) */
    uart_write(UART_LCR, UART_LCR_DLAB);
    uart_write(UART_DLL, 0x03U);
    uart_write(UART_DLM, 0x00U);

    /* 8 data bits, no parity, 1 stop bit (clears DLAB) */
    uart_write(UART_LCR, UART_LCR_8N1);

    /* Enable and clear RX/TX FIFOs */
    uart_write(UART_FCR, UART_FCR_ENABLE | UART_FCR_CLEAR_RX | UART_FCR_CLEAR_TX);

    /* Enable Received Data Available interrupt */
    uart_write(UART_IER, UART_IER_RX_ENABLE);
}

void uart_putc(char c) {
    while ((uart_read(UART_LSR) & UART_LSR_THRE) == 0) {
        /* wait for TX holding register empty */
    }
    uart_write(UART_THR, (uint8_t)c);
}

void uart_puts(const char *s) {
    while (*s) {
        if (*s == '\n') {
            uart_putc('\r');
        }
        uart_putc(*s++);
    }
}

int uart_getc_nonblock(void) {
    if ((uart_read(UART_LSR) & UART_LSR_DR) == 0) {
        return -1;
    }
    return (int)uart_read(UART_RBR);
}

void uart_handle_irq(void) {
    if (tty_is_attached()) {
        uint8_t tmp[64];
        size_t n = 0;
        int ch;
        while ((ch = uart_getc_nonblock()) >= 0) {
            tmp[n++] = (uint8_t)ch;
            if (n == sizeof(tmp)) {
                tty_rx_bytes(tmp, n);
                n = 0;
            }
        }
        if (n > 0) {
            tty_rx_bytes(tmp, n);
        }
        return;
    }

    bool got_any = false;
    spin_lock(&g_uart_rx_lock);
    int ch;
    while ((ch = uart_getc_nonblock()) >= 0) {
        uint32_t next = (g_rx_head + 1U) % UART_RX_BUF_SIZE;
        if (next != g_rx_tail) {
            g_rx_buf[g_rx_head] = (uint8_t)ch;
            g_rx_head = next;
            got_any = true;
        }
    }
    spin_unlock(&g_uart_rx_lock);

    if (got_any && sched_is_running()) {
        task_wakeup(&g_uart_rx_chan);
    }
}

bool uart_has_rx(void) {
    spin_lock(&g_uart_rx_lock);
    bool has = (g_rx_head != g_rx_tail);
    spin_unlock(&g_uart_rx_lock);
    return has;
}

int uart_rx_pop(void) {
    spin_lock(&g_uart_rx_lock);
    if (g_rx_head == g_rx_tail) {
        spin_unlock(&g_uart_rx_lock);
        return -1;
    }
    uint8_t ch = g_rx_buf[g_rx_tail];
    g_rx_tail = (g_rx_tail + 1U) % UART_RX_BUF_SIZE;
    spin_unlock(&g_uart_rx_lock);
    return (int)ch;
}

int uart_getc_blocking(void) {
    spin_lock(&g_uart_rx_lock);
    while (g_rx_head == g_rx_tail) {
        if (task_should_terminate(task_current())) {
            spin_unlock(&g_uart_rx_lock);
            return -1;
        }
        task_sleep(&g_uart_rx_chan, &g_uart_rx_lock);
    }
    uint8_t ch = g_rx_buf[g_rx_tail];
    g_rx_tail = (g_rx_tail + 1U) % UART_RX_BUF_SIZE;
    spin_unlock(&g_uart_rx_lock);
    return (int)ch;
}

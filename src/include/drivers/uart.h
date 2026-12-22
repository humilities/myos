#ifndef MYOS_DRIVERS_UART_H
#define MYOS_DRIVERS_UART_H

#include "types.h"

/* QEMU virt machine NS16550A UART MMIO base and PLIC IRQ */
#define UART0_BASE 0x10000000UL
#define UART0_IRQ  10U

void uart_init(void);
void uart_putc(char c);
void uart_puts(const char *s);
int uart_getc_nonblock(void);
void uart_handle_irq(void);
bool uart_has_rx(void);
int uart_rx_pop(void);
int uart_getc_blocking(void);

#endif /* MYOS_DRIVERS_UART_H */

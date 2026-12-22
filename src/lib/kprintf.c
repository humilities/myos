#include "kprintf.h"
#include "arch/riscv64/csr.h"
#include "drivers/uart.h"
#include "lib/spinlock.h"

static struct spinlock g_kprintf_lock = SPINLOCK_INIT("kprintf");
static volatile bool g_panicking = false;

static void put_char(char c, int *count) {
    if (c == '\n') {
        uart_putc('\r');
    }
    uart_putc(c);
    if (count) {
        (*count)++;
    }
}

static void print_str(const char *s, int width, char pad, int *count) {
    if (!s) {
        s = "(null)";
    }
    int len = 0;
    while (s[len]) {
        len++;
    }
    while (len < width) {
        put_char(pad, count);
        width--;
    }
    while (*s) {
        put_char(*s++, count);
    }
}

static void print_uint(uint64_t val, int base, bool upper, int width, char pad, int *count) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[32];
    int i = 0;

    if (val == 0) {
        buf[i++] = '0';
    } else {
        while (val > 0) {
            buf[i++] = digits[val % (uint64_t)base];
            val /= (uint64_t)base;
        }
    }

    while (i < width) {
        put_char(pad, count);
        width--;
    }
    while (i > 0) {
        put_char(buf[--i], count);
    }
}

static void print_int(int64_t val, int width, char pad, int *count) {
    uint64_t uval;
    if (val < 0) {
        put_char('-', count);
        if (width > 0) {
            width--;
        }
        uval = (uint64_t)(-(val + 1)) + 1ULL;
    } else {
        uval = (uint64_t)val;
    }
    print_uint(uval, 10, false, width, pad, count);
}

static int vkprintf(const char *fmt, va_list ap) {
    int count = 0;

    for (; *fmt != '\0'; fmt++) {
        if (*fmt != '%') {
            put_char(*fmt, &count);
            continue;
        }

        fmt++;
        if (*fmt == '\0') {
            break;
        }

        char pad = ' ';
        int width = 0;
        int long_cnt = 0;

        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        while (*fmt == 'l') {
            long_cnt++;
            fmt++;
        }

        switch (*fmt) {
            case 'c': {
                char c = (char)va_arg(ap, int);
                put_char(c, &count);
                break;
            }
            case 's': {
                const char *s = va_arg(ap, const char *);
                print_str(s, width, pad, &count);
                break;
            }
            case 'd':
            case 'i': {
                int64_t v = (long_cnt >= 1) ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
                print_int(v, width, pad, &count);
                break;
            }
            case 'u': {
                uint64_t v = (long_cnt >= 1) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                print_uint(v, 10, false, width, pad, &count);
                break;
            }
            case 'x':
            case 'X': {
                uint64_t v = (long_cnt >= 1) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                print_uint(v, 16, (*fmt == 'X'), width, pad, &count);
                break;
            }
            case 'p': {
                uintptr_t v = (uintptr_t)va_arg(ap, void *);
                put_char('0', &count);
                put_char('x', &count);
                print_uint((uint64_t)v, 16, false, 16, '0', &count);
                break;
            }
            case '%': {
                put_char('%', &count);
                break;
            }
            default: {
                put_char('%', &count);
                put_char(*fmt, &count);
                break;
            }
        }
    }

    return count;
}

void kputs(const char *s) {
    bool use_lock = !g_panicking;
    if (use_lock) {
        spin_lock(&g_kprintf_lock);
    }
    while (*s) {
        put_char(*s++, NULL);
    }
    put_char('\n', NULL);
    if (use_lock) {
        spin_unlock(&g_kprintf_lock);
    }
}

int kprintf(const char *fmt, ...) {
    bool use_lock = !g_panicking;
    if (use_lock) {
        spin_lock(&g_kprintf_lock);
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vkprintf(fmt, ap);
    va_end(ap);
    if (use_lock) {
        spin_unlock(&g_kprintf_lock);
    }
    return n;
}

void panic(const char *fmt, ...) {
    /* Disable supervisor interrupts immediately and bypass kprintf lock */
    csr_clear(sstatus, SSTATUS_SIE);
    g_panicking = true;

    kprintf("\n================ KERNEL PANIC ================\n");
    va_list ap;
    va_start(ap, fmt);
    vkprintf(fmt, ap);
    va_end(ap);
    kprintf("\n==============================================\n");
    kprintf("System halted.\n");

    for (;;) {
        __asm__ volatile("wfi");
    }
}

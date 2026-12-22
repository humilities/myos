#include "drivers/tty.h"
#include "arch/riscv64/trap.h"
#include "drivers/uart.h"
#include "lib/spinlock.h"
#include "proc/syscall.h"
#include "proc/task.h"
#include "string.h"

#define TTY_LINE_BUF_SIZE   512U
#define TTY_COOKED_BUF_SIZE 2048U

struct tty_state {
    struct spinlock lock;
    struct linux_termios termios;
    struct linux_winsize winsize;
    volatile bool attached;
    int fg_pgrp;
    int rx_chan;

    uint8_t line_buf[TTY_LINE_BUF_SIZE];
    size_t line_len;

    uint8_t cooked_buf[TTY_COOKED_BUF_SIZE];
    size_t cooked_head;
    size_t cooked_tail;
    size_t cooked_count;

    uint32_t eof_pending;
};

static struct tty_state g_tty;
static struct spinlock g_tty_tx_lock = SPINLOCK_INIT("tty_tx");

static void tty_reset_termios_locked(void) {
    struct linux_termios *t = &g_tty.termios;
    memset(t, 0, sizeof(*t));
    t->c_iflag = TTY_ICRNL | TTY_IXON | TTY_IUTF8;
    t->c_oflag = TTY_OPOST | TTY_ONLCR;
    t->c_cflag = TTY_B38400 | TTY_CS8 | TTY_CREAD | TTY_CLOCAL;
    t->c_lflag = TTY_ISIG | TTY_ICANON | TTY_ECHO | TTY_ECHOE | TTY_ECHOK |
                 TTY_ECHOCTL | TTY_IEXTEN;
    t->c_line = 0;

    t->c_cc[TTY_VINTR]  = 0x03U; /* ^C */
    t->c_cc[TTY_VQUIT]  = 0x1CU; /* ^\ */
    t->c_cc[TTY_VERASE] = 0x7FU; /* DEL */
    t->c_cc[TTY_VKILL]  = 0x15U; /* ^U */
    t->c_cc[TTY_VEOF]   = 0x04U; /* ^D */
    t->c_cc[TTY_VTIME]  = 0x00U;
    t->c_cc[TTY_VMIN]   = 0x01U;
    t->c_cc[TTY_VSTART] = 0x11U; /* ^Q */
    t->c_cc[TTY_VSTOP]  = 0x13U; /* ^S */
    t->c_cc[TTY_VSUSP]  = 0x1AU; /* ^Z */
    t->c_cc[TTY_VEOL]   = 0x00U;
    t->c_cc[TTY_VWERASE]= 0x17U; /* ^W */
    t->c_cc[TTY_VLNEXT] = 0x16U; /* ^V */
}

static void tty_flush_input_locked(void) {
    g_tty.line_len = 0;
    g_tty.cooked_head = 0;
    g_tty.cooked_tail = 0;
    g_tty.cooked_count = 0;
    g_tty.eof_pending = 0;
}

static void tty_cooked_push_locked(uint8_t ch) {
    if (g_tty.cooked_count < TTY_COOKED_BUF_SIZE) {
        g_tty.cooked_buf[g_tty.cooked_head] = ch;
        g_tty.cooked_head = (g_tty.cooked_head + 1U) % TTY_COOKED_BUF_SIZE;
        g_tty.cooked_count++;
    }
}

static int tty_cooked_pop_locked(void) {
    if (g_tty.cooked_count == 0) {
        return -1;
    }
    uint8_t ch = g_tty.cooked_buf[g_tty.cooked_tail];
    g_tty.cooked_tail = (g_tty.cooked_tail + 1U) % TTY_COOKED_BUF_SIZE;
    g_tty.cooked_count--;
    return (int)ch;
}

static void tty_commit_line_locked(void) {
    for (size_t i = 0; i < g_tty.line_len; i++) {
        tty_cooked_push_locked(g_tty.line_buf[i]);
    }
    g_tty.line_len = 0;
}

static void tty_echo_raw(const char *s) {
    while (*s) {
        uart_putc(*s++);
    }
}

static void tty_echo_byte_locked(uint8_t ch) {
    if (ch == '\n') {
        if ((g_tty.termios.c_oflag & TTY_OPOST) && (g_tty.termios.c_oflag & TTY_ONLCR)) {
            uart_putc('\r');
        }
        uart_putc('\n');
    } else if (ch < 0x20U && ch != '\t' && (g_tty.termios.c_lflag & TTY_ECHOCTL)) {
        uart_putc('^');
        uart_putc((char)(ch + '@'));
    } else {
        uart_putc((char)ch);
    }
}

static void tty_erase_echoed_locked(uint8_t ch) {
    if (ch < 0x20U && ch != '\t' && (g_tty.termios.c_lflag & TTY_ECHOCTL)) {
        tty_echo_raw("\b \b\b \b");
    } else {
        tty_echo_raw("\b \b");
    }
}

static bool tty_process_byte_locked(uint8_t ch, int *sig_out) {
    struct linux_termios *t = &g_tty.termios;
    uint32_t iflag = t->c_iflag;
    uint32_t lflag = t->c_lflag;

    /* Input CR/NL translation */
    if (ch == '\r') {
        if (iflag & TTY_IGNCR) {
            return false;
        }
        if (iflag & TTY_ICRNL) {
            ch = '\n';
        }
    } else if (ch == '\n' && (iflag & TTY_INLCR)) {
        ch = '\r';
    }

    /* Signal-generating control characters */
    if (lflag & TTY_ISIG) {
        if (t->c_cc[TTY_VINTR] && ch == t->c_cc[TTY_VINTR]) {
            if (lflag & TTY_ECHO) {
                tty_echo_raw("^C\r\n");
            }
            if (!(lflag & TTY_NOFLSH)) {
                tty_flush_input_locked();
            }
            if (sig_out) {
                *sig_out = SIGINT;
            }
            return true;
        }
        if (t->c_cc[TTY_VQUIT] && ch == t->c_cc[TTY_VQUIT]) {
            if (lflag & TTY_ECHO) {
                tty_echo_raw("^\\\r\n");
            }
            if (!(lflag & TTY_NOFLSH)) {
                tty_flush_input_locked();
            }
            if (sig_out) {
                *sig_out = SIGQUIT;
            }
            return true;
        }
        if (t->c_cc[TTY_VSUSP] && ch == t->c_cc[TTY_VSUSP]) {
            if (lflag & TTY_ECHO) {
                tty_echo_raw("^Z\r\n");
            }
            return false;
        }
    }

    /* Non-canonical (raw) mode: deliver bytes immediately */
    if (!(lflag & TTY_ICANON)) {
        tty_cooked_push_locked(ch);
        if (lflag & TTY_ECHO) {
            tty_echo_byte_locked(ch);
        }
        return true;
    }

    /* Canonical (cooked) line editing mode */
    if ((t->c_cc[TTY_VERASE] && ch == t->c_cc[TTY_VERASE]) || ch == '\b') {
        if (g_tty.line_len > 0) {
            uint8_t erased = g_tty.line_buf[--g_tty.line_len];
            if ((lflag & TTY_ECHO) && (lflag & TTY_ECHOE)) {
                tty_erase_echoed_locked(erased);
            }
        }
        return false;
    }

    if (t->c_cc[TTY_VKILL] && ch == t->c_cc[TTY_VKILL]) {
        while (g_tty.line_len > 0) {
            uint8_t erased = g_tty.line_buf[--g_tty.line_len];
            if ((lflag & TTY_ECHO) && (lflag & TTY_ECHOK)) {
                tty_erase_echoed_locked(erased);
            }
        }
        return false;
    }

    if (t->c_cc[TTY_VWERASE] && ch == t->c_cc[TTY_VWERASE]) {
        while (g_tty.line_len > 0 && g_tty.line_buf[g_tty.line_len - 1] == ' ') {
            uint8_t erased = g_tty.line_buf[--g_tty.line_len];
            if ((lflag & TTY_ECHO) && (lflag & TTY_ECHOE)) {
                tty_erase_echoed_locked(erased);
            }
        }
        while (g_tty.line_len > 0 && g_tty.line_buf[g_tty.line_len - 1] != ' ') {
            uint8_t erased = g_tty.line_buf[--g_tty.line_len];
            if ((lflag & TTY_ECHO) && (lflag & TTY_ECHOE)) {
                tty_erase_echoed_locked(erased);
            }
        }
        return false;
    }

    if (t->c_cc[TTY_VEOF] && ch == t->c_cc[TTY_VEOF]) {
        if (g_tty.line_len > 0) {
            tty_commit_line_locked();
        } else {
            g_tty.eof_pending++;
        }
        return true;
    }

    if (ch == '\n' || (t->c_cc[TTY_VEOL] && ch == t->c_cc[TTY_VEOL])) {
        if (g_tty.line_len < TTY_LINE_BUF_SIZE) {
            g_tty.line_buf[g_tty.line_len++] = ch;
        }
        if ((lflag & TTY_ECHO) || (ch == '\n' && (lflag & TTY_ECHONL))) {
            tty_echo_byte_locked(ch);
        }
        tty_commit_line_locked();
        return true;
    }

    if (g_tty.line_len < TTY_LINE_BUF_SIZE) {
        g_tty.line_buf[g_tty.line_len++] = ch;
        if (lflag & TTY_ECHO) {
            tty_echo_byte_locked(ch);
        }
    }
    return false;
}

/*
 * Lazily drain bytes that arrived in UART RX buffer before tty_attach().
 * Lock ordering: g_tty.lock -> g_uart_rx_lock (strictly one-way).
 */
static int tty_drain_uart_locked(bool *wake_out) {
    int sig = 0;
    while (g_tty.cooked_count == 0 && g_tty.eof_pending == 0) {
        int ch = uart_rx_pop();
        if (ch < 0) {
            break;
        }
        if (tty_process_byte_locked((uint8_t)ch, &sig)) {
            if (wake_out) {
                *wake_out = true;
            }
        }
        if (sig != 0) {
            break;
        }
    }
    return sig;
}

static void tty_deliver_signal(int fg_pgrp, int sig) {
    if (sig > 0 && fg_pgrp > 0) {
        task_kill_pgrp(fg_pgrp, sig);
    }
}

void tty_init(void) {
    memset(&g_tty, 0, sizeof(g_tty));
    spin_init(&g_tty.lock, "tty");
    tty_reset_termios_locked();
    g_tty.winsize.ws_row = 24;
    g_tty.winsize.ws_col = 80;
    g_tty.winsize.ws_xpixel = 0;
    g_tty.winsize.ws_ypixel = 0;
    g_tty.fg_pgrp = -1;
    g_tty.attached = false;
}

void tty_attach(int fg_pgrp) {
    spin_lock(&g_tty.lock);
    tty_reset_termios_locked();
    g_tty.fg_pgrp = fg_pgrp;
    g_tty.attached = true;
    spin_unlock(&g_tty.lock);
    sched_set_fg_pid(fg_pgrp);
}

void tty_detach(void) {
    spin_lock(&g_tty.lock);
    g_tty.attached = false;
    g_tty.fg_pgrp = -1;
    tty_reset_termios_locked();
    spin_unlock(&g_tty.lock);
    sched_set_fg_pid(-1);
}

bool tty_is_attached(void) {
    return g_tty.attached;
}

void tty_rx_bytes(const uint8_t *buf, size_t len) {
    bool wake = false;
    int pending_sig = 0;
    int fg_pgrp = -1;

    spin_lock(&g_tty.lock);
    fg_pgrp = g_tty.fg_pgrp;
    for (size_t i = 0; i < len; i++) {
        int sig = 0;
        if (tty_process_byte_locked(buf[i], &sig)) {
            wake = true;
        }
        if (sig != 0) {
            pending_sig = sig;
        }
    }
    spin_unlock(&g_tty.lock);

    if (pending_sig != 0) {
        tty_deliver_signal(fg_pgrp, pending_sig);
    }
    if (wake && sched_is_running()) {
        task_wakeup(&g_tty.rx_chan);
        poll_notify();
    }
}

int tty_kconsole_getc(void) {
    spin_lock(&g_tty.lock);
    int ch = tty_cooked_pop_locked();
    spin_unlock(&g_tty.lock);
    if (ch >= 0) {
        return ch;
    }
    return uart_getc_blocking();
}

static ssize_t tty_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    if (count == 0) {
        return 0;
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t read_n = 0;

    spin_lock(&g_tty.lock);
    bool drained_wake = false;
    int drain_sig = tty_drain_uart_locked(&drained_wake);
    if (drain_sig != 0) {
        int fg = g_tty.fg_pgrp;
        spin_unlock(&g_tty.lock);
        tty_deliver_signal(fg, drain_sig);
        if (drained_wake) {
            poll_notify();
        }
        return -EINTR;
    }

    bool canon = (g_tty.termios.c_lflag & TTY_ICANON) != 0;
    if (canon) {
        while (g_tty.cooked_count == 0 && g_tty.eof_pending == 0) {
            if (task_has_pending_signal(task_current())) {
                spin_unlock(&g_tty.lock);
                return -EINTR;
            }
            task_sleep_timeout(&g_tty.rx_chan, &g_tty.lock, 0);
            drain_sig = tty_drain_uart_locked(&drained_wake);
            if (drain_sig != 0) {
                int fg = g_tty.fg_pgrp;
                spin_unlock(&g_tty.lock);
                tty_deliver_signal(fg, drain_sig);
                return -EINTR;
            }
        }

        if (g_tty.cooked_count == 0 && g_tty.eof_pending > 0) {
            g_tty.eof_pending--;
            spin_unlock(&g_tty.lock);
            return 0;
        }

        while (read_n < count && g_tty.cooked_count > 0) {
            int ch = tty_cooked_pop_locked();
            if (ch < 0) {
                break;
            }
            dst[read_n++] = (uint8_t)ch;
            if ((uint8_t)ch == '\n' ||
                (g_tty.termios.c_cc[TTY_VEOL] && (uint8_t)ch == g_tty.termios.c_cc[TTY_VEOL])) {
                break;
            }
        }
        spin_unlock(&g_tty.lock);
        return (ssize_t)read_n;
    }

    /* Raw / non-canonical mode honoring VMIN and VTIME (in tenths of a second) */
    uint8_t vmin = g_tty.termios.c_cc[TTY_VMIN];
    uint8_t vtime = g_tty.termios.c_cc[TTY_VTIME];
    uint64_t tmo_ticks = (uint64_t)vtime * (TIMER_FREQ_HZ / 10ULL);
    size_t target = vmin;
    if (target > count) {
        target = count;
    }

    if (vmin == 0 && vtime == 0) {
        while (read_n < count && g_tty.cooked_count > 0) {
            int ch = tty_cooked_pop_locked();
            if (ch < 0) break;
            dst[read_n++] = (uint8_t)ch;
        }
        spin_unlock(&g_tty.lock);
        return (ssize_t)read_n;
    }

    if (vmin == 0 && vtime > 0) {
        uint64_t deadline = timer_get_ticks() + tmo_ticks;
        while (g_tty.cooked_count == 0) {
            if (task_has_pending_signal(task_current())) {
                spin_unlock(&g_tty.lock);
                return -EINTR;
            }
            if (timer_get_ticks() >= deadline) {
                spin_unlock(&g_tty.lock);
                return 0;
            }
            task_sleep_timeout(&g_tty.rx_chan, &g_tty.lock, deadline);
            drain_sig = tty_drain_uart_locked(&drained_wake);
            if (drain_sig != 0) {
                int fg = g_tty.fg_pgrp;
                spin_unlock(&g_tty.lock);
                tty_deliver_signal(fg, drain_sig);
                return -EINTR;
            }
        }
        while (read_n < count && g_tty.cooked_count > 0) {
            int ch = tty_cooked_pop_locked();
            if (ch < 0) break;
            dst[read_n++] = (uint8_t)ch;
        }
        spin_unlock(&g_tty.lock);
        return (ssize_t)read_n;
    }

    /* vmin > 0 */
    uint64_t deadline = 0;
    while (read_n < count) {
        while (g_tty.cooked_count == 0) {
            if (read_n >= target) {
                spin_unlock(&g_tty.lock);
                return (ssize_t)read_n;
            }
            if (read_n > 0 && vtime > 0 && timer_get_ticks() >= deadline) {
                spin_unlock(&g_tty.lock);
                return (ssize_t)read_n;
            }
            if (task_has_pending_signal(task_current())) {
                spin_unlock(&g_tty.lock);
                return (read_n > 0) ? (ssize_t)read_n : -EINTR;
            }
            uint64_t wait_until = (read_n > 0 && vtime > 0) ? deadline : 0;
            task_sleep_timeout(&g_tty.rx_chan, &g_tty.lock, wait_until);
            drain_sig = tty_drain_uart_locked(&drained_wake);
            if (drain_sig != 0) {
                int fg = g_tty.fg_pgrp;
                spin_unlock(&g_tty.lock);
                tty_deliver_signal(fg, drain_sig);
                return (read_n > 0) ? (ssize_t)read_n : -EINTR;
            }
        }
        while (read_n < count && g_tty.cooked_count > 0) {
            int ch = tty_cooked_pop_locked();
            if (ch < 0) break;
            dst[read_n++] = (uint8_t)ch;
            if (vtime > 0) {
                deadline = timer_get_ticks() + tmo_ticks;
            }
        }
        if (read_n >= target && g_tty.cooked_count == 0) {
            break;
        }
    }

    spin_unlock(&g_tty.lock);
    return (ssize_t)read_n;
}

static ssize_t tty_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    const char *p = (const char *)buf;

    spin_lock(&g_tty.lock);
    uint32_t oflag = g_tty.termios.c_oflag;
    spin_unlock(&g_tty.lock);

    spin_lock(&g_tty_tx_lock);
    if (!(oflag & TTY_OPOST)) {
        for (size_t i = 0; i < count; i++) {
            uart_putc(p[i]);
        }
        spin_unlock(&g_tty_tx_lock);
        return (ssize_t)count;
    }

    for (size_t i = 0; i < count; i++) {
        char c = p[i];
        if (c == '\n') {
            if (oflag & TTY_ONLCR) {
                uart_putc('\r');
            }
            uart_putc('\n');
        } else if (c == '\r' && (oflag & TTY_OCRNL)) {
            uart_putc('\n');
        } else {
            uart_putc(c);
        }
    }
    spin_unlock(&g_tty_tx_lock);
    return (ssize_t)count;
}

static short tty_poll(struct vnode *vn, short events) {
    UNUSED(vn);
    short revents = 0;
    bool drained_wake = false;
    int drain_sig = 0;

    spin_lock(&g_tty.lock);
    if (g_tty.cooked_count == 0 && g_tty.eof_pending == 0) {
        drain_sig = tty_drain_uart_locked(&drained_wake);
    }
    bool readable = (g_tty.cooked_count > 0 || g_tty.eof_pending > 0);
    int fg = g_tty.fg_pgrp;
    spin_unlock(&g_tty.lock);

    if (drain_sig != 0) {
        tty_deliver_signal(fg, drain_sig);
    }
    if (readable && (events & POLLIN)) {
        revents |= POLLIN;
    }
    if (events & POLLOUT) {
        revents |= POLLOUT;
    }
    return revents;
}

static void tty_apply_termios_locked(const struct linux_termios *nt, bool flush) {
    bool was_canon = (g_tty.termios.c_lflag & TTY_ICANON) != 0;
    bool now_canon = (nt->c_lflag & TTY_ICANON) != 0;

    g_tty.termios = *nt;
    if (flush) {
        tty_flush_input_locked();
    } else if (was_canon && !now_canon && g_tty.line_len > 0) {
        /* Switching canonical -> raw: expose any buffered partial line immediately */
        tty_commit_line_locked();
    }
}

int tty_ioctl(uint64_t req, uintptr_t argp, pagetable_t user_pt, int cur_pgid) {
    switch (req) {
        case TCGETS: {
            if (argp == 0) return -EINVAL;
            struct linux_termios t;
            spin_lock(&g_tty.lock);
            t = g_tty.termios;
            spin_unlock(&g_tty.lock);
            return (copy_to_user(user_pt, argp, &t, sizeof(t)) == 0) ? 0 : -EFAULT;
        }
        case TCSETS:
        case TCSETSW:
        case TCSETSF: {
            if (argp == 0) return -EINVAL;
            struct linux_termios nt;
            if (copy_from_user(user_pt, &nt, argp, sizeof(nt)) != 0) {
                return -EFAULT;
            }
            bool flush = (req == TCSETSF);
            spin_lock(&g_tty.lock);
            tty_apply_termios_locked(&nt, flush);
            spin_unlock(&g_tty.lock);
            if (!flush) {
                task_wakeup(&g_tty.rx_chan);
                poll_notify();
            }
            return 0;
        }
        case TCGETS2: {
            if (argp == 0) return -EINVAL;
            struct linux_termios2 t2;
            memset(&t2, 0, sizeof(t2));
            spin_lock(&g_tty.lock);
            t2.c_iflag = g_tty.termios.c_iflag;
            t2.c_oflag = g_tty.termios.c_oflag;
            t2.c_cflag = g_tty.termios.c_cflag;
            t2.c_lflag = g_tty.termios.c_lflag;
            t2.c_line  = g_tty.termios.c_line;
            memcpy(t2.c_cc, g_tty.termios.c_cc, TTY_NCCS);
            spin_unlock(&g_tty.lock);
            t2.c_ispeed = 38400U;
            t2.c_ospeed = 38400U;
            return (copy_to_user(user_pt, argp, &t2, sizeof(t2)) == 0) ? 0 : -EFAULT;
        }
        case TCSETS2:
        case TCSETSW2:
        case TCSETSF2: {
            if (argp == 0) return -EINVAL;
            struct linux_termios2 t2;
            if (copy_from_user(user_pt, &t2, argp, sizeof(t2)) != 0) {
                return -EFAULT;
            }
            struct linux_termios nt;
            nt.c_iflag = t2.c_iflag;
            nt.c_oflag = t2.c_oflag;
            nt.c_cflag = t2.c_cflag;
            nt.c_lflag = t2.c_lflag;
            nt.c_line  = t2.c_line;
            memcpy(nt.c_cc, t2.c_cc, TTY_NCCS);
            bool flush = (req == TCSETSF2);
            spin_lock(&g_tty.lock);
            tty_apply_termios_locked(&nt, flush);
            spin_unlock(&g_tty.lock);
            if (!flush) {
                task_wakeup(&g_tty.rx_chan);
                poll_notify();
            }
            return 0;
        }
        case TCFLSH: {
            uint64_t queue = (uint64_t)argp;
            if (queue == TCIFLUSH || queue == TCIOFLUSH) {
                spin_lock(&g_tty.lock);
                tty_flush_input_locked();
                spin_unlock(&g_tty.lock);
            }
            return 0;
        }
        case TIOCGWINSZ: {
            if (argp == 0) return -EINVAL;
            struct linux_winsize ws;
            spin_lock(&g_tty.lock);
            ws = g_tty.winsize;
            spin_unlock(&g_tty.lock);
            return (copy_to_user(user_pt, argp, &ws, sizeof(ws)) == 0) ? 0 : -EFAULT;
        }
        case TIOCSWINSZ: {
            if (argp == 0) return -EINVAL;
            struct linux_winsize ws;
            if (copy_from_user(user_pt, &ws, argp, sizeof(ws)) != 0) {
                return -EFAULT;
            }
            spin_lock(&g_tty.lock);
            g_tty.winsize = ws;
            spin_unlock(&g_tty.lock);
            return 0;
        }
        case TIOCGPGRP: {
            if (argp == 0) return -EINVAL;
            spin_lock(&g_tty.lock);
            int pgrp = (g_tty.fg_pgrp > 0) ? g_tty.fg_pgrp : cur_pgid;
            spin_unlock(&g_tty.lock);
            return (copy_to_user(user_pt, argp, &pgrp, sizeof(pgrp)) == 0) ? 0 : -EFAULT;
        }
        case TIOCSPGRP: {
            if (argp == 0) return -EINVAL;
            int pgrp = 0;
            if (copy_from_user(user_pt, &pgrp, argp, sizeof(pgrp)) != 0) {
                return -EFAULT;
            }
            if (pgrp > 0) {
                spin_lock(&g_tty.lock);
                g_tty.fg_pgrp = pgrp;
                spin_unlock(&g_tty.lock);
                sched_set_fg_pid(pgrp);
            }
            return 0;
        }
        case TIOCSCTTY:
            if (cur_pgid > 0) {
                spin_lock(&g_tty.lock);
                if (g_tty.fg_pgrp <= 0) {
                    g_tty.fg_pgrp = cur_pgid;
                }
                spin_unlock(&g_tty.lock);
            }
            return 0;
        case TIOCGSID: {
            if (argp == 0) return -EINVAL;
            spin_lock(&g_tty.lock);
            int sid = (g_tty.fg_pgrp > 0) ? g_tty.fg_pgrp : cur_pgid;
            spin_unlock(&g_tty.lock);
            return (copy_to_user(user_pt, argp, &sid, sizeof(sid)) == 0) ? 0 : -EFAULT;
        }
        case FIONREAD: {
            if (argp == 0) return -EINVAL;
            bool drained_wake = false;
            spin_lock(&g_tty.lock);
            int drain_sig = tty_drain_uart_locked(&drained_wake);
            int avail = (int)g_tty.cooked_count;
            int fg = g_tty.fg_pgrp;
            spin_unlock(&g_tty.lock);
            if (drain_sig != 0) {
                tty_deliver_signal(fg, drain_sig);
            }
            return (copy_to_user(user_pt, argp, &avail, sizeof(avail)) == 0) ? 0 : -EFAULT;
        }
        case TIOCOUTQ: {
            if (argp == 0) return -EINVAL;
            int zero = 0;
            return (copy_to_user(user_pt, argp, &zero, sizeof(zero)) == 0) ? 0 : -EFAULT;
        }
        default:
            return -ENOTTY;
    }
}

static const struct vnode_ops g_tty_ops = {
    .read  = tty_read,
    .write = tty_write,
    .poll  = tty_poll,
};

const struct vnode_ops *tty_vfs_ops(void) {
    return &g_tty_ops;
}

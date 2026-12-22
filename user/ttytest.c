#include "ulib.h"

static void fail(const char *msg, int code) {
    uprintf("[ttytest] FAIL: %s (code=%d)\n", msg, code);
    sys_exit(1);
}

static int64_t now_ms(void) {
    struct linux_timespec ts = { 0, 0 };
    if (sys_clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fail("clock_gettime failed", -1);
    }
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

int main(void) {
    /* 1. TCGETS / TCSETS round-trip */
    struct linux_termios orig, mod, chk;
    if (sys_ioctl(STDIN_FD, TCGETS, &orig) != 0) {
        fail("TCGETS on stdin", -1);
    }
    if ((orig.c_lflag & (TTY_ICANON | TTY_ECHO | TTY_ISIG)) != (TTY_ICANON | TTY_ECHO | TTY_ISIG)) {
        fail("default termios missing ICANON|ECHO|ISIG", (int)orig.c_lflag);
    }

    mod = orig;
    mod.c_lflag &= ~(TTY_ECHO | TTY_ICANON);
    mod.c_cc[TTY_VMIN] = 0;
    mod.c_cc[TTY_VTIME] = 1;
    if (sys_ioctl(STDIN_FD, TCSETS, &mod) != 0) {
        fail("TCSETS raw", -1);
    }
    if (sys_ioctl(STDIN_FD, TCGETS, &chk) != 0) {
        fail("TCGETS verify raw", -1);
    }
    if ((chk.c_lflag & (TTY_ECHO | TTY_ICANON)) != 0 || chk.c_cc[TTY_VTIME] != 1) {
        sys_ioctl(STDIN_FD, TCSETS, &orig);
        fail("TCSETS round-trip mismatch", (int)chk.c_lflag);
    }
    if (sys_ioctl(STDIN_FD, TCSETS, &orig) != 0) {
        fail("TCSETS restore", -1);
    }

    /* 2. TIOCGWINSZ / TIOCSWINSZ round-trip */
    struct linux_winsize ws_orig, ws_new, ws_chk;
    if (sys_ioctl(STDOUT_FD, TIOCGWINSZ, &ws_orig) != 0) {
        fail("TIOCGWINSZ", -1);
    }
    if (ws_orig.ws_row == 0 || ws_orig.ws_col == 0) {
        fail("invalid default winsize", (int)ws_orig.ws_row);
    }
    ws_new = ws_orig;
    ws_new.ws_row = 40;
    ws_new.ws_col = 120;
    if (sys_ioctl(STDOUT_FD, TIOCSWINSZ, &ws_new) != 0) {
        fail("TIOCSWINSZ", -1);
    }
    if (sys_ioctl(STDOUT_FD, TIOCGWINSZ, &ws_chk) != 0 ||
        ws_chk.ws_row != 40 || ws_chk.ws_col != 120) {
        sys_ioctl(STDOUT_FD, TIOCSWINSZ, &ws_orig);
        fail("TIOCSWINSZ round-trip mismatch", (int)ws_chk.ws_row);
    }
    sys_ioctl(STDOUT_FD, TIOCSWINSZ, &ws_orig);

    /* 3. /dev/tty open + TCGETS */
    int ttyfd = sys_openat(AT_FDCWD, "/dev/tty", O_RDWR);
    if (ttyfd < 0) {
        fail("open /dev/tty", ttyfd);
    }
    if (sys_ioctl(ttyfd, TCGETS, &chk) != 0) {
        sys_close(ttyfd);
        fail("TCGETS on /dev/tty", -1);
    }
    sys_close(ttyfd);

    /* 4. -ENOTTY on pipe */
    int pfd[2] = { -1, -1 };
    if (sys_pipe2(pfd, 0) != 0) {
        fail("pipe2", -1);
    }
    int rc = sys_ioctl(pfd[0], TCGETS, &chk);
    if (rc != -ENOTTY) {
        fail("expected -ENOTTY on pipe", rc);
    }

    /* 5. O_NONBLOCK read returns -EAGAIN on empty pipe */
    int fl = sys_fcntl(pfd[0], F_GETFL, 0);
    if (fl < 0 || sys_fcntl(pfd[0], F_SETFL, (uint64_t)(fl | O_NONBLOCK)) != 0) {
        fail("fcntl O_NONBLOCK", fl);
    }
    char ch = 0;
    ssize_t rn = sys_read(pfd[0], &ch, 1);
    if (rn != -EAGAIN) {
        fail("expected -EAGAIN on empty nonblock pipe", (int)rn);
    }
    sys_fcntl(pfd[0], F_SETFL, (uint64_t)fl);

    /* 6. Blocking ppoll timeout on empty pipe (>= 40ms for 50ms timeout) */
    struct linux_pollfd pf = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
    struct linux_timespec tmo50 = { .tv_sec = 0, .tv_nsec = 50000000LL };
    int64_t t0 = now_ms();
    rc = sys_ppoll(&pf, 1, &tmo50, (void *)0);
    int64_t elapsed = now_ms() - t0;
    if (rc != 0 || elapsed < 40) {
        fail("ppoll empty pipe timeout", (int)elapsed);
    }

    /* 7. ppoll early wakeup when child writes to pipe after 30ms */
    int cpid = sys_fork();
    if (cpid < 0) {
        fail("fork", cpid);
    }
    if (cpid == 0) {
        sys_close(pfd[0]);
        struct linux_timespec dly = { .tv_sec = 0, .tv_nsec = 30000000LL };
        sys_nanosleep(&dly, (void *)0);
        sys_write(pfd[1], "X", 1);
        sys_close(pfd[1]);
        sys_exit(0);
    }
    struct linux_timespec tmo500 = { .tv_sec = 0, .tv_nsec = 500000000LL };
    t0 = now_ms();
    rc = sys_ppoll(&pf, 1, &tmo500, (void *)0);
    elapsed = now_ms() - t0;
    if (rc != 1 || !(pf.revents & POLLIN) || elapsed >= 450) {
        fail("ppoll early wakeup", rc);
    }
    if (sys_read(pfd[0], &ch, 1) != 1 || ch != 'X') {
        fail("pipe read after ppoll", (int)ch);
    }
    int st = 0;
    sys_wait4(cpid, &st, 0, (void *)0);

    /* 8. Blocking ppoll timeout on stdin (>= 20ms for 30ms timeout) */
    struct linux_pollfd inpf = { .fd = STDIN_FD, .events = POLLIN, .revents = 0 };
    struct linux_timespec tmo30 = { .tv_sec = 0, .tv_nsec = 30000000LL };
    t0 = now_ms();
    rc = sys_ppoll(&inpf, 1, &tmo30, (void *)0);
    elapsed = now_ms() - t0;
    /* Note: if user had piped input already, rc==1 is also valid; otherwise elapsed >= 20 */
    if (rc < 0 || (rc == 0 && elapsed < 20)) {
        fail("ppoll stdin timeout", (int)elapsed);
    }

    /* 9. pselect6 timeout and ready check */
    uint64_t rset = 1ULL << pfd[0];
    struct linux_timespec tmo40 = { .tv_sec = 0, .tv_nsec = 40000000LL };
    t0 = now_ms();
    rc = sys_pselect6(pfd[0] + 1, &rset, (void *)0, (void *)0, &tmo40, (void *)0);
    elapsed = now_ms() - t0;
    if (rc != 0 || rset != 0 || elapsed < 30) {
        fail("pselect6 timeout", (int)elapsed);
    }
    if (sys_write(pfd[1], "Y", 1) != 1) {
        fail("pipe write for pselect6", -1);
    }
    rset = 1ULL << pfd[0];
    rc = sys_pselect6(pfd[0] + 1, &rset, (void *)0, (void *)0, &tmo40, (void *)0);
    if (rc != 1 || !(rset & (1ULL << pfd[0]))) {
        fail("pselect6 ready", rc);
    }
    sys_read(pfd[0], &ch, 1);

    sys_close(pfd[0]);
    sys_close(pfd[1]);
    uputs("[ttytest] all Phase 7 TTY & poll checks passed!\n");
    return 0;
}

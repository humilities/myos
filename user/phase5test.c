#include "ulib.h"

int main(void) {
    uprintf("[phase5test] starting (pid=%d)\n", sys_getpid());

    /* 1. pipe2 + dup3 + fork + wait4 + EOF */
    int pfd[2];
    if (sys_pipe2(pfd, 0) != 0) {
        uputs("[phase5test] FAIL: pipe2\n");
        return 1;
    }
    int pid = sys_fork();
    if (pid < 0) {
        uputs("[phase5test] FAIL: fork\n");
        return 2;
    }
    if (pid == 0) {
        sys_close(pfd[0]);
        sys_dup3(pfd[1], STDOUT_FD, 0);
        sys_close(pfd[1]);
        uputs("pipe_payload_ok");
        sys_exit(0);
    }
    sys_close(pfd[1]);
    char pbuf[64];
    size_t ptotal = 0;
    for (;;) {
        ssize_t n = sys_read(pfd[0], pbuf + ptotal, sizeof(pbuf) - 1 - ptotal);
        if (n <= 0) {
            break;
        }
        ptotal += (size_t)n;
    }
    sys_close(pfd[0]);
    pbuf[ptotal] = '\0';
    int st = 0;
    sys_wait4(pid, &st, 0, (void *)0);
    if (ustrcmp(pbuf, "pipe_payload_ok") != 0 || WEXITSTATUS(st) != 0) {
        uprintf("[phase5test] FAIL: pipe got '%s' exit=%d\n", pbuf, WEXITSTATUS(st));
        return 3;
    }

    /* 2. kill(child, SIGINT) -> WEXITSTATUS == 130 (128 + 2) */
    int spid = sys_fork();
    if (spid < 0) {
        uputs("[phase5test] FAIL: fork for SIGINT\n");
        return 4;
    }
    if (spid == 0) {
        for (;;) {
            sys_yield();
        }
    }
    sys_yield();
    if (sys_kill(spid, SIGINT) != 0) {
        uputs("[phase5test] FAIL: kill(SIGINT)\n");
        return 5;
    }
    st = 0;
    int wspid = sys_wait4(spid, &st, 0, (void *)0);
    if (wspid != spid || WEXITSTATUS(st) != 130) {
        uprintf("[phase5test] FAIL: SIGINT wait got pid=%d exit=%d\n",
                wspid, WEXITSTATUS(st));
        return 6;
    }

    /* 3. tmpfs create, write, readback, truncate, rewrite */
    int fd = sys_openat(AT_FDCWD, "/tmp/t5.txt", O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        uputs("[phase5test] FAIL: open /tmp/t5.txt for write\n");
        return 7;
    }
    sys_write(fd, "first_value_123", 15);
    sys_close(fd);

    fd = sys_openat(AT_FDCWD, "/tmp/t5.txt", O_WRONLY | O_TRUNC);
    if (fd < 0) {
        uputs("[phase5test] FAIL: truncate /tmp/t5.txt\n");
        return 8;
    }
    sys_write(fd, "ok", 2);
    sys_close(fd);

    /* 4. chdir("/tmp") + getcwd + relative openat */
    if (sys_chdir("/tmp") != 0) {
        uputs("[phase5test] FAIL: chdir /tmp\n");
        return 9;
    }
    char cwd[64];
    if (!sys_getcwd(cwd, sizeof(cwd)) || ustrcmp(cwd, "/tmp") != 0) {
        uprintf("[phase5test] FAIL: getcwd got '%s'\n", cwd);
        return 10;
    }
    fd = sys_openat(AT_FDCWD, "t5.txt", O_RDONLY);
    if (fd < 0) {
        uputs("[phase5test] FAIL: relative openat t5.txt\n");
        return 11;
    }
    char rbuf[32];
    ssize_t rn = sys_read(fd, rbuf, sizeof(rbuf) - 1);
    sys_close(fd);
    rbuf[(rn > 0) ? rn : 0] = '\0';
    if (ustrcmp(rbuf, "ok") != 0) {
        uprintf("[phase5test] FAIL: tmpfs readback '%s'\n", rbuf);
        return 12;
    }
    sys_chdir("/");

    /* 5. Ext2 /disk read/write/getdents64 (if mounted) */
    int dfd = sys_openat(AT_FDCWD, "/disk", O_RDONLY);
    if (dfd >= 0) {
        sys_close(dfd);
        int wfd = sys_openat(AT_FDCWD, "/disk/p5.txt", O_WRONLY | O_CREAT | O_TRUNC);
        if (wfd < 0) {
            uputs("[phase5test] FAIL: create /disk/p5.txt\n");
            return 13;
        }
        const char *msg = "ext2_rw_verified\n";
        if (sys_write(wfd, msg, ustrlen(msg)) != (ssize_t)ustrlen(msg)) {
            uputs("[phase5test] FAIL: write /disk/p5.txt\n");
            sys_close(wfd);
            return 14;
        }
        sys_close(wfd);

        int rfd = sys_openat(AT_FDCWD, "/disk/p5.txt", O_RDONLY);
        if (rfd < 0) {
            uputs("[phase5test] FAIL: open /disk/p5.txt for read\n");
            return 15;
        }
        char dbuf[64];
        ssize_t dn = sys_read(rfd, dbuf, sizeof(dbuf) - 1);
        sys_close(rfd);
        dbuf[(dn > 0) ? dn : 0] = '\0';
        if (ustrcmp(dbuf, msg) != 0) {
            uprintf("[phase5test] FAIL: ext2 readback '%s'\n", dbuf);
            return 16;
        }
        uputs("[phase5test] ext2 /disk/p5.txt rw OK\n");
    }

    uputs("[user] phase5test PASSED!\n");
    return 0;
}

#include "ulib.h"

static volatile int g_shared = 123;

int main(void) {
    uprintf("[forktest] starting (pid=%d ppid=%d)\n", sys_getpid(), sys_getppid());

    /* (a) fork + address-space isolation + wait4 exit code 77 */
    int pid = sys_fork();
    if (pid < 0) {
        uputs("[forktest] FAIL: fork failed\n");
        return 1;
    }
    if (pid == 0) {
        g_shared = 999;
        uprintf("[forktest] child pid=%d modified g_shared=%d, exiting 77\n",
                sys_getpid(), g_shared);
        sys_exit(77);
    }

    int status = 0;
    int wpid = sys_wait4(pid, &status, 0, 0);
    if (wpid != pid || WEXITSTATUS(status) != 77) {
        uprintf("[forktest] FAIL: wait4 got pid=%d status=%d\n", wpid, WEXITSTATUS(status));
        return 2;
    }
    if (g_shared != 123) {
        uprintf("[forktest] FAIL: address space not isolated (g_shared=%d)\n", g_shared);
        return 3;
    }

    /* (b) fork + execve("/bin/hello", ...) + wait4 */
    int epid = sys_fork();
    if (epid < 0) {
        uputs("[forktest] FAIL: second fork failed\n");
        return 4;
    }
    if (epid == 0) {
        char *args[] = { "/bin/hello", "from_execve", 0 };
        sys_execve("/bin/hello", args, 0);
        uputs("[forktest] FAIL: execve returned!\n");
        sys_exit(99);
    }
    status = 0;
    wpid = sys_wait4(epid, &status, 0, 0);
    if (wpid != epid || WEXITSTATUS(status) != 0) {
        uprintf("[forktest] FAIL: execve child exit=%d\n", WEXITSTATUS(status));
        return 5;
    }

    /* (c) brk grow / write / read */
    char *old_brk = (char *)sys_brk(0);
    char *new_brk = (char *)sys_brk(old_brk + 8192);
    if (new_brk != old_brk + 8192) {
        uprintf("[forktest] FAIL: brk failed (%p -> %p)\n", old_brk, new_brk);
        return 6;
    }
    old_brk[0] = 'O';
    old_brk[4096] = 'K';
    if (old_brk[0] != 'O' || old_brk[4096] != 'K') {
        uputs("[forktest] FAIL: brk readback mismatch\n");
        return 7;
    }

    /* (d) mmap / munmap */
    uint64_t *mp = (uint64_t *)sys_mmap(0, 4096, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((int64_t)(uintptr_t)mp < 0) {
        uprintf("[forktest] FAIL: mmap failed (%p)\n", mp);
        return 8;
    }
    mp[0] = 0x1122334455667788ULL;
    if (mp[0] != 0x1122334455667788ULL) {
        uputs("[forktest] FAIL: mmap readback mismatch\n");
        return 9;
    }
    if (sys_munmap(mp, 4096) != 0) {
        uputs("[forktest] FAIL: munmap failed\n");
        return 10;
    }

    /* (e) reading /proc/version */
    int fd = sys_openat(AT_FDCWD, "/proc/version", O_RDONLY);
    if (fd < 0) {
        uputs("[forktest] FAIL: open /proc/version failed\n");
        return 11;
    }
    char vbuf[128];
    ssize_t vn = sys_read(fd, vbuf, sizeof(vbuf) - 1);
    sys_close(fd);
    if (vn <= 0) {
        uputs("[forktest] FAIL: read /proc/version failed\n");
        return 12;
    }
    vbuf[vn] = '\0';
    uprintf("[forktest] /proc/version: %s", vbuf);

    uputs("[user] forktest PASSED!\n");
    return 0;
}

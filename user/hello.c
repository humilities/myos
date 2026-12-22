#include "ulib.h"

int main(int argc, char **argv) {
    uprintf("[hello] pid=%d ppid=%d argc=%d\n", sys_getpid(), sys_getppid(), argc);
    for (int i = 0; i < argc; i++) {
        uprintf("[hello] argv[%d] = '%s'\n", i, argv[i]);
    }

    int fd = sys_openat(AT_FDCWD, "/etc/motd", O_RDONLY);
    if (fd >= 0) {
        char buf[128];
        ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            uprintf("[hello] /etc/motd: %s", buf);
        }
        sys_close(fd);
    }

    return 0;
}

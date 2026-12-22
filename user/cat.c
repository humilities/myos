#include "ulib.h"

static int cat_fd(int fd) {
    char buf[256];
    for (;;) {
        ssize_t n = sys_read(fd, buf, sizeof(buf));
        if (n < 0) {
            uprintf("cat: read error (%d)\n", (int)n);
            return 1;
        }
        if (n == 0) {
            break;
        }
        sys_write(STDOUT_FD, buf, (size_t)n);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        return cat_fd(STDIN_FD);
    }

    int rc = 0;
    for (int i = 1; i < argc; i++) {
        int fd = sys_openat(AT_FDCWD, argv[i], O_RDONLY);
        if (fd < 0) {
            uprintf("cat: cannot open '%s' (err=%d)\n", argv[i], fd);
            rc = 1;
            continue;
        }
        if (cat_fd(fd) != 0) {
            rc = 1;
        }
        sys_close(fd);
    }
    return rc;
}

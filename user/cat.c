#include "ulib.h"

int main(int argc, char **argv) {
    if (argc < 2) {
        uputs("usage: cat <path>\n");
        return 1;
    }

    int fd = sys_openat(AT_FDCWD, argv[1], O_RDONLY);
    if (fd < 0) {
        uprintf("cat: cannot open '%s' (err=%d)\n", argv[1], fd);
        return 1;
    }

    char buf[256];
    for (;;) {
        ssize_t n = sys_read(fd, buf, sizeof(buf));
        if (n < 0) {
            uprintf("cat: read error (%d)\n", (int)n);
            sys_close(fd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        sys_write(STDOUT_FD, buf, (size_t)n);
    }

    sys_close(fd);
    return 0;
}

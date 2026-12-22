#include "ulib.h"

int main(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : "/";
    int fd = sys_openat(AT_FDCWD, path, O_RDONLY);
    if (fd < 0) {
        uprintf("ls: cannot open '%s' (err=%d)\n", path, fd);
        return 1;
    }

    char buf[1024];
    for (;;) {
        ssize_t n = sys_getdents64(fd, buf, sizeof(buf));
        if (n < 0) {
            uprintf("ls: getdents64 failed (err=%d)\n", (int)n);
            sys_close(fd);
            return 1;
        }
        if (n == 0) {
            break;
        }

        size_t pos = 0;
        while (pos < (size_t)n) {
            struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + pos);
            if (d->d_type == DT_DIR) {
                uprintf("%s/\n", d->d_name);
            } else {
                uprintf("%s\n", d->d_name);
            }
            pos += d->d_reclen;
        }
    }

    sys_close(fd);
    return 0;
}

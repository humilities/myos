#include "ulib.h"

static void grep_fd(int fd, const char *pattern) {
    char ch;
    char line[256];
    size_t len = 0;

    for (;;) {
        ssize_t n = sys_read(fd, &ch, 1);
        if (n <= 0) {
            if (len > 0) {
                line[len] = '\0';
                if (ustrstr(line, pattern)) {
                    uprintf("%s\n", line);
                }
            }
            break;
        }
        if (ch == '\n') {
            line[len] = '\0';
            if (ustrstr(line, pattern)) {
                uprintf("%s\n", line);
            }
            len = 0;
        } else if (ch != '\r' && len + 1 < sizeof(line)) {
            line[len++] = ch;
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        uputs("usage: grep <pattern> [file...]\n");
        return 1;
    }

    const char *pattern = argv[1];
    if (argc == 2) {
        grep_fd(STDIN_FD, pattern);
    } else {
        for (int i = 2; i < argc; i++) {
            int fd = sys_openat(AT_FDCWD, argv[i], O_RDONLY);
            if (fd < 0) {
                uprintf("grep: cannot open '%s'\n", argv[i]);
                return 1;
            }
            grep_fd(fd, pattern);
            sys_close(fd);
        }
    }
    return 0;
}

#include "ulib.h"

static void count_fd(int fd, uint64_t *lines, uint64_t *words, uint64_t *bytes) {
    char buf[256];
    int in_word = 0;

    for (;;) {
        ssize_t n = sys_read(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            (*bytes)++;
            if (c == '\n') {
                (*lines)++;
            }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                (*words)++;
            }
        }
    }
}

int main(int argc, char **argv) {
    uint64_t lines = 0, words = 0, bytes = 0;

    if (argc < 2) {
        count_fd(STDIN_FD, &lines, &words, &bytes);
    } else {
        for (int i = 1; i < argc; i++) {
            int fd = sys_openat(AT_FDCWD, argv[i], O_RDONLY);
            if (fd < 0) {
                uprintf("wc: cannot open '%s'\n", argv[i]);
                return 1;
            }
            count_fd(fd, &lines, &words, &bytes);
            sys_close(fd);
        }
    }

    uprintf("%lu %lu %lu\n", lines, words, bytes);
    return 0;
}

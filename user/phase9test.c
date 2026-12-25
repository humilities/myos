#include "ulib.h"

static int read_all(const char *path, char *buf, size_t cap) {
    int fd = sys_openat(AT_FDCWD, path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    size_t total = 0;
    while (total + 1 < cap) {
        ssize_t n = sys_read(fd, buf + total, cap - 1 - total);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    sys_close(fd);
    buf[total] = '\0';
    return (int)total;
}

static int write_pattern_file(const char *path, size_t size, uint8_t seed) {
    int fd = sys_openat(AT_FDCWD, path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        return -1;
    }
    uint8_t chunk[1024];
    size_t done = 0;
    while (done < size) {
        size_t n = size - done;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = (uint8_t)((done + i + seed) ^ ((done + i) >> 8));
        }
        if (sys_write(fd, chunk, n) != (ssize_t)n) {
            sys_close(fd);
            return -2;
        }
        done += n;
    }
    sys_close(fd);
    return 0;
}

static int verify_pattern_file(const char *path, size_t expected_size, uint8_t seed) {
    int fd = sys_openat(AT_FDCWD, path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    uint8_t chunk[1024];
    size_t done = 0;
    for (;;) {
        ssize_t n = sys_read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            sys_close(fd);
            return -2;
        }
        if (n == 0) {
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            uint8_t exp = (uint8_t)((done + (size_t)i + seed) ^ ((done + (size_t)i) >> 8));
            if (chunk[i] != exp) {
                sys_close(fd);
                return -3;
            }
        }
        done += (size_t)n;
    }
    sys_close(fd);
    return (done == expected_size) ? 0 : -4;
}

static int cleanup_tree(void) {
    /* Best-effort cleanup of any leftover paths from a previous boot */
    sys_unlinkat(AT_FDCWD, "/disk/p9/moved_dir/nested.txt", 0);
    sys_unlinkat(AT_FDCWD, "/disk/p9/a/b/c/nested.txt", 0);
    sys_unlinkat(AT_FDCWD, "/disk/p9/a/b/c/renamed.txt", 0);
    sys_unlinkat(AT_FDCWD, "/disk/p9/big.bin", 0);
    sys_unlinkat(AT_FDCWD, "/disk/p9/evict.bin", 0);
    sys_unlinkat(AT_FDCWD, "/disk/p9/moved_dir", AT_REMOVEDIR);
    sys_unlinkat(AT_FDCWD, "/disk/p9/a/b/c", AT_REMOVEDIR);
    sys_unlinkat(AT_FDCWD, "/disk/p9/a/b", AT_REMOVEDIR);
    sys_unlinkat(AT_FDCWD, "/disk/p9/a", AT_REMOVEDIR);
    sys_unlinkat(AT_FDCWD, "/disk/p9", AT_REMOVEDIR);
    return 0;
}

int main(void) {
    uprintf("[phase9test] starting (pid=%d)\n", sys_getpid());

    /* 1. Nested Ext2 directories & CRUD */
    cleanup_tree();
    if (sys_mkdirat(AT_FDCWD, "/disk/p9", 0755) != 0 ||
        sys_mkdirat(AT_FDCWD, "/disk/p9/a", 0755) != 0 ||
        sys_mkdirat(AT_FDCWD, "/disk/p9/a/b", 0755) != 0 ||
        sys_mkdirat(AT_FDCWD, "/disk/p9/a/b/c", 0755) != 0) {
        uputs("[phase9test] FAIL: nested mkdirat\n");
        return 1;
    }

    int fd = sys_openat(AT_FDCWD, "/disk/p9/a/b/c/nested.txt", O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        uputs("[phase9test] FAIL: create nested file\n");
        return 2;
    }
    const char *msg = "ext2_nested_dir_ok\n";
    if (sys_write(fd, msg, ustrlen(msg)) != (ssize_t)ustrlen(msg)) {
        uputs("[phase9test] FAIL: write nested file\n");
        sys_close(fd);
        return 3;
    }
    sys_close(fd);

    /* Reject removing non-empty dir and unlinking a dir */
    if (sys_unlinkat(AT_FDCWD, "/disk/p9/a/b/c", AT_REMOVEDIR) == 0) {
        uputs("[phase9test] FAIL: rmdir should fail on non-empty dir\n");
        return 4;
    }
    if (sys_unlinkat(AT_FDCWD, "/disk/p9/a/b/c", 0) == 0) {
        uputs("[phase9test] FAIL: unlink should fail on directory\n");
        return 5;
    }

    /* Same-dir rename */
    if (sys_renameat(AT_FDCWD, "/disk/p9/a/b/c/nested.txt",
                     AT_FDCWD, "/disk/p9/a/b/c/renamed.txt") != 0) {
        uputs("[phase9test] FAIL: same-dir rename\n");
        return 6;
    }

    /* Cross-dir file move back to nested.txt inside renamed directory */
    if (sys_renameat(AT_FDCWD, "/disk/p9/a/b/c", AT_FDCWD, "/disk/p9/moved_dir") != 0) {
        uputs("[phase9test] FAIL: cross-dir directory rename\n");
        return 7;
    }
    if (sys_renameat(AT_FDCWD, "/disk/p9/moved_dir/renamed.txt",
                     AT_FDCWD, "/disk/p9/moved_dir/nested.txt") != 0) {
        uputs("[phase9test] FAIL: rename inside moved dir\n");
        return 8;
    }
    char rbuf[64];
    if (read_all("/disk/p9/moved_dir/nested.txt", rbuf, sizeof(rbuf)) < 0 ||
        ustrcmp(rbuf, msg) != 0) {
        uprintf("[phase9test] FAIL: nested readback '%s'\n", rbuf);
        return 9;
    }

    /* 2. Single-indirect large file (72 KiB = 18 blocks > 12 direct blocks) + ftruncate */
    const size_t big_sz = 72U * 1024U;
    if (write_pattern_file("/disk/p9/big.bin", big_sz, 0x37) != 0) {
        uputs("[phase9test] FAIL: write 72 KiB indirect file\n");
        return 10;
    }
    if (verify_pattern_file("/disk/p9/big.bin", big_sz, 0x37) != 0) {
        uputs("[phase9test] FAIL: verify 72 KiB indirect file\n");
        return 11;
    }
    fd = sys_openat(AT_FDCWD, "/disk/p9/big.bin", O_RDWR);
    if (fd < 0 || sys_ftruncate(fd, 50U * 1024U) != 0) {
        uputs("[phase9test] FAIL: ftruncate 72K->50K\n");
        if (fd >= 0) sys_close(fd);
        return 12;
    }
    sys_close(fd);
    if (verify_pattern_file("/disk/p9/big.bin", 50U * 1024U, 0x37) != 0) {
        uputs("[phase9test] FAIL: verify truncated 50 KiB file\n");
        return 13;
    }

    /* 3. LRU Block Cache eviction stress (> 64 blocks: 300 KiB = 75 blocks) */
    const size_t evict_sz = 300U * 1024U;
    if (write_pattern_file("/disk/p9/evict.bin", evict_sz, 0x91) != 0) {
        uputs("[phase9test] FAIL: write 300 KiB eviction file\n");
        return 14;
    }
    if (verify_pattern_file("/disk/p9/evict.bin", evict_sz, 0x91) != 0) {
        uputs("[phase9test] FAIL: verify 300 KiB eviction file\n");
        return 15;
    }

    /* Remove temp files and directories, then sync */
    if (sys_unlinkat(AT_FDCWD, "/disk/p9/big.bin", 0) != 0 ||
        sys_unlinkat(AT_FDCWD, "/disk/p9/evict.bin", 0) != 0 ||
        sys_unlinkat(AT_FDCWD, "/disk/p9/moved_dir/nested.txt", 0) != 0 ||
        sys_unlinkat(AT_FDCWD, "/disk/p9/moved_dir", AT_REMOVEDIR) != 0 ||
        sys_unlinkat(AT_FDCWD, "/disk/p9/a/b", AT_REMOVEDIR) != 0 ||
        sys_unlinkat(AT_FDCWD, "/disk/p9/a", AT_REMOVEDIR) != 0 ||
        sys_unlinkat(AT_FDCWD, "/disk/p9", AT_REMOVEDIR) != 0) {
        uputs("[phase9test] FAIL: cleanup unlink/rmdir\n");
        return 16;
    }

    if (sys_sync() != 0) {
        uputs("[phase9test] FAIL: sys_sync\n");
        return 17;
    }

    /* 4. Check /proc/bcache stats */
    char pbuf[1024];
    if (read_all("/proc/bcache", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "Hits:") || !ustrstr(pbuf, "Evictions:") ||
        !ustrstr(pbuf, "Writebacks:") || !ustrstr(pbuf, "SyncCalls:")) {
        uputs("[phase9test] FAIL: /proc/bcache format\n");
        return 18;
    }

    /* 5. Dynamic /proc/self entries and global /proc/stat /proc/interrupts /proc/loadavg */
    if (read_all("/proc/self/status", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "Name:\tphase9test") || !ustrstr(pbuf, "VmRSS:")) {
        uputs("[phase9test] FAIL: /proc/self/status\n");
        return 19;
    }
    if (read_all("/proc/self/cmdline", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "phase9test")) {
        uputs("[phase9test] FAIL: /proc/self/cmdline\n");
        return 20;
    }
    if (read_all("/proc/self/stat", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "(phase9test)")) {
        uputs("[phase9test] FAIL: /proc/self/stat\n");
        return 21;
    }
    if (read_all("/proc/self/maps", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "[stack]")) {
        uputs("[phase9test] FAIL: /proc/self/maps\n");
        return 22;
    }
    if (read_all("/proc/stat", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "cpu0 ") || !ustrstr(pbuf, "processes ")) {
        uputs("[phase9test] FAIL: /proc/stat\n");
        return 23;
    }
    if (read_all("/proc/interrupts", pbuf, sizeof(pbuf)) <= 0 ||
        !ustrstr(pbuf, "SBI-timer") || !ustrstr(pbuf, "SBI-IPI")) {
        uputs("[phase9test] FAIL: /proc/interrupts\n");
        return 24;
    }
    if (read_all("/proc/loadavg", pbuf, sizeof(pbuf)) <= 0) {
        uputs("[phase9test] FAIL: /proc/loadavg\n");
        return 25;
    }

    uputs("[user] phase9test PASSED!\n");
    return 0;
}

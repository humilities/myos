#include "ulib.h"

#define NUM_WORKERS 4
#define COW_PAGES   4
#define PAGE_SZ     4096UL

static volatile uint64_t g_shared[COW_PAGES * (PAGE_SZ / sizeof(uint64_t))];

static void fail(const char *msg, int code) {
    uprintf("[smptest] FAIL: %s (code=%d)\n", msg, code);
    sys_exit(1);
}

static int count_proc_cpus(void) {
    int fd = sys_openat(AT_FDCWD, "/proc/cpuinfo", O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    char buf[2048];
    size_t total = 0;
    while (total + 1 < sizeof(buf)) {
        ssize_t n = sys_read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    sys_close(fd);
    buf[total] = '\0';

    int n = 0;
    const char *p = buf;
    while ((p = ustrstr(p, "processor")) != (const char *)0) {
        n++;
        p += 9;
    }
    return n;
}

int main(void) {
    int ncpus = count_proc_cpus();
    if (ncpus < 4) {
        fail("expected >= 4 CPUs in /proc/cpuinfo", ncpus);
    }

    for (size_t i = 0; i < COW_PAGES; i++) {
        g_shared[i * (PAGE_SZ / sizeof(uint64_t))] = 0x11110000ULL + i;
    }

    int pids[NUM_WORKERS];
    for (int w = 0; w < NUM_WORKERS; w++) {
        int pid = sys_fork();
        if (pid < 0) {
            fail("fork failed", pid);
        }
        if (pid == 0) {
            uint64_t tag = (uint64_t)(w + 1) * 0x1000000ULL;
            /* Trigger parallel CoW faults across multiple pages */
            for (size_t i = 0; i < COW_PAGES; i++) {
                size_t idx = i * (PAGE_SZ / sizeof(uint64_t));
                if (g_shared[idx] != 0x11110000ULL + i) {
                    sys_exit(10 + w);
                }
                g_shared[idx] = tag + i;
            }

            /* Parallel mmap / write / munmap (triggers remote TLB shootdowns) */
            void *p = sys_mmap((void *)0, PAGE_SZ * 2UL, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if ((int64_t)(uintptr_t)p < 0) {
                sys_exit(20 + w);
            }
            volatile uint64_t *vp = (volatile uint64_t *)p;
            vp[0] = tag ^ 0xA5A5A5A5ULL;
            vp[PAGE_SZ / sizeof(uint64_t)] = tag ^ 0x5A5A5A5AULL;

            /* CPU compute burn across cores */
            volatile uint64_t acc = 0;
            for (uint64_t k = 0; k < 40000ULL; k++) {
                acc += (k ^ tag);
            }
            (void)acc;

            if (vp[0] != (tag ^ 0xA5A5A5A5ULL) ||
                vp[PAGE_SZ / sizeof(uint64_t)] != (tag ^ 0x5A5A5A5AULL)) {
                sys_exit(30 + w);
            }
            if (sys_munmap(p, PAGE_SZ * 2UL) != 0) {
                sys_exit(40 + w);
            }

            /* Confirm private CoW pages remained uncorrupted */
            for (size_t i = 0; i < COW_PAGES; i++) {
                size_t idx = i * (PAGE_SZ / sizeof(uint64_t));
                if (g_shared[idx] != tag + i) {
                    sys_exit(50 + w);
                }
            }
            sys_exit(60 + w);
        }
        pids[w] = pid;
    }

    for (int w = 0; w < NUM_WORKERS; w++) {
        int st = 0;
        int wp = sys_wait4(pids[w], &st, 0, (void *)0);
        if (wp != pids[w] || WEXITSTATUS(st) != 60 + w) {
            fail("worker mismatch", WEXITSTATUS(st));
        }
    }

    /* Confirm parent CoW pages remained untouched */
    for (size_t i = 0; i < COW_PAGES; i++) {
        if (g_shared[i * (PAGE_SZ / sizeof(uint64_t))] != 0x11110000ULL + i) {
            fail("parent CoW page corrupted", (int)i);
        }
    }

    uprintf("[smptest] 4-core SMP user stress test passed! (cpus=%d)\n", ncpus);
    return 0;
}

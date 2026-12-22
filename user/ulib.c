#include "ulib.h"

#define SYS_openat      56
#define SYS_close       57
#define SYS_getdents64  61
#define SYS_read        63
#define SYS_write       64
#define SYS_exit        93
#define SYS_sched_yield 124
#define SYS_getpid      172
#define SYS_getppid     173
#define SYS_brk         214
#define SYS_munmap      215
#define SYS_clone       220
#define SYS_execve      221
#define SYS_mmap        222
#define SYS_wait4       260

static inline int64_t syscall6(int64_t nr, int64_t arg0, int64_t arg1, int64_t arg2,
                               int64_t arg3, int64_t arg4, int64_t arg5) {
    register int64_t a0 __asm__("a0") = arg0;
    register int64_t a1 __asm__("a1") = arg1;
    register int64_t a2 __asm__("a2") = arg2;
    register int64_t a3 __asm__("a3") = arg3;
    register int64_t a4 __asm__("a4") = arg4;
    register int64_t a5 __asm__("a5") = arg5;
    register int64_t a7 __asm__("a7") = nr;

    __asm__ volatile("ecall"
                     : "+r"(a0)
                     : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a7)
                     : "memory");
    return a0;
}

int sys_openat(int dirfd, const char *path, uint32_t flags) {
    return (int)syscall6(SYS_openat, dirfd, (int64_t)(uintptr_t)path, flags, 0, 0, 0);
}

int sys_close(int fd) {
    return (int)syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
}

ssize_t sys_read(int fd, void *buf, size_t count) {
    return (ssize_t)syscall6(SYS_read, fd, (int64_t)(uintptr_t)buf, (int64_t)count, 0, 0, 0);
}

ssize_t sys_write(int fd, const void *buf, size_t count) {
    return (ssize_t)syscall6(SYS_write, fd, (int64_t)(uintptr_t)buf, (int64_t)count, 0, 0, 0);
}

ssize_t sys_getdents64(int fd, void *dirp, size_t count) {
    return (ssize_t)syscall6(SYS_getdents64, fd, (int64_t)(uintptr_t)dirp, (int64_t)count, 0, 0, 0);
}

void sys_exit(int code) {
    syscall6(SYS_exit, code, 0, 0, 0, 0, 0);
    for (;;) {}
}

int sys_getpid(void) {
    return (int)syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0);
}

int sys_getppid(void) {
    return (int)syscall6(SYS_getppid, 0, 0, 0, 0, 0, 0);
}

int sys_fork(void) {
    /* Linux SIGCHLD = 17 */
    return (int)syscall6(SYS_clone, 17, 0, 0, 0, 0, 0);
}

int sys_execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)syscall6(SYS_execve, (int64_t)(uintptr_t)path,
                         (int64_t)(uintptr_t)argv, (int64_t)(uintptr_t)envp, 0, 0, 0);
}

int sys_wait4(int pid, int *wstatus, int options, void *rusage) {
    return (int)syscall6(SYS_wait4, pid, (int64_t)(uintptr_t)wstatus,
                         options, (int64_t)(uintptr_t)rusage, 0, 0);
}

void *sys_brk(void *addr) {
    return (void *)(uintptr_t)syscall6(SYS_brk, (int64_t)(uintptr_t)addr, 0, 0, 0, 0, 0);
}

void *sys_mmap(void *addr, size_t len, uint32_t prot, uint32_t flags, int fd, size_t off) {
    return (void *)(uintptr_t)syscall6(SYS_mmap, (int64_t)(uintptr_t)addr, (int64_t)len,
                                       prot, flags, fd, (int64_t)off);
}

int sys_munmap(void *addr, size_t len) {
    return (int)syscall6(SYS_munmap, (int64_t)(uintptr_t)addr, (int64_t)len, 0, 0, 0, 0);
}

int sys_yield(void) {
    return (int)syscall6(SYS_sched_yield, 0, 0, 0, 0, 0, 0);
}

size_t ustrlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int ustrcmp(const char *a, const char *b) {
    while (*a && (*a == *b)) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

void uputs(const char *s) {
    sys_write(STDOUT_FD, s, ustrlen(s));
}

static void uput_char(char c, int *cnt) {
    sys_write(STDOUT_FD, &c, 1);
    (*cnt)++;
}

static void uprint_uint(uint64_t val, int base, int *cnt) {
    static const char digits[] = "0123456789abcdef";
    char buf[32];
    int i = 0;
    if (val == 0) {
        buf[i++] = '0';
    } else {
        while (val > 0) {
            buf[i++] = digits[val % (uint64_t)base];
            val /= (uint64_t)base;
        }
    }
    while (i > 0) {
        uput_char(buf[--i], cnt);
    }
}

static void uprint_int(int64_t val, int *cnt) {
    uint64_t u;
    if (val < 0) {
        uput_char('-', cnt);
        u = (uint64_t)(-(val + 1)) + 1ULL;
    } else {
        u = (uint64_t)val;
    }
    uprint_uint(u, 10, cnt);
}

int uprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int cnt = 0;

    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            uput_char(*fmt, &cnt);
            continue;
        }
        fmt++;
        int long_cnt = 0;
        while (*fmt == 'l') {
            long_cnt++;
            fmt++;
        }
        switch (*fmt) {
            case 's': {
                const char *s = va_arg(ap, const char *);
                if (!s) s = "(null)";
                size_t len = ustrlen(s);
                sys_write(STDOUT_FD, s, len);
                cnt += (int)len;
                break;
            }
            case 'c':
                uput_char((char)va_arg(ap, int), &cnt);
                break;
            case 'd': {
                int64_t v = long_cnt ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
                uprint_int(v, &cnt);
                break;
            }
            case 'u': {
                uint64_t v = long_cnt ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                uprint_uint(v, 10, &cnt);
                break;
            }
            case 'x': {
                uint64_t v = long_cnt ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                uprint_uint(v, 16, &cnt);
                break;
            }
            case 'p': {
                uintptr_t v = (uintptr_t)va_arg(ap, void *);
                uput_char('0', &cnt);
                uput_char('x', &cnt);
                uprint_uint((uint64_t)v, 16, &cnt);
                break;
            }
            case '%':
                uput_char('%', &cnt);
                break;
            default:
                uput_char('%', &cnt);
                uput_char(*fmt, &cnt);
                break;
        }
    }

    va_end(ap);
    return cnt;
}

#include "ulib.h"

#define SYS_getcwd       17
#define SYS_dup          23
#define SYS_dup3          24
#define SYS_fcntl         25
#define SYS_ioctl         29
#define SYS_mkdirat       34
#define SYS_unlinkat      35
#define SYS_renameat      38
#define SYS_ftruncate     46
#define SYS_faccessat     48
#define SYS_chdir         49
#define SYS_openat        56
#define SYS_close         57
#define SYS_pipe2         59
#define SYS_getdents64    61
#define SYS_lseek         62
#define SYS_read          63
#define SYS_write         64
#define SYS_pselect6      72
#define SYS_ppoll         73
#define SYS_sync          81
#define SYS_exit          93
#define SYS_nanosleep     101
#define SYS_clock_gettime 113
#define SYS_sched_yield   124
#define SYS_kill          129
#define SYS_rt_sigaction  134
#define SYS_setpgid       154
#define SYS_uname         160
#define SYS_getpid        172
#define SYS_getppid       173
#define SYS_sysinfo       179
#define SYS_socket        198
#define SYS_bind          200
#define SYS_listen        201
#define SYS_accept        202
#define SYS_connect       203
#define SYS_sendto        206
#define SYS_recvfrom      207
#define SYS_setsockopt    208
#define SYS_shutdown      210
#define SYS_brk           214
#define SYS_munmap        215
#define SYS_clone         220
#define SYS_execve        221
#define SYS_mmap          222
#define SYS_wait4         260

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

char *sys_getcwd(char *buf, size_t size) {
    int64_t r = syscall6(SYS_getcwd, (int64_t)(uintptr_t)buf, (int64_t)size, 0, 0, 0, 0);
    return (r < 0) ? (char *)0 : (char *)(uintptr_t)r;
}

int sys_chdir(const char *path) {
    return (int)syscall6(SYS_chdir, (int64_t)(uintptr_t)path, 0, 0, 0, 0, 0);
}

int sys_dup(int oldfd) {
    return (int)syscall6(SYS_dup, oldfd, 0, 0, 0, 0, 0);
}

int sys_dup3(int oldfd, int newfd, uint32_t flags) {
    return (int)syscall6(SYS_dup3, oldfd, newfd, flags, 0, 0, 0);
}

int sys_fcntl(int fd, int cmd, uint64_t arg) {
    return (int)syscall6(SYS_fcntl, fd, cmd, (int64_t)arg, 0, 0, 0);
}

int sys_ioctl(int fd, uint64_t req, void *argp) {
    return (int)syscall6(SYS_ioctl, fd, (int64_t)req, (int64_t)(uintptr_t)argp, 0, 0, 0);
}

int sys_pipe2(int pipefd[2], uint32_t flags) {
    return (int)syscall6(SYS_pipe2, (int64_t)(uintptr_t)pipefd, flags, 0, 0, 0, 0);
}

int sys_kill(int pid, int sig) {
    return (int)syscall6(SYS_kill, pid, sig, 0, 0, 0, 0);
}

int sys_sigaction(int sig, uint64_t handler) {
    struct {
        uint64_t h;
        uint64_t f;
        uint64_t r;
        uint64_t m;
    } sa = { handler, 0, 0, 0 };
    return (int)syscall6(SYS_rt_sigaction, sig, (int64_t)(uintptr_t)&sa, 0, 8, 0, 0);
}

int sys_openat(int dirfd, const char *path, uint32_t flags) {
    return (int)syscall6(SYS_openat, dirfd, (int64_t)(uintptr_t)path, flags, 0, 0, 0);
}

int sys_faccessat(int dirfd, const char *path) {
    return (int)syscall6(SYS_faccessat, dirfd, (int64_t)(uintptr_t)path, 0, 0, 0, 0);
}

int sys_mkdirat(int dirfd, const char *path, uint32_t mode) {
    return (int)syscall6(SYS_mkdirat, dirfd, (int64_t)(uintptr_t)path, mode, 0, 0, 0);
}

int sys_unlinkat(int dirfd, const char *path, uint32_t flags) {
    return (int)syscall6(SYS_unlinkat, dirfd, (int64_t)(uintptr_t)path, flags, 0, 0, 0);
}

int sys_renameat(int olddirfd, const char *oldp, int newdirfd, const char *newp) {
    return (int)syscall6(SYS_renameat, olddirfd, (int64_t)(uintptr_t)oldp,
                         newdirfd, (int64_t)(uintptr_t)newp, 0, 0);
}

int sys_ftruncate(int fd, int64_t length) {
    return (int)syscall6(SYS_ftruncate, fd, length, 0, 0, 0, 0);
}

int64_t sys_lseek(int fd, int64_t offset, int whence) {
    return syscall6(SYS_lseek, fd, offset, whence, 0, 0, 0);
}

int sys_sync(void) {
    return (int)syscall6(SYS_sync, 0, 0, 0, 0, 0, 0);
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

int sys_ppoll(struct linux_pollfd *fds, size_t nfds,
              const struct linux_timespec *tmo, const void *sigmask) {
    return (int)syscall6(SYS_ppoll, (int64_t)(uintptr_t)fds, (int64_t)nfds,
                         (int64_t)(uintptr_t)tmo, (int64_t)(uintptr_t)sigmask, 8, 0);
}

int sys_pselect6(int nfds, uint64_t *rfds, uint64_t *wfds, uint64_t *efds,
                 const struct linux_timespec *tmo, const void *sigmask) {
    return (int)syscall6(SYS_pselect6, nfds, (int64_t)(uintptr_t)rfds,
                         (int64_t)(uintptr_t)wfds, (int64_t)(uintptr_t)efds,
                         (int64_t)(uintptr_t)tmo, (int64_t)(uintptr_t)sigmask);
}

int sys_nanosleep(const struct linux_timespec *req, struct linux_timespec *rem) {
    return (int)syscall6(SYS_nanosleep, (int64_t)(uintptr_t)req,
                         (int64_t)(uintptr_t)rem, 0, 0, 0, 0);
}

int sys_clock_gettime(int clk_id, struct linux_timespec *tp) {
    return (int)syscall6(SYS_clock_gettime, clk_id, (int64_t)(uintptr_t)tp, 0, 0, 0, 0);
}

int sys_uname(struct linux_utsname *buf) {
    return (int)syscall6(SYS_uname, (int64_t)(uintptr_t)buf, 0, 0, 0, 0, 0);
}

int sys_sysinfo(struct linux_sysinfo *info) {
    return (int)syscall6(SYS_sysinfo, (int64_t)(uintptr_t)info, 0, 0, 0, 0, 0);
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

int sys_setpgid(int pid, int pgid) {
    return (int)syscall6(SYS_setpgid, pid, pgid, 0, 0, 0, 0);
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

int sys_socket(int domain, int type, int proto) {
    return (int)syscall6(SYS_socket, domain, type, proto, 0, 0, 0);
}

int sys_bind(int fd, const struct sockaddr_in *addr, size_t addrlen) {
    return (int)syscall6(SYS_bind, fd, (int64_t)(uintptr_t)addr, (int64_t)addrlen, 0, 0, 0);
}

int sys_listen(int fd, int backlog) {
    return (int)syscall6(SYS_listen, fd, backlog, 0, 0, 0, 0);
}

int sys_accept(int fd, struct sockaddr_in *addr, uint32_t *addrlen) {
    return (int)syscall6(SYS_accept, fd, (int64_t)(uintptr_t)addr,
                         (int64_t)(uintptr_t)addrlen, 0, 0, 0);
}

int sys_connect(int fd, const struct sockaddr_in *addr, size_t addrlen) {
    return (int)syscall6(SYS_connect, fd, (int64_t)(uintptr_t)addr, (int64_t)addrlen, 0, 0, 0);
}

ssize_t sys_sendto(int fd, const void *buf, size_t len, uint32_t flags,
                   const struct sockaddr_in *dst, size_t addrlen) {
    return (ssize_t)syscall6(SYS_sendto, fd, (int64_t)(uintptr_t)buf, (int64_t)len,
                             (int64_t)flags, (int64_t)(uintptr_t)dst, (int64_t)addrlen);
}

ssize_t sys_recvfrom(int fd, void *buf, size_t len, uint32_t flags,
                     struct sockaddr_in *src, uint32_t *addrlen) {
    return (ssize_t)syscall6(SYS_recvfrom, fd, (int64_t)(uintptr_t)buf, (int64_t)len,
                             (int64_t)flags, (int64_t)(uintptr_t)src, (int64_t)(uintptr_t)addrlen);
}

int sys_setsockopt(int fd, int level, int optname, const void *val, size_t len) {
    return (int)syscall6(SYS_setsockopt, fd, level, optname,
                         (int64_t)(uintptr_t)val, (int64_t)len, 0);
}

int sys_shutdown(int fd, int how) {
    return (int)syscall6(SYS_shutdown, fd, how, 0, 0, 0, 0);
}

int net_parse_ipv4(const char *s, uint32_t *out_be) {
    if (!s || !out_be) return -1;
    uint32_t parts[4] = { 0, 0, 0, 0 };
    int idx = 0;
    int digits = 0;
    for (const char *p = s; ; p++) {
        if (*p >= '0' && *p <= '9') {
            parts[idx] = parts[idx] * 10U + (uint32_t)(*p - '0');
            if (parts[idx] > 255U) return -1;
            digits++;
        } else if (*p == '.' || *p == '\0') {
            if (digits == 0) return -1;
            if (*p == '\0') {
                if (idx != 3) return -1;
                break;
            }
            if (++idx > 3) return -1;
            digits = 0;
        } else {
            return -1;
        }
    }
    uint32_t host = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    *out_be = uhtonl(host);
    return 0;
}

void net_format_ipv4(uint32_t ip_be, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    uint32_t h = uhtonl(ip_be);
    uint32_t oct[4] = { (h >> 24) & 0xFFU, (h >> 16) & 0xFFU, (h >> 8) & 0xFFU, h & 0xFFU };
    size_t pos = 0;
    for (int i = 0; i < 4; i++) {
        if (i > 0 && pos + 1 < cap) buf[pos++] = '.';
        char tmp[4];
        int n = 0;
        uint32_t v = oct[i];
        if (v == 0) tmp[n++] = '0';
        else { while (v > 0) { tmp[n++] = (char)('0' + (v % 10U)); v /= 10U; } }
        while (n > 0 && pos + 1 < cap) buf[pos++] = tmp[--n];
    }
    buf[pos] = '\0';
}

static size_t dns_skip_name(const uint8_t *msg, size_t len, size_t off) {
    while (off < len) {
        uint8_t b = msg[off];
        if (b == 0) return off + 1;
        if ((b & 0xC0U) == 0xC0U) return (off + 2 <= len) ? (off + 2) : len;
        off += 1U + b;
    }
    return len;
}

int net_dns_resolve(const char *host, uint32_t dns_ip_be, uint32_t *out_ip_be) {
    if (!host || !out_ip_be) return -1;
    if (net_parse_ipv4(host, out_ip_be) == 0) {
        return 0;
    }
    if (ustrcmp(host, "localhost") == 0) {
        *out_ip_be = uhtonl(0x7F000001U);
        return 0;
    }
    if (dns_ip_be == 0) {
        dns_ip_be = uhtonl(0x0A000203U); /* 10.0.2.3 (QEMU SLIRP DNS) */
    }

    uint8_t q[512];
    umemset(q, 0, sizeof(q));
    uint16_t txid = (uint16_t)(0x5300U + (uint16_t)(sys_getpid() & 0xFF));
    q[0] = (uint8_t)(txid >> 8);
    q[1] = (uint8_t)(txid & 0xFFU);
    q[2] = 0x01U; /* RD = 1 */
    q[5] = 0x01U; /* QDCOUNT = 1 */

    size_t pos = 12;
    const char *p = host;
    while (*p) {
        const char *dot = p;
        while (*dot && *dot != '.') dot++;
        size_t llen = (size_t)(dot - p);
        if (llen == 0 || llen > 63 || pos + 1 + llen + 5 >= sizeof(q)) {
            return -1;
        }
        q[pos++] = (uint8_t)llen;
        umemcpy(q + pos, p, llen);
        pos += llen;
        p = (*dot == '.') ? (dot + 1) : dot;
    }
    q[pos++] = 0x00U;
    q[pos++] = 0x00U; q[pos++] = 0x01U; /* QTYPE = A */
    q[pos++] = 0x00U; q[pos++] = 0x01U; /* QCLASS = IN */

    int fd = sys_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;

    int64_t tv[2] = { 2, 0 }; /* 2s receive timeout */
    sys_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, tv, sizeof(tv));

    struct sockaddr_in dst;
    umemset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = uhtons(53);
    dst.sin_addr   = dns_ip_be;

    if (sys_sendto(fd, q, pos, 0, &dst, sizeof(dst)) < 0) {
        sys_close(fd);
        return -1;
    }

    uint8_t resp[512];
    ssize_t rlen = sys_recvfrom(fd, resp, sizeof(resp), 0, (struct sockaddr_in *)0, (uint32_t *)0);
    sys_close(fd);
    if (rlen < 12) return -1;

    uint16_t r_id = (uint16_t)(((uint16_t)resp[0] << 8) | resp[1]);
    uint16_t qdcount = (uint16_t)(((uint16_t)resp[4] << 8) | resp[5]);
    uint16_t ancount = (uint16_t)(((uint16_t)resp[6] << 8) | resp[7]);
    if (r_id != txid || ancount == 0) return -1;

    size_t off = 12;
    for (uint16_t i = 0; i < qdcount && off < (size_t)rlen; i++) {
        off = dns_skip_name(resp, (size_t)rlen, off);
        off += 4;
    }
    for (uint16_t i = 0; i < ancount && off < (size_t)rlen; i++) {
        off = dns_skip_name(resp, (size_t)rlen, off);
        if (off + 10 > (size_t)rlen) break;
        uint16_t rtype  = (uint16_t)(((uint16_t)resp[off] << 8) | resp[off + 1]);
        uint16_t rclass = (uint16_t)(((uint16_t)resp[off + 2] << 8) | resp[off + 3]);
        uint16_t rdlen  = (uint16_t)(((uint16_t)resp[off + 8] << 8) | resp[off + 9]);
        off += 10;
        if (off + rdlen > (size_t)rlen) break;
        if (rtype == 1U && rclass == 1U && rdlen == 4U) {
            umemcpy(out_ip_be, resp + off, 4);
            return 0;
        }
        off += rdlen;
    }
    return -1;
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

int ustrncmp(const char *a, const char *b, size_t n) {
    while (n-- > 0) {
        if (*a != *b || *a == '\0') {
            return (int)(unsigned char)*a - (int)(unsigned char)*b;
        }
        a++;
        b++;
    }
    return 0;
}

const char *ustrchr(const char *s, char c) {
    while (*s) {
        if (*s == c) {
            return s;
        }
        s++;
    }
    return (char *)0;
}

const char *ustrstr(const char *haystack, const char *needle) {
    if (!needle[0]) {
        return haystack;
    }
    size_t nlen = ustrlen(needle);
    for (; *haystack; haystack++) {
        if (ustrncmp(haystack, needle, nlen) == 0) {
            return haystack;
        }
    }
    return (const char *)0;
}

void *umemcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *umemset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) {
        *d++ = (uint8_t)c;
    }
    return dst;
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

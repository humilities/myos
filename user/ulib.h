#ifndef MYOS_USER_ULIB_H
#define MYOS_USER_ULIB_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef int64_t ssize_t;

#define STDIN_FD  0
#define STDOUT_FD 1
#define STDERR_FD 2

#define AT_FDCWD (-100)
#define O_RDONLY   0x0U
#define O_WRONLY   0x1U
#define O_RDWR     0x2U
#define O_CREAT    0x40U
#define O_TRUNC    0x200U
#define O_APPEND   0x400U
#define O_NONBLOCK 0x800U

#define AT_REMOVEDIR 0x200U

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define F_GETFL 3
#define F_SETFL 4

#define EINTR  4
#define EAGAIN 11
#define ENOTTY 25

#define POLLIN   0x0001
#define POLLPRI  0x0002
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020

#define TTY_NCCS    19
#define TTY_ICRNL   0x0100U
#define TTY_OPOST   0x0001U
#define TTY_ONLCR   0x0004U
#define TTY_ISIG    0x0001U
#define TTY_ICANON  0x0002U
#define TTY_ECHO    0x0008U
#define TTY_VTIME   5
#define TTY_VMIN    6

#define TCGETS     0x5401UL
#define TCSETS     0x5402UL
#define TCSETSW    0x5403UL
#define TCSETSF    0x5404UL
#define TIOCGPGRP  0x540FUL
#define TIOCSPGRP  0x5410UL
#define TIOCGWINSZ 0x5413UL
#define TIOCSWINSZ 0x5414UL
#define FIONREAD   0x541BUL

#define CLOCK_MONOTONIC 1

#define SIGINT  2
#define SIGKILL 9
#define SIGTERM 15
#define SIGCHLD 17
#define SIG_DFL 0UL
#define SIG_IGN 1UL

#define PROT_READ     0x1U
#define PROT_WRITE    0x2U
#define PROT_EXEC     0x4U
#define MAP_PRIVATE   0x02U
#define MAP_ANONYMOUS 0x20U

#define DT_CHR 2U
#define DT_DIR 4U
#define DT_REG 8U

/* POSIX Socket constants */
#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define SOCK_RAW     3
#define IPPROTO_ICMP 1
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17
#define SOL_SOCKET   1
#define SO_RCVTIMEO  20
#define SHUT_RD      0
#define SHUT_WR      1
#define SHUT_RDWR    2

struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
} __attribute__((packed));

static inline uint16_t uhtons(uint16_t x) {
    return (uint16_t)((x << 8) | (x >> 8));
}

static inline uint32_t uhtonl(uint32_t x) {
    return ((x & 0x000000FFU) << 24) |
           ((x & 0x0000FF00U) << 8)  |
           ((x & 0x00FF0000U) >> 8)  |
           ((x & 0xFF000000U) >> 24);
}

#define WEXITSTATUS(status) (((status) >> 8) & 0xFF)

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[TTY_NCCS];
};

struct linux_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

struct linux_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct linux_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

struct linux_sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    uint8_t  _f[4];
};

/* Linux RISC-V 64 syscall wrappers */
char *sys_getcwd(char *buf, size_t size);
int sys_chdir(const char *path);
int sys_dup(int oldfd);
int sys_dup3(int oldfd, int newfd, uint32_t flags);
int sys_fcntl(int fd, int cmd, uint64_t arg);
int sys_ioctl(int fd, uint64_t req, void *argp);
int sys_openat(int dirfd, const char *path, uint32_t flags);
int sys_faccessat(int dirfd, const char *path);
int sys_mkdirat(int dirfd, const char *path, uint32_t mode);
int sys_unlinkat(int dirfd, const char *path, uint32_t flags);
int sys_renameat(int olddirfd, const char *oldp, int newdirfd, const char *newp);
int sys_ftruncate(int fd, int64_t length);
int64_t sys_lseek(int fd, int64_t offset, int whence);
int sys_sync(void);
int sys_close(int fd);
int sys_pipe2(int pipefd[2], uint32_t flags);
ssize_t sys_read(int fd, void *buf, size_t count);
ssize_t sys_write(int fd, const void *buf, size_t count);
int sys_ppoll(struct linux_pollfd *fds, size_t nfds,
              const struct linux_timespec *tmo, const void *sigmask);
int sys_pselect6(int nfds, uint64_t *rfds, uint64_t *wfds, uint64_t *efds,
                 const struct linux_timespec *tmo, const void *sigmask);
ssize_t sys_getdents64(int fd, void *dirp, size_t count);
int sys_nanosleep(const struct linux_timespec *req, struct linux_timespec *rem);
int sys_clock_gettime(int clk_id, struct linux_timespec *tp);
int sys_uname(struct linux_utsname *buf);
int sys_sysinfo(struct linux_sysinfo *info);
void sys_exit(int code) __attribute__((noreturn));
int sys_kill(int pid, int sig);
int sys_sigaction(int sig, uint64_t handler);
int sys_getpid(void);
int sys_getppid(void);
int sys_setpgid(int pid, int pgid);
int sys_fork(void);
int sys_execve(const char *path, char *const argv[], char *const envp[]);
int sys_wait4(int pid, int *wstatus, int options, void *rusage);
void *sys_brk(void *addr);
void *sys_mmap(void *addr, size_t len, uint32_t prot, uint32_t flags, int fd, size_t off);
int sys_munmap(void *addr, size_t len);
int sys_yield(void);

int sys_socket(int domain, int type, int proto);
int sys_bind(int fd, const struct sockaddr_in *addr, size_t addrlen);
int sys_listen(int fd, int backlog);
int sys_accept(int fd, struct sockaddr_in *addr, uint32_t *addrlen);
int sys_connect(int fd, const struct sockaddr_in *addr, size_t addrlen);
ssize_t sys_sendto(int fd, const void *buf, size_t len, uint32_t flags,
                   const struct sockaddr_in *dst, size_t addrlen);
ssize_t sys_recvfrom(int fd, void *buf, size_t len, uint32_t flags,
                     struct sockaddr_in *src, uint32_t *addrlen);
int sys_setsockopt(int fd, int level, int optname, const void *val, size_t len);
int sys_shutdown(int fd, int how);

/* User-space IPv4 & RFC 1035 DNS helpers */
int net_parse_ipv4(const char *s, uint32_t *out_be);
void net_format_ipv4(uint32_t ip_be, char *buf, size_t cap);
int net_dns_resolve(const char *host, uint32_t dns_ip_be, uint32_t *out_ip_be);

/* Minimal C helpers */
size_t ustrlen(const char *s);
int ustrcmp(const char *a, const char *b);
int ustrncmp(const char *a, const char *b, size_t n);
const char *ustrchr(const char *s, char c);
const char *ustrstr(const char *haystack, const char *needle);
void *umemcpy(void *dst, const void *src, size_t n);
void *umemset(void *dst, int c, size_t n);
void uputs(const char *s);
int uprintf(const char *fmt, ...);

#endif /* MYOS_USER_ULIB_H */
